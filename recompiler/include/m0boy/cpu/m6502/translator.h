/* 6502-family -> C region translator, shared by the NES (2A03, 6502
 * dialect) and the PC Engine (HuC6280, 6502 + 65C02 extensions + its own
 * opcodes).
 *
 * The translator owns the opcode table, instruction metadata, coverage
 * selection, region planning, flag liveness, dispatch table generation and
 * the generated-file layout.  What differs between platforms -- how code
 * bytes are fetched and banked, how control contexts change, which cycles
 * the clock charges, how operands and flags reach the runtime macros, and
 * which extensions exist -- is a Platform.
 *
 * The 65C816 is deliberately not a third platform here: its variable
 * accumulator/index widths and 24-bit address/bank context change the
 * instruction encoding, cycle accounting and emitted state model (see
 * docs/SNES.fr.md), so the SNES keeps its own emitter. */
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <ostream>
#include <set>
#include <string>
#include <vector>

namespace m0boy::m6502tr {

enum class Mode {
    imp, acc, imm, zp, zpx, zpy, abs, absx, absy, ind, izx, izy, rel,
    tst_zp, tst_zpx, tst_abs, tst_absx, block,
};

enum class Op {
    none, lda, ldx, ldy, sta, stx, sty, stz, and_, ora, eor, adc, sbc, cmp, cpx, cpy, bit,
    asl, lsr, rol, ror, inc, dec, ina, dea, inx, iny, dex, dey,
    tsb, trb, tst, rmb, smb, tam, tma, st0, st1, st2,
    bra, bpl, bmi, bvc, bvs, bcc, bcs, bne, beq, bbr, bbs,
    jmp, jsr, bsr, rts, rti,
    pha, php, phx, phy, pla, plp, plx, ply,
    clc, sec, cli, sei, clv, cld, sed, set, nop,
    tax, tay, txa, tya, tsx, txs, cla, clx, cly, sxy, sax, say, csl, csh,
    tii, tdd, tin, tia, tai,
    /* NMOS unofficial, the stable ones: a read-modify-write then the ALU, and the combined loads */
    ulax, usax, slo, rla, sre, rra, dcp, isc, anc, alr, arr, axs,
};

enum class Shape {
    none, load, store, logic, arith, cmp, bit, shift, incdec, tsbtrb, tst, rmbsmb,
    tam, tma, stv, block, imp, flow,
};

struct OpInfo {
    Op op = Op::none;
    Shape shape = Shape::none;
    Mode mode = Mode::imp;
    uint8_t cycles = 0;
    uint8_t len = 1;
    bool cross = false; /* NES indexed read: +1 cycle on a page crossing */
};

/* The 6502 table for huc6280=false (NES: documented 6502 only, NES cycle
 * counts), the HuC6280 table for true (PC Engine: 65C02/6280 extensions,
 * mednafen cycle counts, no page-cross penalties). */
const std::vector<OpInfo>& table(bool huc6280);

/* Flag liveness bits: N|Z|C|V; the I/D/T bits stay outside the model. */
enum : uint8_t { FNZ_N = 1, FNZ_Z = 2, FNZ_C = 4, FNZ_V = 8, FNZ_ALL = 0xF };
uint8_t flag_writes(Op op);
uint8_t flag_reads(Op op);
bool is_branch(Op op);

std::string hex(unsigned v, int digits = 4);
std::string hex64(uint64_t v);

/* One instruction instance: an address under a platform context (NES:
 * bank byte 0xFF for the fixed window; HuC6280: packed MPR bytes). */
struct Key {
    uint16_t pc = 0;
    uint64_t ctx = 0;
    bool operator<(const Key& o) const { return pc != o.pc ? pc < o.pc : ctx < o.ctx; }
};

struct Ins {
    uint16_t addr = 0;
    uint64_t ctx = 0;
    uint8_t bank = 0; /* low byte of ctx, the NES emitter's bank */
    uint8_t code = 0;
    uint8_t o[6] = {0};
    OpInfo info;
    unsigned len = 1;
    uint16_t next = 0;
    uint16_t target = 0;
    bool has_target = false;
    bool falls = true;
    uint32_t hits = 0;
    bool dynamic = false;
    uint8_t live_out = FNZ_ALL;
    bool label = false;
    int region = -1;
    unsigned local = 0;
    unsigned global = 0;
};

/* Coverage as the recompiler receives it from a system front end.  A loose
 * entry carries profile hits/dynamic marks for every instance at pc
 * without naming a context (old PC Engine files). */
struct ProfileEntry {
    uint16_t pc = 0;
    uint64_t ctx = 0;
    uint32_t hits = 0;
    bool dynamic = false;
    bool loose = false;
};

struct Options {
    bool precise = false;
    size_t max_instructions = 0;
    unsigned check_cycles = 48;
    size_t regions_per_file = 0;
    bool timed = true; /* false: the translated code carries no cycle budget check */
};

struct EmitStats {
    size_t compiled = 0, covered = 0, regions = 0, entries = 0;
    std::vector<std::string> parts;
};

class Platform;

/* Read-only view of the translated program passed to the platform's
 * emission hooks. */
struct View {
    Platform& platform;
    const Options& opt;
    const std::map<Key, Ins>& ins;
    const std::vector<std::vector<Key>>& regions;
    const std::vector<bool>& returns;

    const Ins* find(uint16_t pc, uint64_t ctx) const;
    const Ins* target(const Ins& from, uint16_t to) const;
    const Ins* return_site(const Ins& call) const;
    std::string label(const Ins& in) const;
};

class Platform {
public:
    virtual ~Platform() = default;

    /* ---- decoding and platform map ------------------------------------ */
    virtual bool huc6280() const = 0;
    virtual std::optional<uint8_t> byte_at(uint16_t pc, uint64_t ctx) const = 0;
    /* a JMP (abs) target folded through ROM, when the platform proves it */
    virtual std::optional<uint16_t> indirect_jmp_target(uint16_t /*ptr*/, uint64_t /*ctx*/) const {
        return std::nullopt;
    }
    virtual std::vector<Key> roots() const = 0;
    /* context control carries into `to` from `in` */
    virtual uint64_t follow_ctx(const Ins& in, uint16_t /*to*/) const { return in.ctx; }
    virtual bool normalize_entry(ProfileEntry& /*e*/) const { return true; }

    /* ---- planning ----------------------------------------------------- */
    virtual bool can_join(const Ins& back, const Key& key) const;
    virtual bool marks_after(const Ins& /*in*/) const { return false; }
    /* instructions that must each start a region (a C function of their own) */
    virtual std::set<Key> region_starts(const std::map<Key, Ins>& /*ins*/) const { return {}; }
    virtual bool return_site_allowed(const Ins& /*call*/, const Ins& /*back*/) const { return true; }
    virtual unsigned cycle_weight(const Ins& in) const { return in.info.cycles + 2; }
    virtual void prepare(const View& /*view*/) {}

    /* ---- emitted C ---------------------------------------------------- */
    virtual std::string file_prefix() const = 0;
    virtual void emit_globals(std::ostream& o, bool split) const = 0;
    virtual void emit_shared_externs(std::ostream& o) const { (void)o; }
    virtual std::string region_decl(int r, bool split) const = 0;
    virtual void emit_region_head(std::ostream& o, const View& view, int r) const = 0;
    virtual std::string label(const Ins& in) const = 0;
    virtual bool emit_ins(std::ostream& o, const Ins& in, const View& view, bool state, bool tail) = 0;
    virtual void emit_go(std::ostream& o, const Ins& from, uint16_t to, const View& view) const = 0;
    virtual void emit_return_switch(std::ostream& o, const View& view, int r,
                                    const std::vector<Key>& keys) const = 0;
    virtual void emit_region_tail(std::ostream& o, const View& view, int r, bool has_returns) const = 0;

    /* ---- dispatch table ----------------------------------------------- */
    virtual std::string region_fn_type() const = 0;
    virtual std::string lookup_name() const = 0;
    virtual std::string lookup_params() const = 0;
    virtual std::string lookup_ctx_setup() const = 0;
    virtual bool lookup_hash32() const { return false; }
    virtual std::string ctx_type() const = 0;
    virtual std::string ctx_array() const = 0;
    virtual std::string format_ctx(uint64_t v) const = 0;
    virtual std::string enter_name() const = 0;
    virtual std::string next_var() const = 0;
};

std::string translate(Platform& platform, std::vector<ProfileEntry> profile,
                      const Options& options, EmitStats& stats);

} // namespace m0boy::m6502tr
