// lifted_headless.cpp - headless player for a lifted NES game (nesrecomp1 roadmap L2): plays a controller file, writes one
// digest line per frame in the format of nes1-run --digest (FB, NT, PAL, OAM), so the lifted game can be compared frame by
// frame with nes1 (and FCEUX) running the original ROM. Optional: a WAV file of the sound.
//
// usage: <game>-headless <rom.nes> --input FILE [--frames N] [--digest FILE] [--wav FILE] [--ppm-frames LIST --ppm-dir DIR]
// The ROM is needed for the cartridge (CHR data, mirroring, mapper); the program code is the lifted C linked in.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <string>
#include <vector>

#include "common/nesdump.h"
#include "nrt.h"
#include "nrt_lifted_host.h"

namespace {

struct Player {
    nesdump::InputFile in;
    int frames = 0;
    FILE *digest = nullptr;
    FILE *wav = nullptr;
    uint32_t wav_samples = 0;
    nrt_machine *m = nullptr;
    std::vector<int> nmi_frames;   // --nmi-frames: the original's frame of each NMI; pads follow the game's NMIs
};

Player P;

bool load_file(const char *path, std::vector<uint8_t> &out)
{
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    uint8_t buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) != 0) out.insert(out.end(), buf, buf + n);
    fclose(f);
    return true;
}

void wav_header(FILE *f, uint32_t samples, uint32_t rate)
{
    const uint32_t data = samples * 2;
    auto u32 = [&](uint32_t v) { fwrite(&v, 4, 1, f); };
    auto u16 = [&](uint16_t v) { fwrite(&v, 2, 1, f); };
    fwrite("RIFF", 1, 4, f); u32(36 + data); fwrite("WAVEfmt ", 1, 8, f); u32(16); u16(1); u16(1); u32(rate); u32(rate * 2);
    u16(2); u16(16); fwrite("data", 1, 4, f); u32(data);
}

int begin_frame(void *, int frame_no, uint8_t pads[4], uint8_t *command)
{
    if (P.frames && frame_no > P.frames) return 1;
    int src = frame_no;
    if (!P.nmi_frames.empty()) {             // the pads the original read in its next NMI
        const size_t k = (size_t)nrt_lifted_host_nmis();
        src = k < P.nmi_frames.size() ? P.nmi_frames[k] : frame_no;
    }
    const nesdump::InputFrame fr = P.in.at(src);
    for (int i = 0; i < 4; ++i) pads[i] = (uint8_t)(fr.pads >> (8 * i));
    *command = fr.commands;
    if (fr.commands) { fprintf(stderr, "frame %d: reset/power commands are not supported in lifted mode\n", frame_no); return 1; }
    return 0;
}

void end_frame(void *, int frame_no, const uint8_t *frame)
{
    static const char *raw = getenv("NRT_RAW_FRAME");   // diagnostics: NRT_RAW_FRAME=N writes frame N to frame_N.raw
    if (raw && atoi(raw) == frame_no) {
        char name[64];
        snprintf(name, sizeof(name), "frame_%d.raw", frame_no);
        if (FILE *f = fopen(name, "wb")) { fwrite(frame, 1, (size_t)240 * 256, f); fclose(f); }
    }
    if (P.digest) {
        uint8_t pal[0x20];
        const uint8_t *p = nrt_palette_ram(P.m);
        for (int i = 0; i < 0x20; ++i) pal[i] = (uint8_t)((((i & 0x13) == 0x10) ? p[i & 0x0F] : p[i]) & 0x3F);
        fprintf(P.digest, "f=%d nmi=%d off=%d FB=%016llX NT=%016llX PAL=%016llX OAM=%016llX\n", frame_no, nrt_lifted_host_nmis(), nrt_lifted_host_nmi_offs(),
                (unsigned long long)nesdump::hash64(frame, (size_t)240 * 256, 240),
                (unsigned long long)nesdump::hash64(nrt_nametable_ram(P.m), 0x800),
                (unsigned long long)nesdump::hash64(pal, 0x20),
                (unsigned long long)nesdump::hash64(nrt_oam(P.m), 0x100));
    }
    if (P.wav) {
        int16_t buf[4096];
        uint32_t n;
        while ((n = nrt_audio_read(P.m, buf, 4096)) != 0) { fwrite(buf, 2, n, P.wav); P.wav_samples += n; }
    }
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: %s <rom.nes> --input FILE [--frames N] [--digest FILE] [--wav FILE]\n", argv[0]); return 2; }
    std::string input, digest, wav;
    for (int i = 2; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "--input")) input = argv[i + 1];
        else if (!strcmp(argv[i], "--frames")) P.frames = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "--digest")) digest = argv[i + 1];
        else if (!strcmp(argv[i], "--wav")) wav = argv[i + 1];
        else if (!strcmp(argv[i], "--nmi-frames")) {
            FILE *f = fopen(argv[i + 1], "r");
            int v;
            if (!f) { fprintf(stderr, "cannot read %s\n", argv[i + 1]); return 2; }
            while (fscanf(f, "%d", &v) == 1) P.nmi_frames.push_back(v);
            fclose(f);
        }
        else { fprintf(stderr, "unknown option %s\n", argv[i]); return 2; }
    }
    std::vector<uint8_t> rom;
    if (!load_file(argv[1], rom) || rom.size() < 16 || memcmp(rom.data(), "NES\x1a", 4)) { fprintf(stderr, "cannot read %s\n", argv[1]); return 2; }
    const size_t prg_size = (size_t)rom[4] * 16384, chr_size = (size_t)rom[5] * 8192;
    if (rom.size() < 16 + prg_size + chr_size) { fprintf(stderr, "%s: truncated\n", argv[1]); return 2; }
    std::string err;
    if (input.empty() || !P.in.load(input, err)) { fprintf(stderr, "input: %s\n", input.empty() ? "--input is required" : err.c_str()); return 2; }
    if (!P.frames) P.frames = (int)P.in.frames.size();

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
    const uintptr_t a = ((uintptr_t)storage.data() + nrt_machine_align() - 1) & ~(uintptr_t)(nrt_machine_align() - 1);
    P.m = nrt_machine_init((void *)a, storage.size() - (size_t)(a - (uintptr_t)storage.data()), &cart, frame.data());
    if (!P.m) { fprintf(stderr, "unsupported cart\n"); return 2; }
    nrt_ports ports = {};
    ports.port_enabled[0] = P.in.ports[0] == 1;
    ports.port_enabled[1] = P.in.ports[1] == 1;
    ports.four_score = P.in.fourscore;
    ports.famicom_4player = P.in.ports[2] == 3;
    nrt_set_ports(P.m, &ports);
    if (!digest.empty() && !(P.digest = fopen(digest.c_str(), "w"))) { fprintf(stderr, "cannot write %s\n", digest.c_str()); return 2; }
    if (!wav.empty()) {
        if (!(P.wav = fopen(wav.c_str(), "wb"))) { fprintf(stderr, "cannot write %s\n", wav.c_str()); return 2; }
        wav_header(P.wav, 0, 48000);
        nrt_audio_enable(P.m, 48000);
    }
    nrt_lifted_platform pf = { nullptr, begin_frame, end_frame };
    nrt_lifted_host_init(P.m, frame.data(), &pf);
    const int done = nrt_lifted_host_run();
    if (P.digest) fclose(P.digest);
    if (P.wav) { fseek(P.wav, 0, SEEK_SET); wav_header(P.wav, P.wav_samples, 48000); fclose(P.wav); }
    printf("lifted: %d frames\n", done);
    return 0;
}
