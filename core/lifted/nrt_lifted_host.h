/* nrt_lifted_host.h - the shared runtime for lifted NES games (nesrecomp1 roadmap L2, decisions D10/D11).
 *
 * A lifted game is C written from the game's 6502 code: it keeps the 2 KB of CPU RAM in its own `GameState g`, touches the
 * hardware only through nes_io_read/nes_io_write, waits for the frame with wait_for_nmi() and provides nmi_handler()
 * (see nesrecomp1 nesrecomp/include/nes_io.h, nes_platform.h). This host implements those functions on nes1's machine in
 * lifted mode (nrt_lifted_* in nrt.h): the PPU, APU, controllers, OAM DMA and mappers are nes1's, the CPU is the lifted C.
 *
 * Timing (D11, synchronisation points): machine time passes only
 *   - in wait_for_nmi(): the rest of the frame is drawn, the next frame runs up to its NMI point, the NMI handler runs;
 *   - in a vblank poll: 16 $2002 reads in a row that return bit 7 clear, with no other hardware access between (a wait
 *     loop), let the machine run to the next vblank.
 * Every other hardware access happens at the machine time where those left off (in vblank, after the NMI point).
 *
 * A player (headless, SDL2, web) fills an nrt_lifted_platform, calls nrt_lifted_host_init() and then the game's entry,
 * which never returns: the player gets control back in the callbacks, once per frame.
 */
#ifndef NRT_LIFTED_HOST_H
#define NRT_LIFTED_HOST_H

#include <stdint.h>
#include "nrt.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct nrt_lifted_platform {
    void *ctx;
    /* Before frame `frame_no` (1-based) starts: the pads of that frame (bytes for pads 1-4) and the movie command (bit 0
     * soft reset, bit 1 power cycle; not supported by lifted games yet, must be 0). Return nonzero to stop the program. */
    int  (*begin_frame)(void *ctx, int frame_no, uint8_t pads[4], uint8_t *command);
    /* Frame `frame_no` is complete: `frame` holds the picture (NRT_FRAME_BYTES, palette indices | $80). */
    void (*end_frame)(void *ctx, int frame_no, const uint8_t *frame);
} nrt_lifted_platform;

/* Takes the machine (initialised with nrt_machine_init(..., frame), ports set) into lifted mode and routes the lifted
 * game's hardware accesses to it; `frame` is the frame buffer given to nrt_machine_init. */
void nrt_lifted_host_init(nrt_machine *m, const uint8_t *frame, const nrt_lifted_platform *platform);

/* The game's entry, provided by the generated game_entry.c of the lifted game (calls e.g. pacman_run()); never returns
 * unless begin_frame asks to stop (then the host longjmps back into nrt_lifted_host_run). */
void nrt_lifted_game_entry(void);

/* The lifted game's 2 KB of CPU RAM (its GameState g), provided by game_entry.c; the host copies the page of an OAM DMA. */
uint8_t *nrt_lifted_game_ram(void);

/* NMI handler calls so far, and how often the game turned the NMI off ($2000 bit 7 from 1 to 0: it draws a screen at
 * once, which takes frames in the original, decision D12). */
int nrt_lifted_host_nmis(void);
int nrt_lifted_host_nmi_offs(void);

/* Runs the game until begin_frame returns nonzero. Returns the number of frames completed. */
int nrt_lifted_host_run(void);

/* The lifted game's interface (implemented by the host). */
uint8_t nes_io_read(uint16_t addr);
void    nes_io_write(uint16_t addr, uint8_t value);
void    wait_for_nmi(void);
void    nmi_handler(void);   /* provided by the lifted game */

#ifdef __cplusplus
}
#endif

#endif
