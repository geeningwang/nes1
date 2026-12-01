#!/usr/bin/env python3
"""Generate MMC3 (mapper 4) probe ROMs with the minimal assembler of make_probe_rom.py.

    python make_mmc3_probes.py [outdir]        # default: <repo>/test/mapper_probe

Layout shared by all probes: 64 KB PRG (eight 8 KB banks, the program in the last one at $E100, the first byte of every
bank is its signature $20 + bank) and 64 KB CHR of fixed pseudo-random data (so a wrong 1 KB bank changes the picture;
the first byte of every 1 KB bank is its number $40 + bank, read back through $2007).  Observations go to RAM from $0300;
the per-scanline state dump of a reference emulator and of ours must then agree.

  m4_banks_h / m4_banks_v  bank registers, both modes, wrap-around of bank numbers, mirroring, WRAM, address decoding
                           (the header's mirroring differs between the two)
  m4_irq                   scanline counter driven by a 256-frame table: PPUCTRL/PPUMASK/latch/ack variants, CHR and mirroring
                           changes from inside the IRQ handler
  m4_sweep_on / _off       rendering switched on / off at every CPU-cycle offset across about two scanlines, IRQ every line
  m4_reset / m4_reset_b    registers, IRQ and work RAM after a soft reset and a power cycle (without / with battery)
"""
import os
import random
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from make_mapper_probes import Log, mirror_test, ppu_rd, ppu_wr, rd  # noqa: E402
from make_probe_rom import PREAMBLE, assemble, vectors, wait_vbl  # noqa: E402

BASE = 0xE000           # CPU address of the last (fixed) bank
CODE = 0xE100


def build(program, mirroring, battery=False, prg_banks=8, chr_banks=64):
    mem = assemble(".org $%04X\n" % CODE + program)
    last = bytearray([0xFF] * 0x2000)
    for addr, b in mem.items():
        if addr < BASE:
            raise ValueError("code below $E000 at %04X" % addr)
        last[addr - BASE] = b
    prg = bytearray()
    for n in range(prg_banks):
        bank = bytearray(last) if n == prg_banks - 1 else bytearray([0xFF] * 0x2000)
        bank[0] = 0x20 + n
        prg += bank
    rng = random.Random(0x4D4D43)
    chr_data = bytearray(rng.randrange(256) for _ in range(chr_banks * 1024))
    for k in range(chr_banks):
        chr_data[k * 1024] = 0x40 + k
    header = bytes([0x4E, 0x45, 0x53, 0x1A, prg_banks // 2, chr_banks // 8, 0x40 | (mirroring & 1) | (2 if battery else 0), 0x00]) + bytes(8)
    return header + bytes(prg) + bytes(chr_data)


def mw(cmd, val):
    return "LDA #$%02X\nSTA $8000\nLDA #$%02X\nSTA $8001\n" % (cmd, val)


def prg_sigs(log):
    return "".join(rd(a, log) for a in (0x8000, 0xA000, 0xC000, 0xE000))


def chr_sigs(log):
    return "".join(ppu_rd(0x0400 * i, log) for i in range(8))


# ---------------------------------------------------------------------------------------------------------------------

LOG_SUBS = """
lg:
    LDY #0
    STA ($F2),Y
    INC $F2
    BNE lgd
    INC $F3
lgd:
    RTS
psig:
    LDA $8000
    JSR lg
    LDA $A000
    JSR lg
    LDA $C000
    JSR lg
    LDA $E000
    JSR lg
    RTS
csig:
""" + "".join("""    LDA #$%02X
    STA $2006
    LDA #$00
    STA $2006
    LDA $2007
    LDA $2007
    JSR lg
""" % (0x04 * i) for i in range(8)) + """    RTS
mt:
""" + "".join(ppu_wr(0x2000 + 0x400 * i + 5, 0x11 * (i + 1)) for i in range(4)) + "".join(
    ppu_rd(0x2000 + 0x400 * i + 5, Log(0x0200)) .replace("STA $0200", "JSR lg\n;") for i in range(4)) + """    RTS
"""


def banks(mirroring):
    c = "JSR csig\n"
    pg = "JSR psig\n"
    mt = "JSR mt\n"
    rl = lambda a: "LDA $%04X\nJSR lg\n" % a      # noqa: E731
    p = PREAMBLE + wait_vbl(1) + wait_vbl(2) + "LDA #$00\nSTA $F2\nLDA #$03\nSTA $F3\n"
    p += pg + c + mt                                                # power-on state
    p += "LDA #$01\nSTA $A000\n" + mt                               # horizontal
    p += "LDA #$00\nSTA $A000\n" + mt                               # vertical
    p += "LDA #$FE\nSTA $A000\n" + mt                               # only bit 0 counts
    p += "LDA #$03\nSTA $A000\n" + mt
    # PRG registers, both modes, numbers beyond the size
    for cmd in (0x06, 0x46):
        for v in (0, 1, 2, 5, 6, 7, 8, 9, 15, 16, 0x3F, 0x7F, 0x80, 0xFF):
            p += mw(cmd, v) + pg
    for cmd in (0x07, 0x47):
        for v in (0, 3, 4, 7, 8, 0xFE, 0xFF):
            p += mw(cmd, v) + pg
    p += mw(0x06, 2) + mw(0x07, 5) + pg
    p += "LDA #$46\nSTA $8000\n" + pg                              # the mode bit alone swaps the windows
    p += "LDA #$06\nSTA $8000\n" + pg
    # CHR registers: 2 KB banks (low bit ignored), 1 KB banks, the inversion bit
    for cmd in (0x00, 0x80):
        for r in range(6):
            for v in ((0, 1, 2, 3, 7, 255) if r < 2 else (0, 1, 3, 7, 21, 63, 64, 255)):
                p += mw(cmd | r, v) + c
    p += "LDA #$00\nSTA $8000\n" + c                                # inversion bit alone
    p += "LDA #$80\nSTA $8000\n" + c
    p += "LDA #$20\nSTA $8000\n" + c                                # bit 5 is not decoded
    p += "LDA #$28\nSTA $8000\nLDA #$09\nSTA $8001\n" + c           # command number is cmd & 7
    # work RAM, with the protect register in every state (FCEUX does not model it)
    p += "LDA #$00\nSTA $A001\nLDA #$A5\nSTA $6000\nLDA #$3C\nSTA $7FFF\n" + rl(0x6000) + rl(0x7FFF)
    p += "LDA #$80\nSTA $A001\nLDA #$11\nSTA $6001\n" + rl(0x6001)
    p += "LDA #$40\nSTA $A001\nLDA #$22\nSTA $6002\n" + rl(0x6002)
    # address decoding: registers repeat every 8 KB, the low bit chooses the odd register
    p += "LDA #$06\nSTA $9FFE\nLDA #$03\nSTA $9FFF\n" + pg
    p += "LDA #$07\nSTA $9000\nLDA #$05\nSTA $9001\n" + pg
    p += "LDA #$01\nSTA $BFFE\n" + mt
    p += "LDA #$00\nSTA $B000\n" + mt
    p += "LDA #$02\nSTA $8002\nLDA #$09\nSTA $8003\n" + c         # $8002/$8003 behave like $8000/$8001
    # ROM is not writable
    p += "LDA #$99\nSTA $E000\n" + rl(0xE000)
    p += "done:\n    JMP done\n" + "nmi:\n    RTI\nirq:\n    RTI\n" + LOG_SUBS + vectors()
    return build(p, mirroring)


# ---------------------------------------------------------------------------------------------------------------------

PALETTE = ",".join("$%02X" % v for v in (
    0x0F, 0x01, 0x21, 0x31, 0x0F, 0x06, 0x16, 0x26, 0x0F, 0x09, 0x19, 0x29, 0x0F, 0x0C, 0x1C, 0x2C,
    0x0F, 0x01, 0x21, 0x31, 0x0F, 0x06, 0x16, 0x26, 0x0F, 0x09, 0x19, 0x29, 0x0F, 0x0C, 0x1C, 0x2C))

SETUP = PREAMBLE + """
    LDA #$40
    STA $4017
    LDA #0
    STA $E000
    STA $10
    STA $11
    STA $12
    STA $13
    STA $14
    STA $15
    STA $20
""" + wait_vbl(1) + wait_vbl(2) + """
    LDA #$3F
    STA $2006
    LDA #$00
    STA $2006
    LDX #0
pl:
    LDA pal,X
    STA $2007
    INX
    CPX #32
    BNE pl
    LDA #$20
    STA $2006
    LDA #$00
    STA $2006
    LDX #0
    LDY #8
fill:
    TXA
    STA $2007
    INX
    BNE fill
    DEY
    BNE fill
    LDA $2002
    LDA #$00
    STA $2005
    STA $2005
    LDA #$80
    STA $2000
"""


def tables(seed, count=256):
    rng = random.Random(seed)
    ctrls = [0x08, 0x08, 0x00, 0x10, 0x18, 0x28, 0x38, 0x20, 0x30, 0x08]
    masks = [0x1E, 0x1E, 0x1C, 0x18, 0x0E, 0x08, 0x10, 0x00, 0x1E, 0x06, 0x1E]
    lat, ctl, msk, mode = [], [], [], []
    for f in range(count):
        ctl.append(ctrls[f % len(ctrls)] if f % 3 else 0x08)
        msk.append(masks[(f // 3) % len(masks)])
        lat.append(rng.choice([0, 0, 1, 1, 2, 3, 4, 7, 8, 13, 21, 34, 55, 89, 120, 200, 255]))
        m = 0
        if rng.random() < 0.7: m |= 1       # write $C001 (reload)
        if rng.random() < 0.5: m |= 2       # write $E000 before arming
        if rng.random() < 0.08: m |= 4      # do not arm at all
        if rng.random() < 0.3: m |= 8       # the handler switches CHR bank and mirroring
        if rng.random() < 0.15: m |= 16     # the handler leaves the IRQ disabled
        if rng.random() < 0.06: m |= 32     # the handler does not acknowledge (level IRQ)
        mode.append(m)
    return lat, ctl, msk, mode


def tbl(name, values):
    out = name + ":\n"
    for i in range(0, len(values), 16):
        out += "    .byte " + ",".join("$%02X" % v for v in values[i:i + 16]) + "\n"
    return out


def irq():
    lat, ctl, msk, mode = tables(0x1A9)
    p = SETUP + """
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
    TYA
    PHA
    LDA #$00
    STA $E000
    INC $12
    LDX $12
    LDA mode,X
    STA $15
    LDA ctl,X
    ORA #$80
    STA $2000
    LDA lat,X
    STA $C000
    LDA $15
    AND #$01
    BEQ nr
    STA $C001
nr:
    LDA $15
    AND #$04
    BNE nd
    STA $E001
nd:
    LDA msk,X
    STA $2001
    LDA #$00
    STA $2005
    STA $2005
    PLA
    TAY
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
    AND #$08
    BEQ noc
    LDA #$02
    STA $8000
    LDA $13
    STA $8001
    LDA $13
    AND #$01
    STA $A000
noc:
    LDA $15
    AND #$20
    BNE done_irq
    STA $E000
    LDA $15
    AND #$10
    BNE done_irq
    STA $E001
done_irq:
    PLA
    TAX
    PLA
    RTI
pal:
    .byte """ + PALETTE + "\n" + tbl("lat", lat) + tbl("ctl", ctl) + tbl("msk", msk) + tbl("mode", mode) + vectors()
    return build(p, 0)


# ---------------------------------------------------------------------------------------------------------------------

def sweep(turn_on):
    """Rendering is switched on (or off) at CPU-cycle offset f after a fixed delay from the NMI, f = 0..255, one per
    frame; the IRQ fires on every counted line and only counts (the per-line RAM digest shows which lines were counted)."""
    # delay of 5a + 7b cycles for every wanted extra e = a*5 + b*7 - 96 + e0
    ta, tb = [], []
    for e in range(256):
        total = 96 + e
        for b in range(1, 40):
            if (total - 7 * b) % 5 == 0 and (total - 7 * b) // 5 >= 1:
                ta.append((total - 7 * b) // 5)
                tb.append(b)
                break
        else:
            raise ValueError(e)
    init_on = "LDA #$00\n" if turn_on else "LDA #$1E\n"
    final = "LDA #$1E\n" if turn_on else "LDA #$00\n"
    p = SETUP.replace("LDA #$80\n    STA $2000\n", "LDA #$88\n    STA $2000\n") + """
    LDA #$00
    STA $C000
    STA $C001
    STA $E001
    CLI
wait:
    LDA $20
    BEQ wait
    LDA #$00
    STA $20
    LDY #$05
d1:
    LDX #$00
d2:
    DEX
    BNE d2
    DEY
    BNE d1
    LDX $12
    LDA ta,X
    TAY
d3:
    DEY
    BNE d3
    LDA tb,X
    TAY
d4:
    NOP
    DEY
    BNE d4
    """ + final + """
    STA $2001
    INC $12
    JMP wait
nmi:
    PHA
    LDA #$01
    STA $20
    """ + init_on + """
    STA $2001
    LDA #$00
    STA $2005
    STA $2005
    PLA
    RTI
irq:
    PHA
    INC $13
    STA $E000
    STA $E001
    PLA
    RTI
pal:
    .byte """ + PALETTE + "\n" + tbl("ta", ta) + tbl("tb", tb) + vectors()
    return build(p, 0)


# ---------------------------------------------------------------------------------------------------------------------

def reset_probe(battery):
    """First boot leaves non-default state and idles with an armed IRQ; a boot that finds the magic is a soft reset."""
    log0, log1 = Log(0x300), Log(0x340)

    def report(log):
        return prg_sigs(log) + chr_sigs(log) + mirror_test(log) + rd(0x6000, log)

    p = """
reset:
    SEI
    CLD
    LDX #$FF
    TXS
    LDA #0
    STA $2000
    STA $2001
    LDA #$40
    STA $4017
""" + wait_vbl(1) + wait_vbl(2) + """
    LDA $07F0
    CMP #$A5
    BNE first
    JMP resumed
first:
    LDA #$A5
    STA $07F0
""" + report(log0) + mw(0x46, 5) + mw(0x47, 9) + mw(0x42, 13) + mw(0x40, 6) + mw(0x45, 21) + "LDA #$01\nSTA $A000\n" + """
    LDA #$5C
    STA $6000
    LDA #$02
    STA $C000
    STA $C001
    STA $E001
    LDA #$00
    STA $2005
    STA $2005
    LDA #$80
    STA $2000
    LDA #$1E
    STA $2001
    CLI
armed:
    JMP armed
nmi:
    INC $0390
    RTI
irq:
    INC $0391
    STA $E000
    STA $E001
    RTI
resumed:
    CLI
""" + report(log1) + """
    LDA #$00
    STA $0391
    LDA #$80
    STA $2000
    LDA #$1E
    STA $2001
    LDA $2002
    LDA #$00
    STA $2005
    STA $2005
    LDX #$0A
wl:
""" + wait_vbl(7) + """
    DEX
    BNE wl
    LDA $0391
    STA $0392
done:
    JMP done
""" + vectors()
    return build(p, 0, battery=battery)


PROBES = {
    "m4_banks_h": ("MMC3 bank registers, modes, mirroring, WRAM, decoding (header: horizontal)", lambda: banks(0)),
    "m4_banks_v": ("MMC3 bank registers, modes, mirroring, WRAM, decoding (header: vertical)", lambda: banks(1)),
    "m4_irq": ("MMC3 scanline counter with 256 frames of PPUCTRL/PPUMASK/latch/ack variants", irq),
    "m4_sweep_on": ("MMC3 counter clocks while rendering is switched on at every cycle offset", lambda: sweep(True)),
    "m4_sweep_off": ("MMC3 counter clocks while rendering is switched off at every cycle offset", lambda: sweep(False)),
    "m4_reset": ("MMC3 registers, IRQ and work RAM after a soft reset and a power cycle", lambda: reset_probe(False)),
    "m4_reset_b": ("MMC3 (battery) registers, IRQ and work RAM after a soft reset and a power cycle", lambda: reset_probe(True)),
}


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    outdir = sys.argv[1] if len(sys.argv) > 1 else os.path.join(here, "..", "test", "mapper_probe")
    os.makedirs(outdir, exist_ok=True)
    for name, (desc, fn) in sorted(PROBES.items()):
        data = fn()
        with open(os.path.join(outdir, name + ".nes"), "wb") as f:
            f.write(data)
        print("%-14s %7d bytes  %s" % (name + ".nes", len(data), desc))


if __name__ == "__main__":
    main()
