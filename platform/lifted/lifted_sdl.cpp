// lifted_sdl.cpp - the SDL2 player for a lifted NES game (nesrecomp1 roadmap L2): a window with picture and sound, keyboard
// and game controllers. The same file builds for the desktop (Linux, Windows, macOS) and, with Emscripten (SDL2 port,
// ASYNCIFY), for the browser.
//
// usage: <game> [rom.nes] [--scale N] [--fullscreen] [--no-audio] [--input FILE [--nmi-frames FILE]] [--frames N] [--stats]
// The ROM supplies the cartridge's graphics (CHR) and mirroring; the program is the lifted C linked in. Default ROM path:
// game.nes in the current directory (the web build has it in its virtual file system).
// Keys, player 1: arrows = D-pad, X = A, Z = B, Right Shift or Backspace = Select, Enter = Start.
//       player 2: I/K/J/L = D-pad, O = A, U = B, Right Ctrl = Select, H = Start.
// Game controllers: D-pad or left stick, east/north = A, south/west = B, Back = Select, Start = Start.
// P pause, M mute, F11 or Alt+Enter fullscreen, Esc quit.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <string>
#include <vector>

#include <SDL.h>
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

#include "common/nesinput.h"
#include "nrt.h"
#include "nrt_video.h"
#include "nrt_lifted_host.h"

#ifndef NRT_GAME_TITLE
#define NRT_GAME_TITLE "NES (lifted C)"
#endif

namespace {

struct Player {
    nrt_machine *m = nullptr;
    SDL_Window *window = nullptr;
    SDL_Renderer *renderer = nullptr;
    SDL_Texture *texture = nullptr;
    SDL_AudioDeviceID audio = 0;
    SDL_GameController *pads[2] = {nullptr, nullptr};
    std::vector<uint32_t> argb = std::vector<uint32_t>((size_t)NRT_SCREEN_WIDTH * NRT_SCREEN_HEIGHT);
    std::vector<int16_t> abuf = std::vector<int16_t>(4096);
    uint32_t rate = 48000;
    bool muted = false, paused = false, quit = false, stats = false;
    int frames = 0;                    // 0: run until the window is closed
    nesdump::InputFile replay;
    bool have_replay = false;
    std::vector<int> nmi_frames;
    uint64_t next_tick = 0, perf_freq = 1, t_start = 0;
};

Player P;
const double kFrameSeconds = 1.0 / 60.0988;

uint8_t keyboard_pad(const Uint8 *k, int player)
{
    uint8_t p = 0;
    if (player == 0) {
        if (k[SDL_SCANCODE_X]) p |= 0x01;
        if (k[SDL_SCANCODE_Z]) p |= 0x02;
        if (k[SDL_SCANCODE_RSHIFT] || k[SDL_SCANCODE_BACKSPACE]) p |= 0x04;
        if (k[SDL_SCANCODE_RETURN]) p |= 0x08;
        if (k[SDL_SCANCODE_UP]) p |= 0x10;
        if (k[SDL_SCANCODE_DOWN]) p |= 0x20;
        if (k[SDL_SCANCODE_LEFT]) p |= 0x40;
        if (k[SDL_SCANCODE_RIGHT]) p |= 0x80;
    } else {
        if (k[SDL_SCANCODE_O]) p |= 0x01;
        if (k[SDL_SCANCODE_U]) p |= 0x02;
        if (k[SDL_SCANCODE_RCTRL]) p |= 0x04;
        if (k[SDL_SCANCODE_H]) p |= 0x08;
        if (k[SDL_SCANCODE_I]) p |= 0x10;
        if (k[SDL_SCANCODE_K]) p |= 0x20;
        if (k[SDL_SCANCODE_J]) p |= 0x40;
        if (k[SDL_SCANCODE_L]) p |= 0x80;
    }
    return p;
}

uint8_t controller_pad(SDL_GameController *c)
{
    if (!c) return 0;
    uint8_t p = 0;
    auto b = [&](SDL_GameControllerButton x) { return SDL_GameControllerGetButton(c, x) != 0; };
    if (b(SDL_CONTROLLER_BUTTON_B) || b(SDL_CONTROLLER_BUTTON_Y)) p |= 0x01;
    if (b(SDL_CONTROLLER_BUTTON_A) || b(SDL_CONTROLLER_BUTTON_X)) p |= 0x02;
    if (b(SDL_CONTROLLER_BUTTON_BACK)) p |= 0x04;
    if (b(SDL_CONTROLLER_BUTTON_START)) p |= 0x08;
    if (b(SDL_CONTROLLER_BUTTON_DPAD_UP)) p |= 0x10;
    if (b(SDL_CONTROLLER_BUTTON_DPAD_DOWN)) p |= 0x20;
    if (b(SDL_CONTROLLER_BUTTON_DPAD_LEFT)) p |= 0x40;
    if (b(SDL_CONTROLLER_BUTTON_DPAD_RIGHT)) p |= 0x80;
    const int lx = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_LEFTX), ly = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_LEFTY);
    if (ly < -16000) p |= 0x10;
    if (ly > 16000) p |= 0x20;
    if (lx < -16000) p |= 0x40;
    if (lx > 16000) p |= 0x80;
    return p;
}

void toggle_fullscreen()
{
    const bool fs = (SDL_GetWindowFlags(P.window) & SDL_WINDOW_FULLSCREEN_DESKTOP) != 0;
    SDL_SetWindowFullscreen(P.window, fs ? 0 : SDL_WINDOW_FULLSCREEN_DESKTOP);
}

void pump_events()
{
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        if (e.type == SDL_QUIT) P.quit = true;
        else if (e.type == SDL_KEYDOWN && !e.key.repeat) {
            switch (e.key.keysym.sym) {
            case SDLK_ESCAPE: P.quit = true; break;
            case SDLK_p: P.paused = !P.paused; break;
            case SDLK_m: P.muted = !P.muted; if (P.audio) SDL_ClearQueuedAudio(P.audio); break;
            case SDLK_F11: toggle_fullscreen(); break;
            case SDLK_RETURN: if (e.key.keysym.mod & KMOD_ALT) toggle_fullscreen(); break;
            default: break;
            }
        } else if (e.type == SDL_CONTROLLERDEVICEADDED) {
            for (int s = 0; s < 2; ++s)
                if (!P.pads[s]) { P.pads[s] = SDL_GameControllerOpen(e.cdevice.which); break; }
        }
    }
}

void sleep_ms(uint32_t ms)
{
#ifdef __EMSCRIPTEN__
    emscripten_sleep(ms);      // gives the browser its turn (ASYNCIFY)
#else
    SDL_Delay(ms);
#endif
}

int begin_frame(void *, int frame_no, uint8_t pads[4], uint8_t *command)
{
    if (P.frames && frame_no > P.frames) return 1;
    pump_events();
    while (P.paused && !P.quit) { sleep_ms(16); pump_events(); P.next_tick = SDL_GetPerformanceCounter(); }
    if (P.quit) return 1;
    *command = 0;
    if (P.have_replay) {
        int src = frame_no;
        if (!P.nmi_frames.empty()) {
            const size_t k = (size_t)nrt_lifted_host_nmis();
            src = k < P.nmi_frames.size() ? P.nmi_frames[k] : frame_no;
        }
        const nesdump::InputFrame fr = P.replay.at(src);
        for (int i = 0; i < 4; ++i) pads[i] = (uint8_t)(fr.pads >> (8 * i));
    } else {
        const Uint8 *k = SDL_GetKeyboardState(nullptr);
        for (int p = 0; p < 2; ++p) pads[p] = (uint8_t)(keyboard_pad(k, p) | controller_pad(P.pads[p]));
    }
    return 0;
}

void end_frame(void *, int, const uint8_t *frame)
{
    nrt_frame_to_argb(frame, P.argb.data());
    SDL_UpdateTexture(P.texture, nullptr, P.argb.data(), NRT_SCREEN_WIDTH * 4);
    SDL_RenderClear(P.renderer);
    SDL_RenderCopy(P.renderer, P.texture, nullptr, nullptr);
    SDL_RenderPresent(P.renderer);
    uint32_t got = 0;
    if (P.audio) got = nrt_audio_read(P.m, P.abuf.data(), (uint32_t)P.abuf.size());
    if (P.audio && !P.muted) {
        if (got) SDL_QueueAudio(P.audio, P.abuf.data(), got * 2);
        const uint32_t target = P.rate / 20 * 2;   // the audio clock paces the game: about three frames queued
        while (SDL_GetQueuedAudioSize(P.audio) > target && !P.quit) sleep_ms(1);
        P.next_tick = SDL_GetPerformanceCounter();
#ifdef __EMSCRIPTEN__
        emscripten_sleep(0);
#endif
    } else {
        P.next_tick += (uint64_t)(kFrameSeconds * (double)P.perf_freq);
        const uint64_t now = SDL_GetPerformanceCounter();
        if (P.next_tick > now) sleep_ms((uint32_t)((P.next_tick - now) * 1000 / P.perf_freq));
        else {
            if (now - P.next_tick > P.perf_freq / 4) P.next_tick = now;
#ifdef __EMSCRIPTEN__
            emscripten_sleep(0);
#endif
        }
    }
}

bool load_file(const std::string &path, std::vector<uint8_t> &out)
{
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return false;
    uint8_t buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) != 0) out.insert(out.end(), buf, buf + n);
    fclose(f);
    return true;
}

}  // namespace

int main(int argc, char **argv)
{
    std::string rom_path = "game.nes", input, nmi;
    int scale = 3;
    bool fullscreen = false, audio = true;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? std::string(argv[++i]) : std::string(); };
        if (a == "--scale") scale = std::max(1, atoi(next().c_str()));
        else if (a == "--fullscreen") fullscreen = true;
        else if (a == "--no-audio") audio = false;
        else if (a == "--input") input = next();
        else if (a == "--nmi-frames") nmi = next();
        else if (a == "--frames") P.frames = atoi(next().c_str());
        else if (a == "--stats") P.stats = true;
        else if (!a.empty() && a[0] != '-') rom_path = a;
        else { fprintf(stderr, "unknown option %s\n", a.c_str()); return 2; }
    }
    std::vector<uint8_t> rom;
    if (!load_file(rom_path, rom) || rom.size() < 16 || memcmp(rom.data(), "NES\x1a", 4)) {
        fprintf(stderr, "error: cannot read the ROM %s (it supplies the graphics)\n", rom_path.c_str());
        return 2;
    }
    const size_t prg_size = (size_t)rom[4] * 16384, chr_size = (size_t)rom[5] * 8192;
    if (rom.size() < 16 + prg_size + chr_size) { fprintf(stderr, "error: %s is truncated\n", rom_path.c_str()); return 2; }
    std::string err;
    if (!input.empty()) {
        if (!P.replay.load(input, err)) { fprintf(stderr, "error: %s\n", err.c_str()); return 2; }
        P.have_replay = true;
        if (!nmi.empty()) {
            FILE *f = fopen(nmi.c_str(), "r");
            int v;
            if (!f) { fprintf(stderr, "error: cannot read %s\n", nmi.c_str()); return 2; }
            while (fscanf(f, "%d", &v) == 1) P.nmi_frames.push_back(v);
            fclose(f);
        }
    }

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER | (audio ? SDL_INIT_AUDIO : 0)) != 0) {
        fprintf(stderr, "error: SDL: %s\n", SDL_GetError());
        return 1;
    }
    P.window = SDL_CreateWindow(NRT_GAME_TITLE, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, NRT_SCREEN_WIDTH * scale,
                                NRT_SCREEN_HEIGHT * scale, SDL_WINDOW_RESIZABLE | (fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0));
    P.renderer = P.window ? SDL_CreateRenderer(P.window, -1, SDL_RENDERER_ACCELERATED) : nullptr;
    if (!P.renderer && P.window) P.renderer = SDL_CreateRenderer(P.window, -1, 0);
    if (!P.renderer) { fprintf(stderr, "error: SDL: %s\n", SDL_GetError()); return 1; }
    SDL_RenderSetLogicalSize(P.renderer, NRT_SCREEN_WIDTH, NRT_SCREEN_HEIGHT);
    P.texture = SDL_CreateTexture(P.renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, NRT_SCREEN_WIDTH, NRT_SCREEN_HEIGHT);
    if (audio) {
        SDL_AudioSpec want = {}, have = {};
        want.freq = (int)P.rate;
        want.format = AUDIO_S16SYS;
        want.channels = 1;
        want.samples = 1024;
        P.audio = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
        if (P.audio) { P.rate = (uint32_t)have.freq; SDL_PauseAudioDevice(P.audio, 0); }
        else fprintf(stderr, "warning: no audio device (%s); playing without sound\n", SDL_GetError());
    }
    for (int i = 0; i < SDL_NumJoysticks() && i < 2; ++i)
        if (SDL_IsGameController(i)) P.pads[i] = SDL_GameControllerOpen(i);

    static std::vector<uint8_t> frame(NRT_FRAME_BYTES, 0);
    nrt_cart cart = {};
    cart.prg = rom.data() + 16;
    cart.prg_size = (uint32_t)prg_size;
    cart.chr = chr_size ? rom.data() + 16 + prg_size : nullptr;
    cart.chr_size = (uint32_t)chr_size;
    cart.vertical_mirroring = (rom[6] & 1) ? 1 : 0;
    cart.mapper = (uint8_t)((rom[6] >> 4) | (rom[7] & 0xF0));
    cart.battery = (rom[6] & 2) ? 1 : 0;
    std::vector<uint8_t> storage(nrt_machine_size() + nrt_machine_align());
    const uintptr_t al = ((uintptr_t)storage.data() + nrt_machine_align() - 1) & ~(uintptr_t)(nrt_machine_align() - 1);
    P.m = nrt_machine_init((void *)al, storage.size() - (size_t)(al - (uintptr_t)storage.data()), &cart, frame.data());
    if (!P.m) { fprintf(stderr, "error: unsupported cartridge\n"); return 2; }
    nrt_ports ports = {};
    ports.port_enabled[0] = ports.port_enabled[1] = 1;
    if (P.have_replay) {
        ports.port_enabled[0] = P.replay.ports[0] == 1;
        ports.port_enabled[1] = P.replay.ports[1] == 1;
        ports.four_score = P.replay.fourscore;
    }
    nrt_set_ports(P.m, &ports);
    if (P.audio) nrt_audio_enable(P.m, P.rate);
    P.perf_freq = SDL_GetPerformanceFrequency();
    P.t_start = P.next_tick = SDL_GetPerformanceCounter();
    nrt_lifted_platform pf = { nullptr, begin_frame, end_frame };
    nrt_lifted_host_init(P.m, frame.data(), &pf);
    const int done = nrt_lifted_host_run();
    if (P.stats) {
        const double secs = (double)(SDL_GetPerformanceCounter() - P.t_start) / (double)P.perf_freq;
        printf("ran %d frames in %.2f s = %.2f fps\n", done, secs, done / secs);
    }
    SDL_Quit();
    return 0;
}
