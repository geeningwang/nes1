// nrt_lifted_host.cpp - see nrt_lifted_host.h.
#include "nrt_lifted_host.h"

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace {

struct Host {
    nrt_machine *m = nullptr;
    const uint8_t *frame = nullptr;   // the machine's frame buffer (given to nrt_machine_init by the player)
    nrt_lifted_platform p = {};
    int frame_no = 0;          // the frame running now (or the last one completed when !in_frame)
    bool in_frame = false;     // between frame_a and frame_b of frame_no: at or after its NMI point
    int  nmis = 0;             // NMI handler calls so far
    int  nmi_offs = 0;         // times the game turned the NMI off ($2000 bit 7 from 1 to 0)
    bool nmi_on = false;
    int  clear_polls = 0;      // consecutive $2002 reads with bit 7 clear and no other hardware access between
    bool stopping = false;
    jmp_buf stop;
};

Host h;
const int kPollLimit = 16;

// Runs the machine to the next vblank (the NMI point of the next frame). Returns frame_a's result (1 NMI enabled, 2 not).
int advance_to_vblank()
{
    for (;;) {
        if (h.in_frame) {
            nrt_lifted_frame_b(h.m);
            h.in_frame = false;
            if (h.p.end_frame) h.p.end_frame(h.p.ctx, h.frame_no, h.frame);
        }
        ++h.frame_no;
        uint8_t pads[4] = {0, 0, 0, 0};
        uint8_t command = 0;
        if (h.p.begin_frame && h.p.begin_frame(h.p.ctx, h.frame_no, pads, &command)) {
            h.stopping = true;
            longjmp(h.stop, 1);
        }
        nrt_set_pads(h.m, pads);
        const int r = nrt_lifted_frame_a(h.m);
        if (r == 0) {                       // a ppudead frame: run whole, no vblank
            if (h.p.end_frame) h.p.end_frame(h.p.ctx, h.frame_no, h.frame);
            continue;
        }
        h.in_frame = true;
        return r;
    }
}

}  // namespace

extern "C" {

void nrt_lifted_host_init(nrt_machine *m, const uint8_t *frame, const nrt_lifted_platform *platform)
{
    h = Host();
    h.m = m;
    h.frame = frame;
    if (platform) h.p = *platform;
    nrt_lifted_begin(m);
}

static long io_log_left = -1;   // diagnostics: NRT_LOG_IO=N prints the first N hardware accesses with the frame number

static void log_io(char kind, uint16_t addr, uint8_t v)
{
    if (io_log_left < 0) { const char *e = getenv("NRT_LOG_IO"); io_log_left = e ? atol(e) : 0; }
    if (io_log_left > 0) { --io_log_left; fprintf(stderr, "io f=%d %s %c %04X %02X\n", h.frame_no, h.in_frame ? "vbl" : "---", kind, addr, v); }
}

uint8_t nes_io_read(uint16_t addr)
{
    uint8_t v = nrt_lifted_read(h.m, addr);
    log_io('r', addr, v);
    const bool status = (addr >= 0x2000 && addr < 0x4000 && (addr & 7) == 2);
    if (status && !(v & 0x80)) {
        // A vblank wait loop reads $2002 over and over; a read that only resets the $2005/$2006 latch is followed by
        // other accesses. After kPollLimit clear reads in a row the machine runs to the next vblank.
        if (++h.clear_polls >= kPollLimit) {
            advance_to_vblank();
            v = nrt_lifted_read(h.m, addr);
            h.clear_polls = 0;
        }
    } else {
        h.clear_polls = 0;
    }
    return v;
}

void nes_io_write(uint16_t addr, uint8_t value)
{
    h.clear_polls = 0;
    if (addr == 0x4014) {                   // OAM DMA copies a page of CPU RAM, which the lifted game keeps in its g
        const uint8_t *ram = nrt_lifted_game_ram();
        memcpy(nrt_cpu(h.m)->ram_ptr + ((value & 7) << 8), ram + ((value & 7) << 8), 0x100);
    }
    log_io('w', addr, value);
    if (addr >= 0x2000 && addr < 0x4000 && (addr & 7) == 0) {
        const bool on = (value & 0x80) != 0;
        if (h.nmi_on && !on) ++h.nmi_offs;
        h.nmi_on = on;
    }
    nrt_lifted_write(h.m, addr, value);
}

void wait_for_nmi(void)
{
    h.clear_polls = 0;
    while (advance_to_vblank() != 1) {}   // frames whose NMI is disabled pass without a handler
    log_io('N', 0, 0);
    ++h.nmis;
    nmi_handler();
}

int nrt_lifted_host_nmis(void) { return h.nmis; }
int nrt_lifted_host_nmi_offs(void) { return h.nmi_offs; }

int nrt_lifted_host_run(void)
{
    if (setjmp(h.stop) == 0) nrt_lifted_game_entry();
    return h.frame_no - 1;
}

}  // extern "C"
