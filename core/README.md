# nes1 core

The portable emulator core of nes1: CPU, PPU, APU, bus, mappers and the frame scheduler of one NES machine, in C++17 with a
C API (`include/nrt.h`). It is the behaviour nes1 verified against FCEUX 2.6.6 (doc/parity_spec.md), made portable and
extended to the mappers of the NES-Games-Disassembly collection.

| | |
|---|---|
| Origin | moved here unchanged from `nesrecomp1`, tag `pre-restructure` (commit `a69a523`): `runtime/include`, `runtime/src`, `tests/nrt_test.cpp` (now `tools/nes1_run.cpp`), `tests/rt_isolation_test.cpp` (now `tools/isolation_test.cpp`). File and symbol names (`nrt_*`) are kept for now so the history stays comparable. |
| Why | decision D8/D9 of nesrecomp1 (`docs/roadmap.md`, `docs/l3a_nes1_emulator.md`): one 6502 emulator for the whole project, nes1; this core replaces nesrecomp1's Python machine. |
| Mappers | 0 (NROM), 1 (MMC1), 2 (UxROM), 3 (CNROM), 4 (MMC3), 5 (MMC5, without work RAM), 7 (AxROM), 91 |
| Verified (in nesrecomp1) | identical to FCEUX on the movie starts of the 26 games of the collection (frame, scanline and instruction level), mapper probe ROMs, nestest |
| Properties | one machine in a caller-owned block, no allocation, files or printing in the core; a hook before every instruction (`nrt_hooks`); state observation without side effects |
| License | MIT, like the rest of nes1 |

Build (Linux, GCC or Clang; MSVC works the same way):

```
cmake -S core -B build/core -DCMAKE_BUILD_TYPE=Release
cmake --build build/core -j
build/core/nes1-run <rom.nes> --dump OUT --frames N [--input FILE] [--digest] ...   # NESDUMP, see doc/state_dump.md
build/core/nes1-isolation-test
```

Modes of `nes1-run` for nesrecomp1 (roadmap L3a), replacing its Python machine; formats and rules in the comments of
`tools/nes1_run.cpp`:

| Mode | Command | Output |
|---|---|---|
| `record` | `nes1-run record <rom> --input FILE --frames N --units FILE --out DIR` | call records (VEC2) of listed routines while a movie plays, and `record.json` |
| `trace` | `nes1-run trace <rom> --input FILE --frames N --out trace.bin` | the whole-program trace (TRC1): hardware accesses, RAM hash at each NMI |
| `call` | `nes1-run call <rom>` | a server replaying single routine calls on the CPU alone (binary protocol on stdin/stdout) |
| nestest | `--init-pc C000 --trace-frames 1` | the CPU against the nestest log, checked by `tool/check_nestest.py` |

They use two additions to the C API: `nrt_call_bus_set` (call mode: the host answers hardware accesses, no dummy accesses) and
`nrt_set_bus_watch` (observes the program's architectural RAM and hardware accesses without changing anything).

The Win32 program in `src/` (the original nes1) keeps its own code for now; it can move onto this core later.
