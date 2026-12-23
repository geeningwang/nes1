#!/usr/bin/env python3
"""Generate mapper 91 probe ROMs with the minimal assembler of make_probe_rom.py.

    python make_mapper91_probes.py [outdir]        # default: <repo>/test/mapper_probe

Mapper 91 (the "Hummer"/JY-like board of Street Fighter III): registers sit in $6000-$7FFF, not in ROM space.
    $6000-$6FFF  (address bits 0-1) four 2 KB CHR banks
    $7000/$7001  8 KB PRG banks at $8000 / $A000; the last two 8 KB banks are fixed at $C000 / $E000
    $7002        clear and disable the IRQ counter, $7003 enable it (the counter clocks once per rendered line, raises the
                 IRQ when it reaches 8)

Layout: 64 KB PRG (eight 8 KB banks, the program in the last one at $E100; the first byte of every bank is its signature
$20 + bank) and 64 KB CHR of fixed pseudo-random data (the first byte of every 1 KB bank is its number $40 + bank, read back
through $2007).  Observations go to RAM from $0300; the per-scanline state dump of a reference emulator and of ours must agree.

  m91_banks   PRG and CHR registers: wrap-around of bank numbers, address decoding, reads of $6000-$7FFF, ROM writes ignored
  m91_irq     counter driven by a 256-frame table: PPUCTRL / PPUMASK variants, arm / disarm / acknowledge from the handler
  m91_reset   registers and IRQ after a soft reset and a power cycle
"""
import os
import random
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from make_mapper_probes import mirror_test, rd  # noqa: E402,F401
from make_mmc3_probes import LOG_SUBS, PALETTE, SETUP, tbl  # noqa: E402
from make_probe_rom import PREAMBLE, assemble, vectors, wait_vbl  # noqa: E402

BASE = 0xE000
CODE = 0xE100


def build(program, mirroring, prg_banks=8, chr_banks=64):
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
    rng = random.Random(0x91A1)
    chr_data = bytearray(rng.randrange(256) for _ in range(chr_banks * 1024))
    for k in range(chr_banks):
        chr_data[k * 1024] = 0x40 + k
    # mapper 91 = $5B: low nibble in flags 6, high nibble in flags 7
    header = bytes([0x4E, 0x45, 0x53, 0x1A, prg_banks // 2, chr_banks // 8, 0xB0 | (mirroring & 1), 0x50]) + bytes(8)
    return header + bytes(prg) + bytes(chr_data)


def banks(mirroring):
    c = "JSR csig\n"
    pg = "JSR psig\n"
    mt = "JSR mt\n"
    rl = lambda a: "LDA $%04X\nJSR lg\n" % a      # noqa: E731
    p = PREAMBLE + wait_vbl(1) + wait_vbl(2) + "LDA #$00\nSTA $F2\nLDA #$03\nSTA $F3\n"
    p += pg + c + mt                                          # power-on state
    for r in (0, 1):                                          # PRG registers, numbers beyond the size
        for v in (0, 1, 2, 5, 6, 7, 8, 9, 15, 16, 0x3F, 0x80, 0xFF):
            p += "LDA #$%02X\nSTA $%04X\n" % (v, 0x7000 + r) + pg
    p += "LDA #$02\nSTA $7000\nLDA #$05\nSTA $7001\n" + pg
    for r in range(4):                                        # CHR registers: 2 KB banks, numbers beyond the size
        for v in (0, 1, 2, 3, 7, 15, 31, 32, 33, 63, 64, 255):
            p += "LDA #$%02X\nSTA $%04X\n" % (v, 0x6000 + r) + c
    # address decoding: only address bits 0-1 count within each half
    p += "LDA #$06\nSTA $7004\nLDA #$03\nSTA $7005\n" + pg                  # $7004/$7005 = $7000/$7001
    p += "LDA #$01\nSTA $7FF8\nLDA #$04\nSTA $7FF9\n" + pg
    p += "LDA #$09\nSTA $6004\nLDA #$0B\nSTA $6FFD\nLDA #$0D\nSTA $6802\nLDA #$11\nSTA $63FF\n" + c
    # the registers are not work RAM: reads of $6000-$7FFF return the open bus
    p += rl(0x6000) + rl(0x6001) + rl(0x7000) + rl(0x7FFF)
    # ROM is not writable and has no register
    p += "LDA #$99\nSTA $8000\nSTA $A000\nSTA $E000\nSTA $FFFF\n" + pg + c + rl(0x8000) + rl(0xE000)
    p += "done:\n    JMP done\n" + "nmi:\n    RTI\nirq:\n    RTI\n" + LOG_SUBS + vectors()
    return build(p, mirroring)


def tables(seed, count=256):
    rng = random.Random(seed)
    ctrls = [0x08, 0x08, 0x00, 0x10, 0x18, 0x28, 0x38, 0x20, 0x30, 0x08]
    masks = [0x1E, 0x1E, 0x1C, 0x18, 0x0E, 0x08, 0x10, 0x00, 0x1E, 0x06, 0x1E]
    ctl, msk, mode = [], [], []
    for f in range(count):
        ctl.append(ctrls[f % len(ctrls)] if f % 3 else 0x08)
        msk.append(masks[(f // 3) % len(masks)])
        m = 0
        if rng.random() < 0.5: m |= 1       # write $7002 before arming
        if rng.random() < 0.1: m |= 2       # do not arm at all
        if rng.random() < 0.4: m |= 4       # the handler switches CHR and PRG banks
        if rng.random() < 0.2: m |= 8       # the handler leaves the IRQ disabled
        if rng.random() < 0.1: m |= 16      # the handler does not acknowledge (level IRQ)
        mode.append(m)
    return ctl, msk, mode


def irq():
    ctl, msk, mode = tables(0x9191)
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
    INC $12
    LDX $12
    LDA mode,X
    STA $15
    AND #$01
    BEQ n1
    STA $7002
n1:
    LDA ctl,X
    ORA #$80
    STA $2000
    LDA msk,X
    STA $2001
    LDA $15
    AND #$02
    BNE n2
    STA $7003
n2:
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
    STA $6001
    AND #$03
    STA $7000
noc:
    LDA $15
    AND #$10
    BNE done_irq
    STA $7002
    LDA $15
    AND #$08
    BNE done_irq
    STA $7003
done_irq:
    PLA
    TAX
    PLA
    RTI
pal:
    .byte """ + PALETTE + "\n" + tbl("ctl", ctl) + tbl("msk", msk) + tbl("mode", mode) + vectors()
    return build(p, 0)


def reset():
    """After every reset: log the bank signatures, then program non-default registers, enable the IRQ and count IRQs."""
    p = PREAMBLE + wait_vbl(1) + wait_vbl(2) + "LDA #$00\nSTA $F2\nLDA #$03\nSTA $F3\nJSR psig\nJSR csig\n"
    p += """    LDA #$03
    STA $7000
    LDA #$05
    STA $7001
    LDA #$07
    STA $6000
    LDA #$09
    STA $6001
    LDA #$0B
    STA $6002
    LDA #$0D
    STA $6003
    JSR psig
    JSR csig
    LDA #$40
    STA $4017
    LDA #$00
    STA $7002
    STA $7003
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
    LDA #$00
    STA $7002
    STA $7003
    RTI
"""
    return build(p + LOG_SUBS + vectors(), 0)


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "test", "mapper_probe")
    os.makedirs(out, exist_ok=True)
    roms = {"m91_banks_h": banks(0), "m91_banks_v": banks(1), "m91_irq": irq(), "m91_reset": reset()}
    for name, rom in roms.items():
        with open(os.path.join(out, name + ".nes"), "wb") as f:
            f.write(rom)
        print("%s: %d bytes" % (name, len(rom)))


if __name__ == "__main__":
    main()
