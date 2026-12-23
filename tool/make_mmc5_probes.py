#!/usr/bin/env python3
"""Generate MMC5 (mapper 5) probe ROMs with the minimal assembler of make_probe_rom.py.

    python make_mmc5_probes.py [outdir]        # default: <repo>/test/mapper_probe

Covered: the registers Castlevania III uses - PRG modes ($5100, $5113-$5117), CHR modes and the A / B sets ($5101,
$5120-$512B, $5130), nametable mapping ($5105) with ExRAM ($5104, $5C00-$5FFF) and fill mode ($5106/$5107), the 8x8
multiplier ($5205/$5206) and the scanline IRQ ($5203/$5204).  Not covered (see doc/runtime.md): expansion audio,
vertical split ($5200-$5202), ExRAM extended attributes ($5104 = 1), and work RAM (the probes carry an NES 2.0 header that
declares none, so a reference emulator does not guess a size from a checksum).

Layout: 128 KB PRG (sixteen 8 KB banks) and 128 KB CHR of fixed pseudo-random data.  Every PRG bank holds the same program at
$E100 and the vectors, so the code keeps running whichever bank is switched in; the first byte of bank n is $20 + n.  The first
byte of every 1 KB CHR bank is $40 + its number.  Observations go to RAM; the per-scanline state dump of the reference emulator
and of ours must agree.

  m5_prg      PRG modes 0-3 with ROM banks (numbers beyond the size), writes to ROM, the open bus, the multiplier
  m5_chr      CHR modes 0-3, A and B sets, which set the CPU sees through $2007, $5130, numbers beyond the size
  m5_nt       $5105 mappings, ExRAM in all four modes, fill tile and colour, writes to the fill nametable
  m5_chrdraw  frames drawn with background and sprites (8x8 and 8x16) from changing A / B banks in all CHR modes
  m5_irq      scanline IRQ: compare values, enable, acknowledge by read / write, PPUCTRL / PPUMASK variants, re-arming
  m5_reset    registers and IRQ after a soft reset and a power cycle
"""
import os
import random
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from make_mmc3_probes import LOG_SUBS, PALETTE, SETUP, tbl  # noqa: E402
from make_probe_rom import PREAMBLE, assemble, vectors, wait_vbl  # noqa: E402

BASE = 0xE000
CODE = 0xE100

# SETUP fills the nametable through $2007; $5105 = $44 makes the four nametables the two internal pages (vertical) first.
SETUP5 = SETUP.replace("    LDA #$40\n    STA $4017\n", "    LDA #$44\n    STA $5105\n    LDA #$40\n    STA $4017\n", 1)
assert SETUP5 != SETUP


def build(program, prg_banks=16, chr_banks=128):
    mem = assemble(".org $%04X\n" % CODE + program)
    last = bytearray([0xFF] * 0x2000)
    for addr, b in mem.items():
        if addr < BASE:
            raise ValueError("code below $E000 at %04X" % addr)
        last[addr - BASE] = b
    prg = bytearray()
    for n in range(prg_banks):
        bank = bytearray(last)
        bank[0] = 0x20 + n
        prg += bank
    rng = random.Random(0x5C5C)
    chr_data = bytearray(rng.randrange(256) for _ in range(chr_banks * 1024))
    for k in range(chr_banks):
        chr_data[k * 1024] = 0x40 + k
    # mapper 5 in flags 6, NES 2.0 (flags 7 bits 2-3 = 2) with no PRG RAM, no CHR RAM
    header = bytes([0x4E, 0x45, 0x53, 0x1A, prg_banks // 2, chr_banks // 8, 0x50, 0x08]) + bytes(8)
    return header + bytes(prg) + bytes(chr_data)


def w(addr, val):
    return "LDA #$%02X\nSTA $%04X\n" % (val & 0xFF, addr)


def ppu_rd(addr):
    return "LDA #$%02X\nSTA $2006\nLDA #$%02X\nSTA $2006\nLDA $2007\nLDA $2007\nJSR lg\n" % (addr >> 8, addr & 0xFF)


def ppu_wr(addr, val):
    return "LDA #$%02X\nSTA $2006\nLDA #$%02X\nSTA $2006\nLDA #$%02X\nSTA $2007\n" % (addr >> 8, addr & 0xFF, val)


def rl(addr):
    return "LDA $%04X\nJSR lg\n" % addr


def start():
    return PREAMBLE + wait_vbl(1) + wait_vbl(2) + "LDA #$00\nSTA $F2\nLDA #$03\nSTA $F3\n"


def finish(p):
    return p + "done:\n    JMP done\nnmi:\n    RTI\nirq:\n    RTI\n" + LOG_SUBS + vectors()


def prg():
    p = start() + "JSR psig\nJSR csig\nJSR mt\n"                    # power-on state: mode 3, every window on the last bank
    sets = [(0x80, 0x81, 0x82, 0x83), (0x85, 0x86, 0x8A, 0x8F), (0xFF, 0xFE, 0xFD, 0xFC), (0x90, 0x91, 0x92, 0x93),
            (0x8C, 0x8D, 0x8E, 0x0F), (0x87, 0x89, 0x8B, 0x05), (0xA0, 0xC0, 0xE0, 0x7F), (0x81, 0x80, 0x8F, 0x8E)]
    for mode in (0, 1, 2, 3, 2, 1, 0, 3):
        p += w(0x5100, mode)
        for s in sets:
            for r, v in zip((0x5114, 0x5115, 0x5116, 0x5117), s):
                p += w(r, v if r != 0x5117 or mode != 3 else v | 0x80)
            p += "JSR psig\n"
        p += w(0x5100, mode | 0x04)                              # only the two low bits count
        p += "JSR psig\n"
    p += w(0x5100, 3) + w(0x5117, 0x8F)
    for v in (0x01, 0x07, 0x7F, 0x80, 0xFF):                      # $5113 selects work RAM, which the board does not have
        p += w(0x5113, v) + rl(0x6000) + rl(0x7FFF) + "JSR psig\n"
    # ROM is not writable and has no register
    p += "LDA #$99\nSTA $8000\nSTA $A000\nSTA $C000\nSTA $E000\nSTA $FFFF\nJSR psig\n" + rl(0x8000) + rl(0xE000)
    # open bus: nothing drives the bus in $5000-$5BFF (except the registers read below)
    for a in (0x5016, 0x5100, 0x5113, 0x5120, 0x5207, 0x5208, 0x5800, 0x5BFF):
        p += rl(a)
    # the multiplier
    for x, y in ((0, 0), (1, 1), (2, 3), (16, 16), (255, 255), (128, 2), (200, 100), (255, 1), (7, 9), (0, 255), (99, 33), (240, 17)):
        p += w(0x5205, x) + w(0x5206, y) + rl(0x5205) + rl(0x5206) + rl(0x5205)
    p += "LDA #$FF\nSTA $5205\nLDA $5205\nJSR lg\nLDA $5206\nJSR lg\n"
    return build(finish(p))


def chr_():
    c = "JSR csig\n"
    p = start() + c                                              # power-on: all banks $FF
    for mode in (0, 1, 2, 3):
        p += w(0x5101, mode) + c
        for i in range(8):                                        # A set: writing a register selects it for the CPU
            p += w(0x5120 + i, 0x11 + 9 * i + mode * 2) + c
        for i in range(4):                                        # B set
            p += w(0x5128 + i, 0x41 + 5 * i + mode) + c
        for i in (7, 3, 1, 0, 5):
            p += w(0x5120 + i, 0x70 + i) + c
        p += w(0x5101, mode) + c                                  # rewriting the mode re-applies both sets
        for v in (0x7F, 0x80, 0xFF, 0x00, 0x01):                  # numbers beyond the size
            p += w(0x5127, v) + w(0x512B, v ^ 0x55) + c
    for hi in (1, 2, 3, 0):
        p += w(0x5130, hi) + w(0x5121, 0x21) + c + w(0x512A, 0x33) + c
    p += w(0x5101, 5) + c                                        # only the two low bits count
    return build(finish(p))


def nt():
    p = start() + "JSR mt\n"
    for v in (0x00, 0x55, 0xAA, 0xFF, 0x44, 0xE4, 0x50, 0x1B, 0x24, 0xC6, 0xFE, 0x0F, 0xF0, 0x93):
        p += w(0x5105, v) + "JSR mt\n"
    # ExRAM through the CPU: the power-on contents, then every $5104 mode
    p += w(0x5105, 0x44)
    for i in range(16):
        p += rl(0x5C00 + i)
    for mode in (0, 1, 2, 3, 2, 0, 3):
        p += w(0x5104, mode)
        for i in (0, 1, 7, 0x3FF, 0x200):
            p += w(0x5C00 + i, 0x80 + 16 * mode + i) + rl(0x5C00 + i)
        p += rl(0x5800 + 0x3FF) + rl(0x5FFF) + rl(0x5C00)
    # ExRAM as a nametable: PPU writes land in it, the CPU sees them (and the other way round)
    p += w(0x5104, 0) + w(0x5105, 0xAA) + ppu_wr(0x2000 + 0x31, 0x6A) + ppu_wr(0x2400 + 0x32, 0x6B) + rl(0x5C31) + rl(0x5C32)
    p += w(0x5C33, 0x77) + ppu_rd(0x2033) + ppu_rd(0x2833)
    p += w(0x5104, 3) + w(0x5C34, 0x78) + rl(0x5C34) + ppu_wr(0x2034, 0x79) + rl(0x5C34) + ppu_rd(0x2434)
    # fill mode: tile and colour registers, PPU writes are ignored
    p += w(0x5105, 0xFF)
    for tile, col in ((0x00, 0x00), (0x5A, 0x01), (0xA5, 0x02), (0xFF, 0x03), (0x11, 0xFF), (0x22, 0xA6)):
        p += w(0x5106, tile) + w(0x5107, col)
        for a in (0x2000, 0x2005, 0x23BF, 0x23C0, 0x23C5, 0x23FF, 0x2400, 0x27C3, 0x2BC0, 0x2FFF):
            p += ppu_rd(a)
        p += ppu_wr(0x2005, 0xEE) + ppu_rd(0x2005) + ppu_wr(0x23C5, 0xEF) + ppu_rd(0x23C5)
    p += w(0x5105, 0x1B) + "JSR mt\n" + w(0x5105, 0xE4) + "JSR mt\n"
    return build(finish(p))


def tables_draw(seed, count=256):
    rng = random.Random(seed)
    ctls = [0x00, 0x08, 0x10, 0x18, 0x20, 0x28, 0x30, 0x38]
    vs, ctl, msk = [], [], []
    for f in range(count):
        vs.append((f // 2 + rng.randrange(2)) & 3 if f % 5 else rng.randrange(4))
        ctl.append(ctls[(f * 3 + f // 8) % 8] if f % 7 else ctls[rng.randrange(8)])
        msk.append(0x1E if f % 9 else rng.choice([0x1A, 0x16, 0x0E, 0x1E]))
    oam = []
    for n in range(64):
        oam += [rng.randrange(8, 232), rng.randrange(256), rng.choice([0x00, 0x01, 0x02, 0x03, 0x20, 0x40, 0x80, 0xE2]), rng.randrange(0, 248)]
    return vs, ctl, msk, oam


def chrdraw():
    vs, ctl, msk, oam = tables_draw(0xD2A3)
    sub = lambda name, base, count, mul: name + ":\n    LDX $12\n" + "".join(          # noqa: E731
        "    TXA\n    ASL A\n    CLC\n    ADC #$%02X\n    STA $%04X\n" % ((i * mul + 3) & 0xFF, base + i) for i in range(count)) + "    RTS\n"
    p = SETUP5 + """
    LDX #0
cp:
    LDA oam,X
    STA $0200,X
    INX
    BNE cp
    CLI
main:
    INC $10
    BNE main
    INC $11
    JMP main
nmi:
    PHA
    TXA
    PHA
    INC $12
    LDX $12
    LDA #$02
    STA $4014
    LDA vs,X
    STA $5101
    LDA $12
    AND #$01
    BNE odd
    JSR wa
    JSR wb
    JMP wd
odd:
    JSR wb
    JSR wa
wd:
    LDX $12
    LDA ctl,X
    ORA #$80
    STA $2000
    LDA msk,X
    STA $2001
    LDA #$00
    STA $2005
    STA $2005
    PLA
    TAX
    PLA
    RTI
irq:
    RTI
""" + sub("wa", 0x5120, 8, 13) + sub("wb", 0x5128, 4, 7) + "pal:\n    .byte " + PALETTE + "\n" + tbl("vs", vs) + tbl("ctl", ctl) + tbl("msk", msk) + tbl("oam", oam) + vectors()
    return build(p)


def tables_irq(seed, count=256):
    rng = random.Random(seed)
    ctrls = [0x08, 0x08, 0x00, 0x10, 0x18, 0x28, 0x38, 0x20, 0x30, 0x08]
    masks = [0x1E, 0x1E, 0x1C, 0x18, 0x0E, 0x08, 0x10, 0x00, 0x1E, 0x06, 0x1E]
    cmp_, ctl, msk, mode = [], [], [], []
    for f in range(count):
        ctl.append(ctrls[f % len(ctrls)] if f % 3 else 0x08)
        msk.append(masks[(f // 3) % len(masks)])
        cmp_.append(rng.choice([0, 1, 1, 2, 3, 5, 8, 13, 21, 34, 55, 89, 120, 200, 237, 238, 239, 240, 241, 255]))
        m = 0
        if rng.random() < 0.4: m |= 1       # the NMI reads $5204 (acknowledges) before arming
        if rng.random() < 0.15: m |= 2      # armed with the enable bit clear
        if rng.random() < 0.5: m |= 4       # the handler switches CHR banks
        m |= rng.randrange(4) << 3          # how the handler acknowledges: read, write $5203, write $5204 = 0, write $5204 = $80
        mode.append(m)
    return cmp_, ctl, msk, mode


def irq():
    cmp_, ctl, msk, mode = tables_irq(0x5115)
    p = SETUP5 + """
    CLI
main:
    INC $10
    BNE main
    INC $11
    JMP main
nmi:
    PHA
    TXA
    PHA
    INC $12
    LDX $12
    LDA $5204
    STA $0500,X
    LDA mode,X
    STA $15
    LDA ctl,X
    ORA #$80
    STA $2000
    LDA cmp,X
    STA $5203
    LDA $15
    AND #$01
    BEQ n1
    LDA $5204
n1:
    LDA #$80
    STA $5204
    LDA $15
    AND #$02
    BEQ n2
    LDA #$00
    STA $5204
n2:
    LDA msk,X
    STA $2001
    LDA #$00
    STA $2005
    STA $2005
    PLA
    TAX
    PLA
    RTI
irq:
    PHA
    TXA
    PHA
    LDX $14
    LDA $10
    STA $0300,X
    LDA $11
    STA $0301,X
    LDA $12
    STA $0302,X
    INX
    INX
    INX
    CPX #96
    BCC lok
    LDX #0
lok:
    STX $14
    INC $13
    LDA $15
    AND #$04
    BEQ noc
    LDA $13
    STA $5123
    AND #$0F
    STA $512A
noc:
    LDA $15
    AND #$18
    BEQ ack_r
    CMP #$08
    BEQ ack_c
    CMP #$10
    BEQ ack_d
    LDA #$80
    STA $5204
    JMP done_irq
ack_c:
    LDA $13
    AND #$7F
    STA $5203
    JMP done_irq
ack_d:
    LDA #$00
    STA $5204
    JMP done_irq
ack_r:
    LDA $5204
    STA $16
done_irq:
    PLA
    TAX
    PLA
    RTI
pal:
    .byte """ + PALETTE + "\n" + tbl("cmp", cmp_) + tbl("ctl", ctl) + tbl("msk", msk) + tbl("mode", mode) + vectors()
    return build(p)


def reset():
    """After every reset: log the mapping, then program non-default registers, enable the IRQ and count IRQs."""
    p = start() + "JSR psig\nJSR csig\nJSR mt\n"
    p += w(0x5100, 2) + w(0x5114, 0x83) + w(0x5115, 0x85) + w(0x5116, 0x87) + w(0x5117, 0x8B)
    p += w(0x5101, 3) + "".join(w(0x5120 + i, 0x20 + 3 * i) for i in range(8)) + "".join(w(0x5128 + i, 0x50 + i) for i in range(4))
    p += w(0x5105, 0x1B) + w(0x5106, 0x42) + w(0x5107, 0x01) + w(0x5104, 2) + w(0x5C03, 0x5A)
    p += w(0x5205, 11) + w(0x5206, 13)
    p += "JSR psig\nJSR csig\nJSR mt\n" + rl(0x5C03) + rl(0x5205)
    p += """    LDA #$40
    STA $4017
    LDA #$06
    STA $5203
    LDA #$80
    STA $5204
    LDA #$80
    STA $2000
    LDA #$1E
    STA $2001
    CLI
main:
    INC $10
    BNE main
    INC $11
    JMP main
nmi:
    RTI
irq:
    INC $20
    LDA $5204
    RTI
"""
    return build(p + LOG_SUBS + vectors())


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "test", "mapper_probe")
    os.makedirs(out, exist_ok=True)
    roms = {"m5_prg": prg(), "m5_chr": chr_(), "m5_nt": nt(), "m5_chrdraw": chrdraw(), "m5_irq": irq(), "m5_reset": reset()}
    for name, rom in roms.items():
        with open(os.path.join(out, name + ".nes"), "wb") as f:
            f.write(rom)
        print("%s: %d bytes" % (name, len(rom)))


if __name__ == "__main__":
    main()
