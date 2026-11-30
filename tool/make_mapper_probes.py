#!/usr/bin/env python3
"""Generate mapper probe ROMs (mappers 1, 2, 3 and 7) with the minimal assembler of make_probe_rom.py.

    python make_mapper_probes.py [outdir]        # default: <repo>/test/mapper_probe

Every probe writes its observations to RAM from $0300 and then idles, so the per-frame state dump
(and a reference emulator's dump of the same ROM) records what the mapper did.  PRG banks all carry the
same code image, so the program keeps running whichever bank a register change maps into a window; each
bank is told apart by one signature byte (image offset $3000, or $7F00 for 32 KB banks), and each 4 KB
CHR chunk by its first byte ($40 + chunk).  Data tables sit at image offset $2100 (CPU $E100, and $A100
while a bank is mapped at $A000) so that a write can hit a ROM byte of known value (bus conflicts).

nes1 itself models mapper 0 only, so these ROMs live apart from test/probe (which run_parity.ps1 feeds to
nes1); the runtime in nesrecomp1 is compared with FCEUX on them (tools/run_probe_gate.py there).
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from make_probe_rom import PREAMBLE, STUBS, assemble, vectors, wait_vbl  # noqa: E402

SIG16 = 0x3000
SIG32 = 0x7F00
SIG_BASE = 0x20          # PRG bank signature = SIG_BASE + bank
CHR_BASE = 0x40          # 4 KB CHR chunk signature = CHR_BASE + chunk


class Log:
    def __init__(self, base=0x300):
        self.n = base

    def __call__(self):
        a = self.n
        self.n += 1
        return a


def rd(addr, log):
    return "LDA $%04X\nSTA $%04X\n" % (addr, log())


def ppu_rd(addr, log):
    return "LDA #$%02X\nSTA $2006\nLDA #$%02X\nSTA $2006\nLDA $2007\nLDA $2007\nSTA $%04X\n" % (
        addr >> 8, addr & 0xFF, log())


def ppu_wr(addr, val):
    return "LDA #$%02X\nSTA $2006\nLDA #$%02X\nSTA $2006\nLDA #$%02X\nSTA $2007\n" % (addr >> 8, addr & 0xFF, val)


def mirror_test(log):
    s = "".join(ppu_wr(0x2000 + 0x400 * i + 5, 0x11 * (i + 1)) for i in range(4))
    return s + "".join(ppu_rd(0x2000 + 0x400 * i + 5, log) for i in range(4))


def mm(addr, val):
    """MMC1 serial write of a 5-bit value, LSB first."""
    s = "LDA #$%02X\n" % val
    for i in range(5):
        s += "STA $%04X\n" % addr
        if i < 4:
            s += "LSR A\n"
    return s


def prg_sigs16(log):
    return rd(0xB000, log) + rd(0xF000, log)


def chr_sigs(log):
    return ppu_rd(0x0000, log) + ppu_rd(0x1000, log)


def sel_write(index):
    """Write bank number 'index' to a ROM byte that already holds it (no bus conflict)."""
    return "LDA sel+%d\nSTA sel+%d\n" % (index, index)


TABLES = """
.org $E100
sel:
    .byte 0,1,2,3,4,5,6,7
cf1:
    .byte $01
cf2:
    .byte $00
cf3:
    .byte $FF
cf4:
    .byte $0F
selm:
    .byte $00,$10
cf5:
    .byte $80
"""
START = PREAMBLE + wait_vbl(1) + wait_vbl(2)
END = "done:\n    JMP done\n"


def build(mapper, program, base, banks16, chr_banks8, chr_ram_ok, mirroring=1, battery=False):
    """Assemble 'program' at 'base' ($C000 for 16 KB banks, $8000 for 32 KB banks) and wrap it in iNES."""
    mem = assemble(".org $%04X\n" % base + program)
    size = 0x4000 if base == 0xC000 else 0x8000
    image = bytearray([0xFF] * size)
    for addr, b in mem.items():
        if addr < base:
            raise ValueError("code below $%04X at %04X" % (base, addr))
        image[addr - base] = b
    sig = SIG16 if size == 0x4000 else SIG32
    if any(a - base == sig for a in mem):
        raise ValueError("program overlaps the signature byte")
    prg = bytearray()
    count = banks16 * 0x4000 // size
    for n in range(count):
        bank = bytearray(image)
        bank[sig] = SIG_BASE + n
        prg += bank
    chr_data = bytearray(chr_banks8 * 0x2000)
    for k in range(len(chr_data) // 0x1000):
        chr_data[k * 0x1000] = CHR_BASE + k
    header = bytes([0x4E, 0x45, 0x53, 0x1A, banks16, chr_banks8,
                    (mapper & 0x0F) << 4 | (mirroring & 1) | (2 if battery else 0), mapper & 0xF0]) + bytes(8)
    return header + bytes(prg) + bytes(chr_data)


def tail():
    return STUBS + vectors()


def uxrom():
    log = Log()
    p = START + """
    LDX #0
sel_loop:
    LDA sel,X
    STA sel,X
    LDA $B000
    STA $0300,X
    LDA $F000
    STA $0310,X
    INX
    CPX #8
    BNE sel_loop
"""
    log.n = 0x320
    p += "LDA #2\nSTA cf1\n" + rd(0xB000, log)           # 2 & $01
    p += "LDA #5\nSTA cf2\n" + rd(0xB000, log)           # 5 & $00
    p += "LDA #$0F\nSTA cf3\n" + rd(0xB000, log)         # bank number above the last bank
    p += "LDA #$12\nSTA cf3\n" + rd(0xB000, log)
    p += "LDA #4\nSTA $8000\n" + rd(0xB000, log) + rd(0xF000, log)   # ROM byte at $8000 is code
    p += "LDA #5\nSTA $FFFF\n" + rd(0xB000, log)         # ROM byte at $FFFF is the IRQ vector high byte
    p += ppu_wr(0x0000, 0x77) + ppu_wr(0x1FFF, 0x66) + ppu_rd(0x0000, log) + ppu_rd(0x1FFF, log)
    p += mirror_test(log)
    p += "LDA #$A5\nSTA $6000\nSTA $7FFF\n" + rd(0x6000, log) + rd(0x7FFF, log)
    return build(2, p + END + TABLES + tail(), 0xC000, 8, 0, True)


def cnrom():
    log = Log()
    p = START + """
    LDX #0
sel_loop:
    LDA sel,X
    STA sel,X
    LDA #0
    STA $2006
    STA $2006
    LDA $2007
    LDA $2007
    STA $0300,X
    LDA #$10
    STA $2006
    LDA #0
    STA $2006
    LDA $2007
    LDA $2007
    STA $0310,X
    INX
    CPX #8
    BNE sel_loop
"""
    log.n = 0x320
    p += "LDA #2\nSTA cf1\n" + chr_sigs(log)
    p += "LDA #3\nSTA cf2\n" + chr_sigs(log)
    p += "LDA #$07\nSTA cf3\n" + chr_sigs(log)
    p += "LDA #$0F\nSTA cf3\n" + chr_sigs(log)
    p += "LDA #1\nSTA $8000\n" + chr_sigs(log)             # ROM byte at $8000 is code
    p += "LDA #2\nSTA $FFFF\n" + chr_sigs(log)
    p += mirror_test(log)
    p += "LDA #$A5\nSTA $6000\n" + rd(0x6000, log)
    return build(3, p + END + TABLES + tail(), 0x8000, 2, 4, False)


def axrom():
    log = Log()
    p = START + """
    LDX #0
sel_loop:
    LDA sel,X
    STA sel,X
    LDA $FF00
    STA $0300,X
    INX
    CPX #8
    BNE sel_loop
"""
    log.n = 0x320
    p += "LDA #2\nSTA cf1\n" + rd(0xFF00, log)
    p += "LDA #$12\nSTA cf1\n" + rd(0xFF00, log)
    p += "LDA #$07\nSTA cf3\n" + rd(0xFF00, log)
    p += "LDA #3\nSTA cf4\n" + rd(0xFF00, log)
    # single-screen select: bit 4 chooses the nametable page; each page keeps its own contents
    p += "LDA selm\nSTA selm\n" + ppu_wr(0x2005, 0x11)
    p += "LDA selm+1\nSTA selm+1\n" + ppu_wr(0x2005, 0x22)
    p += "".join(ppu_rd(0x2005 + 0x400 * i, log) for i in range(4))
    p += "LDA selm\nSTA selm\n" + "".join(ppu_rd(0x2005 + 0x400 * i, log) for i in range(4))
    p += "LDA #$10\nSTA cf2\n" + ppu_rd(0x2005, log)           # conflict with ROM $00 selects page 0
    p += "LDA #$10\nSTA cf3\n" + ppu_rd(0x2005, log)           # ROM $FF: page 1
    p += ppu_wr(0x0000, 0x77) + ppu_wr(0x1FFF, 0x66) + ppu_rd(0x0000, log) + ppu_rd(0x1FFF, log)
    p += "LDA #$A5\nSTA $6000\n" + rd(0x6000, log)
    return build(7, p + END + TABLES + tail(), 0x8000, 8, 0, True, mirroring=0)


def mmc1():
    log = Log()
    p = START
    p += prg_sigs16(log) + chr_sigs(log)                      # power-on state
    p += mm(0x8000, 0x0F)                                     # PRG mode 3, 8 KB CHR, horizontal
    for i in range(8):
        p += mm(0xE000, i) + prg_sigs16(log)
    p += mm(0x8000, 0x0B)                                     # PRG mode 2: first bank fixed at $8000
    for i in range(8):
        p += mm(0xE000, i) + prg_sigs16(log)
    for ctl in (0x03, 0x07):                                  # 32 KB PRG modes
        p += mm(0x8000, ctl)
        for i in (0, 1, 3, 5, 6):
            p += mm(0xE000, i) + prg_sigs16(log)
    p += mm(0x8000, 0x0F) + mm(0xE000, 0)
    for i in (0, 1, 2, 5, 15):                                # 8 KB CHR mode ignores the low bit
        p += mm(0xA000, i) + chr_sigs(log)
    p += mm(0xC000, 9) + chr_sigs(log)                        # CHR register 1 is unused in 8 KB mode
    p += mm(0x8000, 0x1F)                                     # 4 KB CHR mode
    for a, b in ((7, 12), (3, 1), (31, 0)):
        p += mm(0xA000, a) + mm(0xC000, b) + chr_sigs(log)
    for m in range(4):
        p += mm(0x8000, 0x0C | m) + mirror_test(log)
    # reset bit: forces PRG mode 3
    p += mm(0x8000, 0x0B) + mm(0xE000, 2) + prg_sigs16(log)
    p += "LDA #$80\nSTA $8000\n" + prg_sigs16(log)
    p += mm(0xE000, 3) + prg_sigs16(log)
    # a partial sequence is discarded by the reset bit
    p += mm(0x8000, 0x0B)
    p += "LDA #1\nSTA $E000\nSTA $E000\nSTA $E000\nLDA #$80\nSTA $E000\n" + mm(0xE000, 6) + prg_sigs16(log)
    p += mm(0x8000, 0x1F) + mm(0xA000, 0)
    # a read-modify-write instruction writes twice in consecutive cycles; the second write is ignored
    p += "LDA #1\nSTA $A000\nSTA $A000\nLDA #0\nSTA $A000\nSTA $A000\nINC $A108\n"
    p += chr_sigs(log) + mm(0xA000, 7) + chr_sigs(log)
    # read-modify-write of a ROM byte $80: a reset-bit write followed by $40 on the next cycle
    p += "LSR cf5\n" + mm(0xA000, 9) + chr_sigs(log)
    # PRG RAM
    p += mm(0xE000, 3)
    p += "LDA #$A5\nSTA $6000\nLDA #$3C\nSTA $7FFF\n" + rd(0x6000, log) + rd(0x7FFF, log)
    p += mm(0xE000, 0x13) + "LDA #$11\nSTA $6001\n" + rd(0x6000, log) + rd(0x6001, log)   # RAM disabled
    p += mm(0xE000, 3) + rd(0x6000, log) + rd(0x6001, log)
    # registers decode only address bits 13 and 14
    p += mm(0x9FFF, 0x1B) + mm(0xFFFF, 5) + mm(0xBFFF, 6) + mm(0xDFFF, 9)
    p += prg_sigs16(log) + chr_sigs(log) + mirror_test(log)
    return build(1, p + END + TABLES + tail(), 0xC000, 8, 16, False, battery=True)


def reset_probe(mapper):
    """First boot sets non-default mapper state and idles; a boot that finds the magic is a soft reset."""
    log0, log1 = Log(0x300), Log(0x340)
    if mapper == 1:
        setup = mm(0x8000, 0x1A) + mm(0xE000, 5) + mm(0xA000, 9) + mm(0xC000, 13)

        def report(log):
            return prg_sigs16(log) + chr_sigs(log) + mirror_test(log)
    elif mapper == 2:
        setup = sel_write(5) + ppu_wr(0x0000, 0x77)

        def report(log):
            return prg_sigs16(log) + ppu_rd(0x0000, log)
    elif mapper == 3:
        setup = sel_write(2) + "LDA #$A5\nSTA $6001\n"

        def report(log):
            return chr_sigs(log) + rd(0x6001, log)
    else:
        setup = "LDA selm+1\nSTA selm+1\nLDA #3\nSTA cf4\n" + ppu_wr(0x2005, 0x33)

        def report(log):
            return rd(0xFF00, log) + ppu_rd(0x2005, log)
    p = """
reset:
    SEI
    CLD
    LDX #$FF
    TXS
    LDA #0
    STA $2000
    STA $2001
""" + wait_vbl(1) + wait_vbl(2) + """
    LDA $07F0
    CMP #$A5
    BNE first
    JMP resumed
first:
    LDA #$A5
    STA $07F0
""" + report(log0) + rd(0x6000, log0) + setup + "LDA #$5C\nSTA $6000\n" + """
armed:
    JMP armed
resumed:
""" + report(log1) + rd(0x6000, log1) + END
    base, banks16, chr8 = {1: (0xC000, 8, 16), 2: (0xC000, 8, 0), 3: (0x8000, 2, 4), 7: (0x8000, 8, 0)}[mapper]
    return build(mapper, p + TABLES + tail(), base, banks16, chr8, chr8 == 0,
                 mirroring=0 if mapper == 7 else 1, battery=mapper == 1)


PROBES = {
    "m1_mmc1": ("MMC1 serial port, PRG/CHR modes, mirroring, reset bit, RMW writes, PRG RAM", mmc1),
    "m2_uxrom": ("UxROM bank select, bus conflicts, CHR-RAM", uxrom),
    "m3_cnrom": ("CNROM CHR bank select and bus conflicts", cnrom),
    "m7_axrom": ("AxROM 32 KB bank select, single-screen select, bus conflicts", axrom),
}
for _m, _n in ((1, "m1_reset"), (2, "m2_reset"), (3, "m3_reset"), (7, "m7_reset")):
    PROBES[_n] = ("mapper %d state after a soft reset and a power cycle" % _m, (lambda m=_m: reset_probe(m)))


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    outdir = sys.argv[1] if len(sys.argv) > 1 else os.path.join(here, "..", "test", "mapper_probe")
    os.makedirs(outdir, exist_ok=True)
    for name, (desc, fn) in sorted(PROBES.items()):
        data = fn()
        with open(os.path.join(outdir, name + ".nes"), "wb") as f:
            f.write(data)
        print("%-12s %7d bytes  %s" % (name + ".nes", len(data), desc))


if __name__ == "__main__":
    main()
