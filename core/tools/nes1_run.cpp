// nrt_test - headless harness for the runtime core. It takes the command line of nes1's and FCEUX's dump mode
// (`<rom> --dump DIR --frames N --input FILE ...`, see nes1 doc/state_dump.md) and writes the same NESDUMP 3
// files, so tool/compare_dumps.py can compare it with either of them.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <map>
#include <memory>
#include <algorithm>
#include <set>
#include <vector>

#include "common/nesdump.h"
#include "nrt.h"

#ifdef NRT_EMBEDDED_GAME
// Built together with the output of tools/gen_insn.py + gen_registry.py: the games' PRG/CHR images and generated
// code are linked in and found by the identity of the ROM given on the command line.
extern "C" const nrt_game_entry nrt_game_registry[];
extern "C" const unsigned nrt_game_registry_count;
#endif

namespace {

// One ROM read site (an instruction at a physical PRG offset) and what its index registers and effective addresses were.
struct SiteProfile {
    uint8_t op = 0;
    uint64_t count = 0;
    int idx_min = 256, idx_max = -1;              // index register value (X or Y); the pointer's Y for (zp),Y
    int eff_min = 0x10000, eff_max = -1;          // effective CPU address
};

struct Harness {
    std::map<uint32_t, SiteProfile> sites;        // NRT_INDEX_PROFILE: ROM read sites with indexed / indirect addressing
    bool profile_sites = false;
    std::set<uint32_t> interpreted_offsets;   // physical PRG offsets that ran in the interpreter although generated code is attached
    nrt_machine*      machine = nullptr;
    nesdump::Recorder rec;
    mutable std::vector<uint8_t> prg32, chr;   // dump views: CPU $8000-$FFFF and PPU $0000-$1FFF as currently mapped
    std::vector<uint8_t> frame;
    int frame_no = 0;
    bool track_coverage = false;

    void fill(nesdump::State& s) const
    {
        nrt_state st;
        nrt_get_state(machine, &st);
        s.pc = st.pc; s.a = st.a; s.x = st.x; s.y = st.y; s.s = st.s; s.p = st.p;
        s.cycles = st.cycles;
        s.ctrl = st.ctrl; s.mask = st.mask; s.status = st.status; s.oamaddr = st.oamaddr;
        s.v = st.v; s.t = st.t;
        s.fine_x = st.fine_x; s.w = st.w; s.readbuf = st.readbuf;
        s.mirror = st.vertical_mirroring ? 'V' : 'H';
        s.db = st.data_bus; s.ppu_latch = st.ppu_latch;
        memcpy(s.apu, st.apu_regs, sizeof(s.apu));
        memcpy(s.apuz, st.apu_internal, sizeof(s.apuz));
        memcpy(s.io, st.io, sizeof(s.io));
        memcpy(s.irq, st.irq, sizeof(s.irq));
        memcpy(s.ram, nrt_ram(machine), sizeof(s.ram));
        memcpy(s.wram, nrt_wram(machine), sizeof(s.wram));
        memcpy(s.nt, nrt_nametable_ram(machine), sizeof(s.nt));
        nrt_logical_nametables(machine, s.ntv);
        memcpy(s.pal, nrt_palette_ram(machine), sizeof(s.pal));
        memcpy(s.oam, nrt_oam(machine), sizeof(s.oam));
        nrt_get_chr_view(machine, chr.data());
        nrt_get_prg_view(machine, prg32.data());
        s.chr = chr.data();
        s.prg = prg32.data();
        s.fb = frame.data();
    }

    void emit(const char* event, int pc_trigger, int pc_hit, int insn_no)
    {
        nesdump::State s;
        memset(&s, 0, sizeof(s));
        s.event = event;
        s.frame = frame_no;
        s.scanline = nrt_current_scanline(machine);
        s.pc_trigger = pc_trigger;
        s.pc_hit = pc_hit;
        s.insn_no = insn_no;
        fill(s);
        rec.write_event(s);
    }

    // Reads that can reach the ROM through an index or a pointer: ALU group (zp,X) (zp),Y abs,Y abs,X, LDX abs,Y, LDY abs,X.
    void profile(nrt_machine* m, const nrt_state& st)
    {
        const uint8_t op = nrt_cpu_peek(m, st.pc);
        const bool alu = (op & 3) == 1 && (op >> 5) != 4 && op != 0x89;
        const unsigned mode = (op >> 2) & 7;
        int idx = -1, eff = -1;
        const uint8_t* ram = nrt_ram(m);
        const uint8_t lo = nrt_cpu_peek(m, (uint16_t)(st.pc + 1)), hi = nrt_cpu_peek(m, (uint16_t)(st.pc + 2));
        if ((alu && mode == 7) || op == 0xBC) { idx = st.x; eff = (uint16_t)((hi << 8 | lo) + st.x); }
        else if ((alu && mode == 6) || op == 0xBE) { idx = st.y; eff = (uint16_t)((hi << 8 | lo) + st.y); }
        else if (alu && mode == 4) { idx = st.y; eff = (uint16_t)((ram[lo] | (ram[(uint8_t)(lo + 1)] << 8)) + st.y); }
        else if (alu && mode == 0) { idx = st.x; const unsigned z = (uint8_t)(lo + st.x); eff = ram[z] | (ram[(uint8_t)(z + 1)] << 8); }
        else if (op == 0x6C) { eff = hi << 8 | lo; idx = 0; }
        else return;
        if (eff < 0x8000) return;
        SiteProfile& p = sites[nrt_prg_offset(m, st.pc)];
        p.op = op;
        ++p.count;
        if (idx < p.idx_min) p.idx_min = idx;
        if (idx > p.idx_max) p.idx_max = idx;
        if (eff < p.eff_min) p.eff_min = eff;
        if (eff > p.eff_max) p.eff_max = eff;
    }

    static void on_instruction(void* ctx, nrt_machine* m)
    {
        Harness& h = *static_cast<Harness*>(ctx);
        nrt_state st;
        nrt_get_state(m, &st);
        if (h.track_coverage && st.pc >= 0x8000 && !nrt_has_code(m, st.pc)) h.interpreted_offsets.insert(nrt_prg_offset(m, st.pc));
        if (h.profile_sites && st.pc >= 0x8000) h.profile(m, st);
        nesdump::Insn i;
        i.pc = st.pc;  i.op = nrt_cpu_peek(m, st.pc);
        i.a = st.a;  i.x = st.x;  i.y = st.y;  i.s = st.s;  i.p = st.p;
        i.db = st.data_bus;  i.pl = st.ppu_latch;  i.cycles = st.cycles;
        i.frame = h.frame_no;
        i.scanline = nrt_current_scanline(m);
        const int r = h.rec.insn(i);
        if (r & 1) h.emit("pc", i.pc, h.rec.pc_hit(i.pc), 0);
        if (r & 2) h.emit("insn", -1, 0, h.rec.insn_number());
    }

    static void on_scanline_end(void* ctx, nrt_machine*, int sl)
    {
        Harness& h = *static_cast<Harness*>(ctx);
        if (h.rec.want_scanline(h.frame_no, sl)) h.emit("scanline", -1, 0, 0);
    }
};

struct RomInfo {
    std::vector<uint8_t> prg, chr;
    bool vertical = false, battery = false;
    unsigned mapper = 0;
};

bool load_rom(const char* path, RomInfo& rom, std::string& err)
{
    FILE* f = fopen(path, "rb");
    if (!f) { err = std::string("cannot open ") + path; return false; }
    std::vector<uint8_t> data;
    uint8_t buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) != 0) data.insert(data.end(), buf, buf + n);
    fclose(f);
    if (data.size() < 16 || memcmp(data.data(), "NES\x1a", 4) != 0) { err = "not an iNES ROM"; return false; }
    // NES 2.0 only as far as it is the same layout: mapper and size bytes without extension (the MMC5 probes use it to declare no work RAM)
    if ((data[7] & 0x0C) == 0x08 && (data[8] != 0 || data[9] != 0)) { err = "NES 2.0 headers with extended fields are not supported"; return false; }
    if (data[6] & 4) { err = "trainers are not supported"; return false; }
    if (data[6] & 8) { err = "four-screen cartridges are not supported"; return false; }
    rom.mapper = (unsigned)((data[6] >> 4) | (data[7] & 0xF0));
    const size_t prg_size = (size_t)data[4] * 16384, chr_size = (size_t)data[5] * 8192;
    if (data[4] < 1 || data.size() != 16 + prg_size + chr_size) { err = "file size does not match the iNES header"; return false; }
    rom.prg.assign(data.begin() + 16, data.begin() + 16 + (long)prg_size);
    rom.chr.assign(data.begin() + 16 + (long)prg_size, data.end());
    rom.vertical = (data[6] & 1) != 0;
    rom.battery = (data[6] & 2) != 0;
    return true;
}

}  // namespace

int main_dump(int argc, char** argv)
{
    nesdump::Config cfg;
    std::string err;
    if (!cfg.parse(argc, argv, err)) {
        fprintf(stderr, "error: %s\n%s\n", err.c_str(), nesdump::Config::usage());
        return 2;
    }
    if (!cfg.movie_file.empty()) {
        fprintf(stderr, "--movie is only supported by the FCEUX verification runner; use --input\n");
        return 2;
    }
    RomInfo rom;
    if (!load_rom(cfg.rom.c_str(), rom, err)) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return 2;
    }

    Harness h;
    h.chr.assign(0x2000, 0);
    h.prg32.assign(0x8000, 0);
    h.frame.assign(NRT_FRAME_BYTES, 0);

    nrt_cart cart = { rom.prg.data(), (uint32_t)rom.prg.size(), rom.chr.empty() ? nullptr : rom.chr.data(),
                      (uint32_t)rom.chr.size(), rom.vertical ? uint8_t(1) : uint8_t(0), (uint8_t)rom.mapper,
                      rom.battery ? uint8_t(1) : uint8_t(0), nullptr };
#ifdef NRT_EMBEDDED_GAME
    // The ROM named on the command line must be one this executable was generated from; run from the linked image.
    const nrt_game_entry* game = nullptr;
    {
        const uint64_t hash = nrt_rom_hash(&cart);
        for (unsigned i = 0; i < nrt_game_registry_count; ++i)
            if (nrt_game_registry[i].module->rom_hash == hash) game = &nrt_game_registry[i];
        // A split game (nrt_prg_pack) has no ROM image to match; the one linked game stands for the named ROM.
        if (!game && nrt_game_registry_count == 1 && nrt_game_registry[0].cart->pack) game = &nrt_game_registry[0];
    }
    if (!game) {
        fprintf(stderr, "error: %s is not a ROM this executable was generated from\n", cfg.rom.c_str());
        return 2;
    }
    cart = *game->cart;
#endif
    std::vector<uint8_t> storage(nrt_machine_size() + nrt_machine_align());
    void* aligned = storage.data();
    size_t space = storage.size();
    uintptr_t p = ((uintptr_t)aligned + nrt_machine_align() - 1) & ~(uintptr_t)(nrt_machine_align() - 1);
    aligned = (void*)p;
    space -= (size_t)(p - (uintptr_t)storage.data());
    h.machine = nrt_machine_init(aligned, space, &cart, h.frame.data());
    if (!h.machine) { fprintf(stderr, "error: the runtime rejected this cart\n"); return 2; }

    // NRT_PRG_READSET=file: write (merging into an existing file) one byte per PRG byte, 1 where the program read it.
    // NRT_PRG_CHECK=1: fail when the program reads a PRG byte that a split cart does not carry.
    std::vector<uint8_t> prg_flags;
    const char* readset = getenv("NRT_PRG_READSET");
    const bool prg_check = getenv("NRT_PRG_CHECK") != nullptr;
    if (readset || prg_check) {
        prg_flags.resize(cart.prg_size);
        nrt_prg_flags_init(prg_flags.data(), cart.prg_size, cart.pack);
        nrt_prg_track(h.machine, prg_flags.data());
    }

    nrt_ports ports = {};
    ports.port_enabled[0] = cfg.input.ports[0] == 1;
    ports.port_enabled[1] = cfg.input.ports[1] == 1;
    ports.four_score = cfg.input.fourscore;
    ports.famicom_4player = cfg.input.ports[2] == 3;
    nrt_set_ports(h.machine, &ports);
#ifdef NRT_EMBEDDED_GAME
    if (!getenv("NRT_NO_CODE")) {   // NRT_NO_CODE=1: the same executable, interpreter only
        const int rc = nrt_attach_code(h.machine, game->module);
        if (rc) { fprintf(stderr, "error: generated code rejected (%d)\n", rc); return 2; }
        h.track_coverage = true;
    }
#endif
    const char* profile_path = getenv("NRT_INDEX_PROFILE");
    h.profile_sites = profile_path != nullptr;
    nrt_hooks hooks = { &h, Harness::on_instruction, Harness::on_scanline_end };
    nrt_set_hooks(h.machine, &hooks);

    if (!h.rec.open(cfg, "nrt")) return 2;
    {
        nesdump::State s;
        memset(&s, 0, sizeof(s));
        h.fill(s);
        if (!h.rec.write_rom(s)) return 2;
    }
    if (cfg.init_pc >= 0) nrt_debug_set_pc(h.machine, (uint16_t)cfg.init_pc);

    for (int f = 1; f <= cfg.frames; ++f) {
        const uint8_t command = cfg.command_at(f);
        if (command & 2) nrt_power_cycle(h.machine);
        if (command & 1) nrt_soft_reset(h.machine);
        const uint32_t pads = cfg.input_at(f);
        const uint8_t bytes[4] = { (uint8_t)pads, (uint8_t)(pads >> 8), (uint8_t)(pads >> 16), (uint8_t)(pads >> 24) };
        nrt_set_pads(h.machine, bytes);
        h.frame_no = f;
        h.rec.begin_frame(f);
        nrt_run_frame(h.machine);
        if (h.rec.want_frame(f)) h.emit("frame", -1, 0, 0);
        h.rec.end_frame();
    }
    h.rec.close(cfg.frames);
    nrt_exec_stats stats;
    nrt_get_exec_stats(h.machine, &stats);
    {
        const std::string path = cfg.outdir + "/coverage.txt";
        if (FILE* f = fopen(path.c_str(), "w")) {
            fprintf(f, "generated %llu\ninterpreted %llu\n", (unsigned long long)stats.generated, (unsigned long long)stats.interpreted);
            for (uint32_t off : h.interpreted_offsets) fprintf(f, "missed p:%X\n", off);   // physical PRG offsets
            fclose(f);
        }
    }
    if (profile_path) {   // merge into an existing profile: site op count idx_min idx_max eff_min eff_max
        std::map<uint32_t, SiteProfile> all = h.sites;
        if (FILE* f = fopen(profile_path, "r")) {
            unsigned site, op, imin, imax, emin, emax;
            unsigned long long count;
            while (fscanf(f, "%x %x %llu %u %u %x %x", &site, &op, &count, &imin, &imax, &emin, &emax) == 7) {
                SiteProfile& sp = all[site];
                sp.op = (uint8_t)op;
                sp.count += count;
                sp.idx_min = std::min<int>(sp.idx_min, (int)imin);
                sp.idx_max = std::max<int>(sp.idx_max, (int)imax);
                sp.eff_min = std::min<int>(sp.eff_min, (int)emin);
                sp.eff_max = std::max<int>(sp.eff_max, (int)emax);
            }
            fclose(f);
        }
        if (FILE* f = fopen(profile_path, "w")) {
            for (const auto& kv : all)
                fprintf(f, "%X %X %llu %d %d %X %X\n", kv.first, kv.second.op, (unsigned long long)kv.second.count, kv.second.idx_min,
                        kv.second.idx_max, kv.second.eff_min, kv.second.eff_max);
            fclose(f);
        }
    }
    const uint32_t absent = prg_flags.empty() ? 0 : nrt_prg_absent_reads(h.machine);
    if (readset) {
        std::vector<uint8_t> merged(prg_flags.size(), 0);
        if (FILE* f = fopen(readset, "rb")) {
            std::vector<uint8_t> old(merged.size());
            if (fread(old.data(), 1, old.size(), f) == old.size()) merged = old;
            fclose(f);
        }
        for (size_t i = 0; i < merged.size(); ++i) merged[i] |= (prg_flags[i] >> 1) & 1;
        if (FILE* f = fopen(readset, "wb")) { fwrite(merged.data(), 1, merged.size(), f); fclose(f); }
    }
    if (prg_check) {
        const std::string path = cfg.outdir + "/coverage.txt";
        if (FILE* f = fopen(path.c_str(), "a")) { fprintf(f, "absent_prg_reads %u\n", absent); fclose(f); }
        if (absent) fprintf(stderr, "error: %u reads of PRG bytes the split cart does not carry\n", absent);
    }
    printf("nrt dump done: %d frames, output in %s (generated %llu, interpreted %llu instructions)\n", cfg.frames,
           cfg.outdir.c_str(), (unsigned long long)stats.generated, (unsigned long long)stats.interpreted);
    return (prg_check && absent) ? 3 : 0;
}

// ---- call mode ---------------------------------------------------------------------------------------------------
// `nes1-run call <rom>`: a server for nesrecomp1. It replays single routine calls on the CPU alone (nrt_call_bus) and
// talks a small binary protocol on stdin/stdout (little endian). The host sends:
//   'G' u16 nmi_pc, u16 nmi_wait_addr, u16 ret_addr, u32 max_steps, u8 allowed_opcodes[32], u8 code[8192], u8 entries[8192]
//   'U' u16 id, u16 entry, u8 kind (0 call, 1 tail, 2 nmi), u8 body[8192], u8 spins[8192]       (bitmaps of addresses)
//   'C' u16 unit id (0xFFFF: none), u8 regs[4] (A X Y, P with C Z V N), u8 flags (1 = trace), u8 ram[2048]
//   'Q' quit
// During a call the server sends 'R' u16 addr for a hardware read ($2000-$401F) and waits for u8 status (0 ok, 1 stop)
// and u8 value; 'W' u16 addr, u8 value, u32 aux for a hardware write (aux: FNV-1a of the RAM page of a $4014 write);
// 'T' u16 pc, u8 a, x, y, carry, in_nmi before each instruction when tracing. It ends with 'E' u8 status (0 ok,
// 1 stopped), u16 exit_pc, u8 regs[4], u8 ram[2048], u32 n + u16 visited[n], u32 n + u16 first_read[n], u16 n + char[n]
// (why it stopped). The rules are those of nesrecomp1's replay (vectors/fuzz.py): the routine starts with S=$F0 and a
// return address of ret_addr-1 (an NMI frame for kind 2), it ends at ret_addr with S back at $F0, a tail unit ends when
// control reaches another entry at call depth 0, the NMI is entered at an NMI wait loop (a spin of the unit) when
// RAM[nmi_wait_addr] is nonzero (or, with bit 15 of nmi_wait_addr set, when it is 0: games whose NMI sets the variable), and it stops on: an address outside the code, a disallowed opcode, a hardware read
// above $401F, a write above $401F, the host stopping a read, or max_steps.
namespace callmode {

struct Unit { uint16_t entry = 0; uint8_t kind = 0; std::vector<uint8_t> body, spins; };

struct Server {
    nrt_machine*  m = nullptr;
    nrt_cpu_regs* c = nullptr;
    std::vector<uint8_t> code, entries;
    uint8_t  allowed[32] = {0};
    uint16_t nmi_pc = 0, nmi_wait = 0, ret = 0x7FFF;
    uint32_t max_steps = 120000;
    std::map<uint16_t, Unit> units;
    uint8_t  written[0x800], first_seen[0x800];
    std::vector<uint16_t> first_read;
    bool stop = false;
    std::string why;
};

bool get(void* p, size_t n) { return fread(p, 1, n, stdin) == n; }
void put(const void* p, size_t n) { fwrite(p, 1, n, stdout); }
template <class T> void put_v(T v) { put(&v, sizeof(v)); }
bool bit(const std::vector<uint8_t>& b, uint16_t a) { return !b.empty() && ((b[a >> 3] >> (a & 7)) & 1); }

uint8_t io_read(void* ctx, uint16_t addr)
{
    Server& s = *static_cast<Server*>(ctx);
    if (s.stop) return 0;
    if (addr >= 0x4020) { char b[32]; snprintf(b, sizeof(b), "io read %04X", addr); s.stop = true; s.why = b; return 0; }
    put_v<char>('R'); put_v<uint16_t>(addr); fflush(stdout);
    uint8_t reply[2] = {1, 0};
    if (!get(reply, 2) || reply[0]) { s.stop = true; if (s.why.empty()) s.why = "io read beyond recorded events"; return 0; }
    return reply[1];
}

void io_write(void* ctx, uint16_t addr, uint8_t v)
{
    Server& s = *static_cast<Server*>(ctx);
    if (s.stop) return;
    if (addr >= 0x4020) { char b[32]; snprintf(b, sizeof(b), "io write %04X", addr); s.stop = true; s.why = b; return; }
    const uint16_t canon = (addr >= 0x2000 && addr < 0x4000) ? (uint16_t)(0x2000 | (addr & 7)) : addr;
    uint32_t aux = 0;
    if (canon == 0x4014) {
        aux = 0x811C9DC5u;
        const uint8_t* page = s.c->ram_ptr + ((v & 7) << 8);
        for (int i = 0; i < 256; ++i) aux = (aux ^ page[i]) * 0x01000193u;
    }
    put_v<char>('W'); put_v<uint16_t>(addr); put_v<uint8_t>(v); put_v<uint32_t>(aux);
}

void ram_read(void* ctx, uint16_t a)
{
    Server& s = *static_cast<Server*>(ctx);
    if ((a < 0x100 || a >= 0x200) && !s.written[a] && !s.first_seen[a]) { s.first_seen[a] = 1; s.first_read.push_back(a); }
}

void ram_write(void* ctx, uint16_t a) { static_cast<Server*>(ctx)->written[a] = 1; }

void push(Server& s, uint8_t v)
{
    s.c->ram_ptr[0x100 + s.c->rsp] = v;
    s.written[0x100 + s.c->rsp] = 1;
    s.c->rsp = (uint8_t)(s.c->rsp - 1);
}

void run_call(Server& s, const Unit* u, const uint8_t regs[4], bool trace, const uint8_t ram[2048])
{
    nrt_cpu_regs* c = s.c;
    memcpy(c->ram_ptr, ram, 0x800);
    memset(s.written, 0, sizeof(s.written));
    memset(s.first_seen, 0, sizeof(s.first_seen));
    s.first_read.clear();
    s.stop = false;
    s.why.clear();
    c->ra = regs[0]; c->rx = regs[1]; c->ry = regs[2];
    c->rp = (uint8_t)(0x20 | (regs[3] & 0xC3));     // C Z V N as given; I and D clear (as the Python CPU starts)
    c->jammed = 0; c->nmi_state = 0;
    c->rsp = 0xF0;
    const uint8_t kind = u ? u->kind : 0;
    if (kind == 2) { push(s, (uint8_t)(s.ret >> 8)); push(s, (uint8_t)s.ret); push(s, (uint8_t)((c->rp | 0x20) & 0xEF)); }
    else { const uint16_t ra = (uint16_t)(s.ret - 1); push(s, (uint8_t)(ra >> 8)); push(s, (uint8_t)ra); }
    const uint8_t end_sp = 0xF0;
    c->rpc = u ? u->entry : 0;
    std::set<uint16_t> visited;
    bool in_nmi = false;
    int depth = 0;
    uint16_t exit_pc = 0;
    uint32_t n = 0;
    for (; n < s.max_steps; ++n) {
        uint16_t pc = c->rpc;
        if (pc == s.ret && c->rsp == end_sp) break;
        if (u && !in_nmi) {
            if (kind == 1 && depth == 0 && bit(s.entries, pc) && !bit(u->body, pc)) { exit_pc = pc; break; }
            if (bit(u->spins, pc) && ((c->ram_ptr[s.nmi_wait & 0x7FF] != 0) != ((s.nmi_wait & 0x8000) != 0))) {
                push(s, (uint8_t)(pc >> 8)); push(s, (uint8_t)pc); push(s, (uint8_t)((c->rp | 0x20) & 0xEF));
                c->rp |= 0x04;
                c->rpc = pc = s.nmi_pc;
                in_nmi = true;
            }
        }
        if (u && !bit(s.code, pc) && pc != s.ret) { s.stop = true; s.why = "control left the code"; break; }
        if (!in_nmi) visited.insert(pc);
        if (trace) {
            put_v<char>('T'); put_v<uint16_t>(pc); put_v<uint8_t>(c->ra); put_v<uint8_t>(c->rx); put_v<uint8_t>(c->ry);
            put_v<uint8_t>((uint8_t)(c->rp & 1)); put_v<uint8_t>(in_nmi ? 1 : 0);
        }
        const uint8_t op = nrt_x_peek(c, pc);
        if (!((s.allowed[op >> 3] >> (op & 7)) & 1)) {
            char b[48]; snprintf(b, sizeof(b), "unsupported opcode %02X at %04X", op, pc); s.stop = true; s.why = b; break;
        }
        if (!nrt_cpu_step(s.m)) { s.stop = true; s.why = "undefined opcode"; break; }
        if (s.stop) break;
        if (op == 0x40 && in_nmi) in_nmi = false;                 // RTI
        else if (!in_nmi && op == 0x20) ++depth;                   // JSR
        else if (!in_nmi && op == 0x60) --depth;                   // RTS
    }
    if (n >= s.max_steps && !s.stop) { s.stop = true; s.why = "timeout"; }
    put_v<char>('E'); put_v<uint8_t>(s.stop ? 1 : 0); put_v<uint16_t>(exit_pc);
    const uint8_t out[4] = { c->ra, c->rx, c->ry, (uint8_t)(c->rp & 0xC3) };
    put(out, 4);
    put(c->ram_ptr, 0x800);
    put_v<uint32_t>((uint32_t)visited.size());
    for (uint16_t a : visited) put_v<uint16_t>(a);
    put_v<uint32_t>((uint32_t)s.first_read.size());
    for (uint16_t a : s.first_read) put_v<uint16_t>(a);
    put_v<uint16_t>((uint16_t)s.why.size());
    put(s.why.data(), s.why.size());
    fflush(stdout);
}

int serve(nrt_machine* m)
{
    Server s;
    s.m = m;
    s.c = nrt_cpu(m);
    nrt_call_bus bus = { &s, io_read, io_write, ram_read, ram_write };
    nrt_call_bus_set(m, &bus);
    for (;;) {
        char cmd;
        if (!get(&cmd, 1) || cmd == 'Q') return 0;
        if (cmd == 'G') {
            uint8_t h[10];
            if (!get(h, 10)) return 2;
            s.nmi_pc = (uint16_t)(h[0] | h[1] << 8); s.nmi_wait = (uint16_t)(h[2] | h[3] << 8);
            s.ret = (uint16_t)(h[4] | h[5] << 8); s.max_steps = (uint32_t)(h[6] | h[7] << 8 | h[8] << 16 | (uint32_t)h[9] << 24);
            s.code.assign(8192, 0); s.entries.assign(8192, 0);
            if (!get(s.allowed, 32) || !get(s.code.data(), 8192) || !get(s.entries.data(), 8192)) return 2;
        } else if (cmd == 'U') {
            uint8_t h[5];
            if (!get(h, 5)) return 2;
            Unit u;
            u.entry = (uint16_t)(h[2] | h[3] << 8); u.kind = h[4];
            u.body.assign(8192, 0); u.spins.assign(8192, 0);
            if (!get(u.body.data(), 8192) || !get(u.spins.data(), 8192)) return 2;
            s.units[(uint16_t)(h[0] | h[1] << 8)] = u;
        } else if (cmd == 'C') {
            uint8_t h[7];
            std::vector<uint8_t> ram(0x800);
            if (!get(h, 7) || !get(ram.data(), 0x800)) return 2;
            const uint16_t id = (uint16_t)(h[0] | h[1] << 8);
            auto it = s.units.find(id);
            if (id != 0xFFFF && it == s.units.end()) { fprintf(stderr, "call mode: unknown unit %u\n", id); return 2; }
            run_call(s, id == 0xFFFF ? nullptr : &it->second, h + 2, (h[6] & 1) != 0, ram.data());
        } else {
            fprintf(stderr, "call mode: unknown command %d\n", cmd);
            return 2;
        }
    }
}

int main_call(int argc, char** argv)
{
    if (argc < 3) { fprintf(stderr, "usage: nes1-run call <rom.nes>   (binary protocol on stdin/stdout, see nes1_run.cpp)\n"); return 2; }
    RomInfo rom;
    std::string err;
    if (!load_rom(argv[2], rom, err)) { fprintf(stderr, "error: %s\n", err.c_str()); return 2; }
    std::vector<uint8_t> frame(NRT_FRAME_BYTES, 0);
    nrt_cart cart = { rom.prg.data(), (uint32_t)rom.prg.size(), rom.chr.empty() ? nullptr : rom.chr.data(),
                      (uint32_t)rom.chr.size(), rom.vertical ? uint8_t(1) : uint8_t(0), (uint8_t)rom.mapper,
                      rom.battery ? uint8_t(1) : uint8_t(0), nullptr };
    std::vector<uint8_t> storage(nrt_machine_size() + nrt_machine_align());
    uintptr_t p = ((uintptr_t)storage.data() + nrt_machine_align() - 1) & ~(uintptr_t)(nrt_machine_align() - 1);
    nrt_machine* m = nrt_machine_init((void*)p, storage.size() - (size_t)(p - (uintptr_t)storage.data()), &cart, frame.data());
    if (!m) { fprintf(stderr, "error: unsupported cart\n"); return 2; }
    return serve(m);
}

}  // namespace callmode

// ---- record mode -------------------------------------------------------------------------------------------------
// `nes1-run record <rom> --input FILE --frames N --units FILE --out DIR`: plays a movie in the full machine and records
// real calls of nesrecomp1's units (the routines it lifts), as nesrecomp1's vectors/record.py did on its Python model.
// For every call (entered by JSR or JMP, or a tail unit reached) it keeps the RAM and registers at entry and exit, the
// registers and scratch bytes read before written inside (inputs), the order and values of its hardware accesses, and,
// for a while after it ended, which registers and scratch bytes the caller read before writing (outputs). Calls hit by an
// NMI anywhere but in an NMI wait loop of their own code are dropped. Per routine it keeps the calls of distinct paths
// (sets of instructions visited) and writes them as VEC2 records to DIR/vectors.bin, plus DIR/record.json (per routine
// counts, liveness masks and covered addresses; nesrecomp1 turns it into vectors.json).
// The units file is written by nesrecomp1 (text, whitespace separated, numbers in hex unless noted):
//   REC1 max_events <dec> allow_nmi <0|1> scratch_top <dec> nmi_entry <a> eff <256 x (use def)> entries <n> <a...>
//   tails <n> <a...> spins <n> <a...> units <n> then per unit: <fid dec> <entry> <n> <body address...>
// use/def are bitmasks of A X Y C Z N V (bits 0-6) that the opcode reads / writes.
namespace recmode {

constexpr int NREG = 7;
constexpr int POST_WINDOW = 3000;     // instructions watched after a call ended to see what the caller reads
constexpr int MAX_PER_FUNC = 60;
constexpr uint8_t OP_JSR = 0x20, OP_RTS = 0x60, OP_RTI = 0x40, OP_JMP = 0x4C, OP_JMPI = 0x6C;

struct Event { uint8_t kind, value; uint16_t addr; uint32_t aux; };

struct Call {
    int fid = 0;
    uint8_t kind = 0;                 // 0 call (ends with RTS), 1 tail (ends by reaching another entry), 2 nmi (RTI)
    uint8_t entry_ram[0x800], exit_ram[0x800];
    uint8_t entry_regs[4], exit_regs[4];   // A X Y P(C Z V N)
    uint16_t ret = 0, exit_pc = 0;
    uint8_t sp_after = 0;
    const std::vector<uint8_t>* body = nullptr;
    int depth = 0, in_nmi = 0;
    bool polluted = false, overflow = false;
    size_t io0 = 0;
    std::set<uint16_t> visited;
    uint32_t written = 0, scratch_in = 0, scratch_live = 0, scratch_seen = 0;
    uint8_t use_first = 0, def_seen = 0, post_use = 0, post_def = 0;
    int post_left = POST_WINDOW;
    std::vector<Event> io;
};

struct Group { uint64_t n = 0; std::vector<std::unique_ptr<Call>> first; };

struct UnitStats {
    uint64_t n = 0, total = 0, io_calls = 0;
    uint32_t scratch = 0, scratch_in = 0;
    uint8_t in_mask = 0, out_mask = 0;
    std::map<std::vector<uint16_t>, size_t> sig_index;   // path signature (visited set) -> index in groups
    std::vector<Group> groups;                           // in order of first appearance
};

struct Recorder {
    nrt_machine* m = nullptr;
    nrt_cpu_regs* c = nullptr;
    // settings from the units file
    uint32_t max_events = 16384;
    bool allow_nmi = false;
    int scratch_top = 0x16;
    uint16_t nmi_entry = 0;
    uint8_t use[256] = {0}, def[256] = {0};
    std::vector<uint8_t> entries, tails, spins;          // address bitmaps
    std::map<uint16_t, int> fids;                        // entry -> unit id
    std::map<int, std::vector<uint8_t>> bodies;          // unit id -> address bitmap
    std::map<int, uint16_t> unit_addr;
    // state
    std::vector<std::unique_ptr<Call>> active, post;
    std::vector<UnitStats> stats;
    std::vector<Event> io_log;
    int in_nmi = 0;
    bool have_prev = false, have_last = false;
    uint8_t prev_op = 0;
    uint32_t prev_nmi = 0;
    uint64_t dropped_nmi = 0;            // calls an NMI interrupted outside a wait loop
    uint64_t abandoned = 0;              // calls whose frame was unwound without their own return

    static bool bit(const std::vector<uint8_t>& b, uint16_t a) { return (b[a >> 3] >> (a & 7)) & 1; }
    static void set_bit(std::vector<uint8_t>& b, uint16_t a) { b[a >> 3] |= (uint8_t)(1 << (a & 7)); }

    void regs(uint8_t out[4]) const { out[0] = c->ra; out[1] = c->rx; out[2] = c->ry; out[3] = (uint8_t)(c->rp & 0xC3); }

    void end_call(std::unique_ptr<Call> call)
    {
        stats[call->fid].total++;
        memcpy(call->exit_ram, c->ram_ptr, 0x800);
        regs(call->exit_regs);
        if (!call->overflow) call->io.assign(io_log.begin() + (long)call->io0, io_log.end());
        if (!call->polluted) post.push_back(std::move(call));
        else ++dropped_nmi;
    }

    void finish(std::unique_ptr<Call> call)
    {
        if (call->overflow || call->io.size() > max_events) return;
        UnitStats& st = stats[call->fid];
        st.n++;
        if (!call->io.empty()) st.io_calls++;
        st.scratch_in |= call->scratch_in;
        st.in_mask |= call->use_first;
        st.out_mask |= (uint8_t)(call->post_use & call->def_seen);
        st.scratch |= call->scratch_live & call->written;
        std::vector<uint16_t> sig(call->visited.begin(), call->visited.end());
        auto it = st.sig_index.find(sig);
        if (it == st.sig_index.end()) {
            it = st.sig_index.emplace(std::move(sig), st.groups.size()).first;
            st.groups.emplace_back();
        }
        Group& g = st.groups[it->second];
        g.n++;
        if (g.first.size() < 3) g.first.push_back(std::move(call));
    }

    // bus watch: hardware accesses into the log, scratch RAM accesses into the liveness of the calls
    static void on_io(void* ctx, uint8_t kind, uint16_t addr, uint8_t value, uint32_t aux)
    {
        static_cast<Recorder*>(ctx)->io_log.push_back(Event{kind, value, addr, aux});
    }

    static void on_ram(void* ctx, uint8_t kind, uint16_t addr)
    {
        Recorder& r = *static_cast<Recorder*>(ctx);
        if (addr >= r.scratch_top) return;
        const uint32_t b = 1u << addr;
        for (auto& cl : r.active) {
            if (cl->in_nmi != r.in_nmi) continue;
            if (kind) cl->written |= b;
            else if (!(cl->written & b)) cl->scratch_in |= b;
        }
        for (auto& cl : r.post) {
            if (cl->in_nmi != r.in_nmi || (cl->scratch_seen & b)) continue;
            cl->scratch_seen |= b;
            if (!kind) cl->scratch_live |= b;
        }
    }

    // after an instruction (and the NMI entry that may follow it)
    void after(uint8_t op)
    {
        const uint32_t nmis = nrt_nmi_count(m);
        uint16_t nmi_from = 0;
        if (nmis != prev_nmi) {
            in_nmi += (int)(nmis - prev_nmi);
            const uint8_t sp = c->rsp;
            nmi_from = (uint16_t)(c->ram_ptr[0x100 + (uint8_t)(sp + 2)] | c->ram_ptr[0x100 + (uint8_t)(sp + 3)] << 8);
        }
        if (op == OP_RTI && in_nmi) --in_nmi;
        if (op == OP_JSR || op == OP_RTS)
            for (auto& cl : active)
                if (cl->in_nmi == in_nmi) cl->depth += op == OP_JSR ? 1 : -1;
        if ((op == OP_RTS || op == OP_RTI) && !active.empty()) {
            for (size_t i = 0; i < active.size();) {
                Call& cl = *active[i];
                if (((op == OP_RTS && cl.kind == 0) || (op == OP_RTI && cl.kind == 2)) && c->rsp == cl.sp_after
                        && (op == OP_RTI || c->rpc == cl.ret)) {
                    std::unique_ptr<Call> done = std::move(active[i]);
                    active.erase(active.begin() + (long)i);
                    end_call(std::move(done));
                } else if (cl.kind != 1 && cl.in_nmi == in_nmi && (int8_t)(uint8_t)(c->rsp - cl.sp_after) >= 0) {
                    // the stack is unwound to or past this call's frame without its own return (a routine that pops
                    // its return address and jumps on, e.g. a dispatcher reading a pointer table placed after the JSR):
                    // the call never returns as a call, so it is counted but not recorded
                    stats[cl.fid].total++;
                    ++abandoned;
                    active.erase(active.begin() + (long)i);
                } else ++i;
            }
        }
        if (nmis != prev_nmi)
            for (auto& cl : active)
                if (!(bit(spins, nmi_from) && bit(*cl->body, nmi_from))) cl->polluted = true;
        for (size_t i = 0; i < post.size();) {
            Call& cl = *post[i];
            if (cl.post_left <= 0 || in_nmi < cl.in_nmi
                    || (cl.post_def == (1 << NREG) - 1 && cl.scratch_seen == (uint32_t)((1ull << scratch_top) - 1))) {
                std::unique_ptr<Call> done = std::move(post[i]);
                post.erase(post.begin() + (long)i);
                finish(std::move(done));
            } else ++i;
        }
        if (io_log.size() > 100000) {   // drop what no call still needs; a call past max_events is dropped anyway
            size_t keep = io_log.size();
            for (auto& cl : active) {
                if (cl->overflow) continue;
                if (io_log.size() - cl->io0 > max_events) cl->overflow = true;
                else keep = std::min(keep, cl->io0);
            }
            io_log.erase(io_log.begin(), io_log.begin() + (long)keep);
            for (auto& cl : active) cl->io0 = cl->overflow ? 0 : cl->io0 - keep;
        }
        prev_op = op;
        have_last = true;
    }

    // before an instruction
    void before(uint16_t pc, uint8_t op)
    {
        for (size_t i = 0; i < active.size();) {   // a tail unit ends when control reaches an entry outside its code
            Call& cl = *active[i];
            if (cl.kind == 1 && cl.depth == 0 && cl.in_nmi == in_nmi && bit(entries, pc) && !bit(*cl.body, pc)) {
                std::unique_ptr<Call> done = std::move(active[i]);
                active.erase(active.begin() + (long)i);
                done->exit_pc = pc;
                end_call(std::move(done));
            } else ++i;
        }
        std::unique_ptr<Call> entering;
        auto f = fids.find(pc);
        if (f != fids.end() && (allow_nmi || !in_nmi)) {
            const bool is_tail = bit(tails, pc);
            if (!have_last || is_tail || prev_op == OP_JSR || prev_op == OP_JMP || prev_op == OP_JMPI) {
                const uint8_t sp = c->rsp;
                entering.reset(new Call);
                Call& e = *entering;
                e.fid = f->second;
                e.kind = pc == nmi_entry ? 2 : is_tail ? 1 : 0;
                e.ret = (uint16_t)((c->ram_ptr[0x100 + (uint8_t)(sp + 1)] | c->ram_ptr[0x100 + (uint8_t)(sp + 2)] << 8) + 1);
                e.sp_after = (uint8_t)(sp + (e.kind == 2 ? 3 : 2));
                e.body = &bodies[e.fid];
                e.in_nmi = in_nmi;
                e.io0 = io_log.size();
                memcpy(e.entry_ram, c->ram_ptr, 0x800);
                regs(e.entry_regs);
            }
        }
        const uint8_t u = use[op], d = def[op];
        for (auto& cl : active) {
            if (cl->in_nmi != in_nmi) continue;
            cl->visited.insert(pc);
            cl->use_first |= (uint8_t)(u & ~cl->def_seen);
            cl->def_seen |= d;
        }
        for (auto& cl : post) {
            if (cl->in_nmi != in_nmi) continue;
            cl->post_use |= (uint8_t)(u & ~cl->post_def);
            cl->post_def |= d;
            cl->post_left--;
        }
        if (entering) {
            entering->visited.insert(pc);
            entering->use_first |= (uint8_t)(u & ~entering->def_seen);
            entering->def_seen |= d;
            active.push_back(std::move(entering));
        }
        prev_nmi = nrt_nmi_count(m);
    }

    // a power cycle or reset from the movie: calls in progress are abandoned, the program starts afresh
    void restart()
    {
        if (have_prev) after(prev_op);
        for (auto& cl : active) stats[cl->fid].total++;
        active.clear();
        while (!post.empty()) { std::unique_ptr<Call> cl = std::move(post.front()); post.erase(post.begin()); finish(std::move(cl)); }
        io_log.clear();
        in_nmi = 0;
        have_prev = have_last = false;
    }

    static void on_instruction(void* ctx, nrt_machine* m)
    {
        Recorder& r = *static_cast<Recorder*>(ctx);
        if (r.have_prev) r.after(r.prev_op);
        const uint16_t pc = r.c->rpc;
        const uint8_t op = nrt_cpu_peek(m, pc);
        r.before(pc, op);
        r.prev_op = op;
        r.have_prev = true;
    }

    bool load_units(const char* path, std::string& err)
    {
        FILE* f = fopen(path, "r");
        if (!f) { err = std::string("cannot open ") + path; return false; }
        char tok[64];
        auto word = [&](const char* want) { return fscanf(f, "%63s", tok) == 1 && strcmp(tok, want) == 0; };
        auto dec = [&](unsigned& v) { return fscanf(f, "%u", &v) == 1; };
        auto hex = [&](unsigned& v) { return fscanf(f, "%x", &v) == 1; };
        auto list = [&](const char* name, std::vector<uint8_t>& bm) {
            unsigned n = 0, a = 0;
            if (!word(name) || !dec(n)) return false;
            bm.assign(8192, 0);
            for (unsigned i = 0; i < n; ++i) { if (!hex(a)) return false; set_bit(bm, (uint16_t)a); }
            return true;
        };
        unsigned v = 0, w = 0, n = 0;
        bool ok = word("REC1") && word("max_events") && dec(max_events) && word("allow_nmi") && dec(v);
        allow_nmi = v != 0;
        ok = ok && word("scratch_top") && dec(v) && v <= 32;
        scratch_top = (int)v;
        ok = ok && word("nmi_entry") && hex(v);
        nmi_entry = (uint16_t)v;
        ok = ok && word("eff");
        for (int i = 0; ok && i < 256; ++i) { ok = hex(v) && hex(w); use[i] = (uint8_t)v; def[i] = (uint8_t)w; }
        ok = ok && list("entries", entries) && list("tails", tails) && list("spins", spins) && word("units") && dec(n);
        for (unsigned i = 0; ok && i < n; ++i) {
            unsigned fid = 0, entry = 0, nb = 0, a = 0;
            ok = dec(fid) && hex(entry) && dec(nb);
            std::vector<uint8_t>& b = bodies[(int)fid];
            b.assign(8192, 0);
            for (unsigned j = 0; ok && j < nb; ++j) { ok = hex(a); set_bit(b, (uint16_t)a); }
            fids[(uint16_t)entry] = (int)fid;   // as a dict: a later unit at the same address wins
            unit_addr[(int)fid] = (uint16_t)entry;
            if (fid >= stats.size()) stats.resize(fid + 1);
        }
        fclose(f);
        if (!ok) err = std::string("malformed units file ") + path;
        return ok;
    }

    // the selection of vectors/record.py: per path signature the first call (rarest paths first), then the 2nd and 3rd
    // calls of the paths in order of first appearance, at most MAX_PER_FUNC
    bool write(const std::string& dir, int frames)
    {
        std::vector<std::pair<int, const Call*>> records;
        FILE* js = fopen((dir + "/record.json").c_str(), "w");
        if (!js) return false;
        fprintf(js, "{\"frames\": %d, \"units\": [", frames);
        for (size_t fid = 0; fid < stats.size(); ++fid) {
            const UnitStats& st = stats[fid];
            std::vector<size_t> order(st.groups.size());
            for (size_t i = 0; i < order.size(); ++i) order[i] = i;
            std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return st.groups[a].n < st.groups[b].n; });
            std::vector<const Call*> chosen, extra;
            std::set<uint16_t> covered;
            for (size_t i : order) {
                chosen.push_back(st.groups[i].first[0].get());
                covered.insert(st.groups[i].first[0]->visited.begin(), st.groups[i].first[0]->visited.end());
            }
            for (const Group& g : st.groups)
                for (size_t k = 1; k < g.first.size(); ++k) extra.push_back(g.first[k].get());
            for (size_t k = 0; k < extra.size() && chosen.size() < (size_t)MAX_PER_FUNC; ++k) chosen.push_back(extra[k]);
            if (chosen.size() > (size_t)MAX_PER_FUNC) chosen.resize(MAX_PER_FUNC);
            for (const Call* cl : chosen) records.emplace_back((int)fid, cl);
            fprintf(js, "%s\n {\"id\": %zu, \"observed_calls\": %llu, \"total_calls\": %llu, \"distinct_paths\": %zu, "
                        "\"vectors\": %zu, \"calls_with_io\": %llu, \"in_mask\": %u, \"out_mask\": %u, \"scratch_in\": %u, "
                        "\"scratch_out\": %u, \"covered\": [", fid ? "," : "", fid, (unsigned long long)st.n,
                    (unsigned long long)st.total, st.groups.size(), chosen.size(), (unsigned long long)st.io_calls,
                    st.in_mask, st.out_mask, st.scratch_in, st.scratch);
            bool first = true;
            for (uint16_t a : covered) { fprintf(js, "%s%u", first ? "" : ",", a); first = false; }
            fprintf(js, "]}");
        }
        fprintf(js, "\n]}\n");
        fclose(js);
        FILE* f = fopen((dir + "/vectors.bin").c_str(), "wb");
        if (!f) return false;
        auto u8 = [&](uint8_t v) { fputc(v, f); };
        auto u16 = [&](uint16_t v) { u8((uint8_t)v); u8((uint8_t)(v >> 8)); };
        auto u32 = [&](uint32_t v) { u16((uint16_t)v); u16((uint16_t)(v >> 16)); };
        fwrite("VEC2", 1, 4, f);
        u32((uint32_t)records.size());
        for (const auto& rc : records) {
            const Call& cl = *rc.second;
            u8((uint8_t)rc.first); u8(cl.use_first); u8((uint8_t)(cl.post_use & cl.def_seen)); u8(0);
            u32(cl.scratch_live & cl.written);
            fwrite(cl.entry_regs, 1, 4, f); fwrite(cl.exit_regs, 1, 4, f);
            fwrite(cl.entry_ram, 1, 0x800, f); fwrite(cl.exit_ram, 1, 0x800, f);
            u32(cl.exit_pc); u32((uint32_t)cl.io.size());
            for (const Event& e : cl.io) { u8(e.kind); u8(e.value); u16(e.addr); u32(e.aux); }
        }
        fclose(f);
        printf("record: %zu vectors -> %s/vectors.bin (%u NMIs; %llu calls dropped: interrupted by an NMI)\n", records.size(),
               dir.c_str(), nrt_nmi_count(m), (unsigned long long)dropped_nmi);
        if (abandoned)
            printf("record: %llu calls not recorded: their stack frame was unwound without their own return\n",
                   (unsigned long long)abandoned);
        return true;
    }
};

int main_record(int argc, char** argv)
{
    const char* usage = "usage: nes1-run record <rom.nes> --input FILE --frames N --units FILE --out DIR\n";
    if (argc < 3) { fputs(usage, stderr); return 2; }
    std::string input, units, out;
    int frames = 0;
    for (int i = 3; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "--input")) input = argv[i + 1];
        else if (!strcmp(argv[i], "--units")) units = argv[i + 1];
        else if (!strcmp(argv[i], "--out")) out = argv[i + 1];
        else if (!strcmp(argv[i], "--frames")) frames = atoi(argv[i + 1]);
        else { fprintf(stderr, "unknown option %s\n%s", argv[i], usage); return 2; }
    }
    if (input.empty() || units.empty() || out.empty() || frames < 1) { fputs(usage, stderr); return 2; }
    RomInfo rom;
    std::string err;
    if (!load_rom(argv[2], rom, err)) { fprintf(stderr, "error: %s\n", err.c_str()); return 2; }
    nesdump::InputFile in;
    if (!in.load(input, err)) { fprintf(stderr, "error: %s\n", err.c_str()); return 2; }
    Recorder r;
    if (!r.load_units(units.c_str(), err)) { fprintf(stderr, "error: %s\n", err.c_str()); return 2; }
    std::vector<uint8_t> frame(NRT_FRAME_BYTES, 0);
    nrt_cart cart = { rom.prg.data(), (uint32_t)rom.prg.size(), rom.chr.empty() ? nullptr : rom.chr.data(),
                      (uint32_t)rom.chr.size(), rom.vertical ? uint8_t(1) : uint8_t(0), (uint8_t)rom.mapper,
                      rom.battery ? uint8_t(1) : uint8_t(0), nullptr };
    std::vector<uint8_t> storage(nrt_machine_size() + nrt_machine_align());
    uintptr_t p = ((uintptr_t)storage.data() + nrt_machine_align() - 1) & ~(uintptr_t)(nrt_machine_align() - 1);
    nrt_machine* m = nrt_machine_init((void*)p, storage.size() - (size_t)(p - (uintptr_t)storage.data()), &cart, frame.data());
    if (!m) { fprintf(stderr, "error: unsupported cart\n"); return 2; }
    nrt_ports ports = {};
    ports.port_enabled[0] = in.ports[0] == 1;
    ports.port_enabled[1] = in.ports[1] == 1;
    ports.four_score = in.fourscore;
    ports.famicom_4player = in.ports[2] == 3;
    nrt_set_ports(m, &ports);
    r.m = m;
    r.c = nrt_cpu(m);
    nrt_bus_watch watch = { &r, Recorder::on_io, Recorder::on_ram };
    nrt_set_bus_watch(m, &watch);
    nrt_hooks hooks = { &r, Recorder::on_instruction, nullptr };
    nrt_set_hooks(m, &hooks);
    for (int f = 1; f <= frames; ++f) {
        const nesdump::InputFrame fr = in.at(f);
        if (fr.commands & 3) r.restart();
        if (fr.commands & 2) nrt_power_cycle(m);
        if (fr.commands & 1) nrt_soft_reset(m);
        const uint8_t bytes[4] = { (uint8_t)fr.pads, (uint8_t)(fr.pads >> 8), (uint8_t)(fr.pads >> 16), (uint8_t)(fr.pads >> 24) };
        nrt_set_pads(m, bytes);
        nrt_run_frame(m);
        if (f % 10000 == 0) { printf("record: frame %d\n", f); fflush(stdout); }
    }
    if (r.have_prev) r.after(r.prev_op);
    while (!r.post.empty()) { std::unique_ptr<Call> cl = std::move(r.post.front()); r.post.erase(r.post.begin()); r.finish(std::move(cl)); }
    return r.write(out, frames) ? 0 : 1;
}

}  // namespace recmode

// ---- trace mode --------------------------------------------------------------------------------------------------
// `nes1-run trace <rom> --input FILE --frames N --out trace.bin [--scratch-top N] [--nmi-frames FILE] [--timed FILE]`: the whole-program trace nesrecomp1
// replays its lifted program against (harness/trace_test.c): every hardware access of the program in order, plus a marker
// at each NMI with a hash of RAM. Format: "TRC1", u32 event count, then 8-byte events: u8 kind (0 read, 1 write, 2 NMI),
// u8 value, u16 address ($2000-$2007 canonical), u32 aux (FNV-1a of the page of an OAM DMA, or for an NMI the FNV-1a of
// RAM $0000-$07FF without the stack page and the scratch bytes below --scratch-top, default $16).
namespace tracemode {

struct Tracer {
    FILE* f = nullptr;
    FILE* timed = nullptr;     // --timed FILE: one text line per event with the CPU cycle and the frame (diagnostics)
    FILE* nmi_frames = nullptr; // --nmi-frames FILE: the frame number of every NMI, one per line
    int frame_no = 0;
    nrt_machine* m = nullptr;
    uint32_t total = 0, last_nmi = 0;
    unsigned scratch_top = 0x16;
    std::vector<uint8_t> buf;

    void event(uint8_t kind, uint8_t value, uint16_t addr, uint32_t aux)
    {
        const uint8_t e[8] = { kind, value, (uint8_t)addr, (uint8_t)(addr >> 8), (uint8_t)aux, (uint8_t)(aux >> 8),
                               (uint8_t)(aux >> 16), (uint8_t)(aux >> 24) };
        buf.insert(buf.end(), e, e + 8);
        ++total;
        if (buf.size() >= (1u << 20)) flush();
    }
    void flush() { fwrite(buf.data(), 1, buf.size(), f); buf.clear(); }

    static void on_io(void* ctx, uint8_t kind, uint16_t addr, uint8_t value, uint32_t aux)
    {
        Tracer& t = *static_cast<Tracer*>(ctx);
        t.event(kind, value, addr, aux);
        if (t.timed) {
            nrt_state st;
            nrt_get_state(t.m, &st);
            fprintf(t.timed, "%c %04X %02X %llu %d %d\n", kind ? 'w' : 'r', addr, value, (unsigned long long)st.cycles, t.frame_no,
                    nrt_current_scanline(t.m));
        }
    }
    static void on_ram(void*, uint8_t, uint16_t) {}
    static void on_instruction(void* ctx, nrt_machine* m)
    {
        Tracer& t = *static_cast<Tracer*>(ctx);
        const uint32_t n = nrt_nmi_count(m);
        if (n == t.last_nmi) return;
        t.last_nmi = n;   // an NMI was just taken: no access happened since the instruction it followed
        const uint8_t* ram = nrt_ram(m);
        uint32_t h = 0x811C9DC5u;
        for (unsigned a = t.scratch_top; a < 0x800; ++a)
            if (a < 0x100 || a >= 0x200) h = (h ^ ram[a]) * 0x01000193u;
        t.event(2, 0, 0, h);
        if (t.timed) fprintf(t.timed, "N 0000 00 0 %d -1\n", t.frame_no);
        if (t.nmi_frames) fprintf(t.nmi_frames, "%d\n", t.frame_no);
    }
};

int main_trace(int argc, char** argv)
{
    const char* usage = "usage: nes1-run trace <rom.nes> --input FILE --frames N --out trace.bin [--scratch-top N]\n";
    if (argc < 3) { fputs(usage, stderr); return 2; }
    std::string input, out;
    int frames = 0;
    Tracer t;
    for (int i = 3; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "--input")) input = argv[i + 1];
        else if (!strcmp(argv[i], "--out")) out = argv[i + 1];
        else if (!strcmp(argv[i], "--frames")) frames = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "--scratch-top")) t.scratch_top = (unsigned)strtoul(argv[i + 1], nullptr, 0);
        else if (!strcmp(argv[i], "--nmi-frames")) { t.nmi_frames = fopen(argv[i + 1], "w"); if (!t.nmi_frames) { fprintf(stderr, "cannot write %s\n", argv[i + 1]); return 2; } }
        else if (!strcmp(argv[i], "--timed")) { t.timed = fopen(argv[i + 1], "w"); if (!t.timed) { fprintf(stderr, "cannot write %s\n", argv[i + 1]); return 2; } }
        else { fprintf(stderr, "unknown option %s\n%s", argv[i], usage); return 2; }
    }
    if (input.empty() || out.empty() || frames < 1) { fputs(usage, stderr); return 2; }
    RomInfo rom;
    std::string err;
    if (!load_rom(argv[2], rom, err)) { fprintf(stderr, "error: %s\n", err.c_str()); return 2; }
    nesdump::InputFile in;
    if (!in.load(input, err)) { fprintf(stderr, "error: %s\n", err.c_str()); return 2; }
    std::vector<uint8_t> frame(NRT_FRAME_BYTES, 0);
    nrt_cart cart = { rom.prg.data(), (uint32_t)rom.prg.size(), rom.chr.empty() ? nullptr : rom.chr.data(),
                      (uint32_t)rom.chr.size(), rom.vertical ? uint8_t(1) : uint8_t(0), (uint8_t)rom.mapper,
                      rom.battery ? uint8_t(1) : uint8_t(0), nullptr };
    std::vector<uint8_t> storage(nrt_machine_size() + nrt_machine_align());
    uintptr_t p = ((uintptr_t)storage.data() + nrt_machine_align() - 1) & ~(uintptr_t)(nrt_machine_align() - 1);
    nrt_machine* m = nrt_machine_init((void*)p, storage.size() - (size_t)(p - (uintptr_t)storage.data()), &cart, frame.data());
    if (!m) { fprintf(stderr, "error: unsupported cart\n"); return 2; }
    nrt_ports ports = {};
    ports.port_enabled[0] = in.ports[0] == 1;
    ports.port_enabled[1] = in.ports[1] == 1;
    ports.four_score = in.fourscore;
    ports.famicom_4player = in.ports[2] == 3;
    nrt_set_ports(m, &ports);
    t.f = fopen(out.c_str(), "wb");
    if (!t.f) { fprintf(stderr, "error: cannot write %s\n", out.c_str()); return 2; }
    fwrite("TRC1\0\0\0\0", 1, 8, t.f);
    t.m = m;
    nrt_bus_watch watch = { &t, Tracer::on_io, Tracer::on_ram };
    nrt_set_bus_watch(m, &watch);
    nrt_hooks hooks = { &t, Tracer::on_instruction, nullptr };
    nrt_set_hooks(m, &hooks);
    for (int f = 1; f <= frames; ++f) {
        const nesdump::InputFrame fr = in.at(f);
        if (fr.commands & 2) nrt_power_cycle(m);
        if (fr.commands & 1) nrt_soft_reset(m);
        const uint8_t bytes[4] = { (uint8_t)fr.pads, (uint8_t)(fr.pads >> 8), (uint8_t)(fr.pads >> 16), (uint8_t)(fr.pads >> 24) };
        nrt_set_pads(m, bytes);
        t.frame_no = f;
        nrt_run_frame(m);
    }
    t.flush();
    if (t.timed) fclose(t.timed);
    if (t.nmi_frames) fclose(t.nmi_frames);
    fseek(t.f, 4, SEEK_SET);
    const uint8_t n[4] = { (uint8_t)t.total, (uint8_t)(t.total >> 8), (uint8_t)(t.total >> 16), (uint8_t)(t.total >> 24) };
    fwrite(n, 1, 4, t.f);
    fclose(t.f);
    printf("%d frames, %u events -> %s (%u NMIs)\n", frames, t.total, out.c_str(), nrt_nmi_count(m));
    return 0;
}

}  // namespace tracemode

int main(int argc, char** argv)
{
    if (argc >= 2 && strcmp(argv[1], "call") == 0) return callmode::main_call(argc, argv);
    if (argc >= 2 && strcmp(argv[1], "trace") == 0) return tracemode::main_trace(argc, argv);
    if (argc >= 2 && strcmp(argv[1], "record") == 0) return recmode::main_record(argc, argv);
    return main_dump(argc, argv);
}
