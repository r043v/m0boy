/* Z80 -> C, shared translator (m0boy/cpu/z80/translate.h).
 *
 * The instruction heads come only from deepeel's coverage (played and
 * static marks alike); m0recomp discovers no code by itself.  They are
 * grouped by address into regions, one C function each, with gotos inside
 * and a switch on pc at entry.  CALL becomes a C call followed by a check that the guest returned
 * where expected (otherwise the C stack unwinds to a dispatch loop); every
 * other exit sets pc and returns or tail-calls the target region.  Flags are
 * computed only when a later instruction can read them; cycles and refresh
 * are added in batches.  Instructions without a hand-written lowering use
 * the interpreter's semantics (z80_ops.h) on constant operands. */
#include "m0boy/cpu/z80/translate.h"
#include "z80.h"
#include <algorithm>
#include <deque>
#include <iomanip>
#include <map>
#include <set>
#include <sstream>

namespace m0boy::z80tr {
namespace {

constexpr uint8_t FC = 1, FN = 2, FPV = 4, FX = 8, FH = 16, FY = 32, FZ = 64, FS = 128, FALL = 0xff;

enum class Flow { Seq, Jump, JumpCond, Djnz, Call, CallCond, Ret, RetCond, Reti, JumpDyn, Halt, Repeat, Ei, Dynamic, Bad };

struct Ins {
    uint16_t addr = 0;
    Loc loc = 0;
    z80_decoded_t d{};
    Flow flow = Flow::Seq;
    uint16_t target = 0;
    Dest next_dest, target_dest;
    bool remap = false;              ///< writes a mapper register: leave the region after it
    bool stores = false;             ///< sync_stores: writes memory (not the stack), a sync follows it
    bool writes = false;             ///< writes memory other than the stack
    unsigned cycles = 0, taken = 0; ///< not taken (or only) / taken
    uint8_t use = 0, def = 0;
    bool timed = false;              ///< observes machine.cyc or R: flush before
    bool covered = false;
    uint32_t hits = 0;               ///< executions the profile recorded (0: statically reached)
    int region = -1;
    size_t order = 0;
    bool label = false, sw_case = false, loop_head = false;
    bool sync_before = false;        ///< fast mode: a bounded sync (BSYNC) here
    bool sync_forced = false;        ///< ... where flags are live: they are kept
    bool port_wait = false;          ///< branch closing an I/O/status polling loop (port)
    bool port_spin = false;          ///< backward branch of a loop that may wait for the machine (port)
    unsigned delay_cycles = 0;       ///< one lap of a pure delay loop, closed by this branch (port)
    unsigned sync_run = 0;           ///< T-states since a sync on the forward jumps here
    uint8_t live_in = 0, live_out = 0;
    uint16_t next() const { return static_cast<uint16_t>(addr + d.length); }
    bool falls() const {
        return flow == Flow::Seq || flow == Flow::JumpCond || flow == Flow::Djnz || flow == Flow::Call ||
               flow == Flow::CallCond || flow == Flow::RetCond || flow == Flow::Halt || flow == Flow::Repeat ||
               flow == Flow::Ei;
    }
    bool calls() const { return flow == Flow::Call || flow == Flow::CallCond; }
    bool jumps() const { return flow == Flow::Jump || flow == Flow::JumpCond || flow == Flow::Djnz; }
};

std::string lab(Loc a) {
    std::ostringstream o;
    o << "L_" << std::hex << std::setw(a > 0xffff ? 6 : 4) << std::setfill('0') << a;
    return o.str();
}
std::string hexloc(Loc a) { return a > 0xffff ? hex(a, 6) : hex(a); }

/* The interpreter measures cycles and flow on the platform's view. */
struct Sandbox {
    Platform* platform;
    bool wrote = false;     ///< the measured instruction wrote memory
};
uint8_t sb_read(void* u, uint16_t a) { return static_cast<Sandbox*>(u)->platform->bus_read(a); }
void sb_write(void* u, uint16_t, uint8_t) { static_cast<Sandbox*>(u)->wrote = true; }
uint8_t sb_in(void*, uint16_t) { return 0xff; }
void sb_out(void*, uint16_t, uint8_t) {}

struct Run { unsigned cycles; uint16_t pc; };
Run measure(Sandbox& sb, const z80_decoded_t& d, uint16_t addr, uint8_t f, uint16_t bc) {
    z80_t c{};
    c.user = &sb; c.read = sb_read; c.write = sb_write; c.in = sb_in; c.out = sb_out;
    c.pc = addr; c.f = f; c.bc = bc; c.a = 0x5a; c.hl = 0xc100; c.sp = 0xd000;
    unsigned cycles = z80_execute_decoded(&c, &d);
    return { cycles, c.pc };
}

uint8_t cond_flag(unsigned cc) {
    static const uint8_t f[4] = { FZ, FC, FPV, FS };
    return f[cc >> 1];
}
/* One turn of a loop that may be waiting (Ins::port_spin).  1024 laps: more
 * than any 8-bit counted loop, about a frame of a waiting one. */
std::string port_spin(uint16_t target) {
    char text[120];
    std::snprintf(text, sizeof text, "if (++spin_ >= 1024u) { spin_ = 0; if (sg_gen_port_wait(0x%04x)) return; }", target);
    return text;
}

/* Registers only: no memory, no port, no interrupt control. */
bool register_only(const z80_decoded_t& d) {
    if (d.group != 0 || d.index) return false;
    const unsigned op = d.opcode, x = op >> 6, y = (op >> 3) & 7, z = op & 7;
    if (x == 1) return y != 6 && z != 6;
    if (x == 2) return z != 6;
    if (x == 3) return z == 6; /* ALU A,n */
    if (op == 0x00 || z == 3 || z == 7 || (op & 0xCF) == 0x09 || (op & 0xCF) == 0x01) return true;
    return (z == 4 || z == 5 || z == 6) && y != 6;
}

std::string cond_expr(unsigned cc) {
    static const char* names[4] = { "F_Z", "F_C", "F_PV", "F_S" };
    std::string t = std::string("(Z.f & ") + names[cc >> 1] + ")";
    return (cc & 1) ? t : "!" + t;
}

/* Flags read and written; unknown cases read everything and write nothing. */
void flag_info(const z80_decoded_t& d, uint8_t& use, uint8_t& def, bool& timed) {
    const unsigned op = d.opcode, x = op >> 6, y = (op >> 3) & 7, z = op & 7, p = y >> 1, q = y & 1;
    use = def = 0;
    timed = false;
    const uint8_t all_but_c = FALL & ~FC;
    if (d.group == 1) {
        if (x == 0) { def = FALL; if (y == 2 || y == 3) use = FC; }
        else if (x == 1) def = all_but_c;
        return;
    }
    if (d.group == 2) {
        if (x == 1) switch (z) {
        case 0: def = all_but_c; timed = true; return;          /* IN r,(C) */
        case 1: timed = true; return;                            /* OUT (C),r */
        case 2: use = FC; def = FALL; return;                    /* SBC/ADC HL,rr */
        case 4: def = FALL; return;                              /* NEG */
        case 7:
            if (y == 1 || y == 3) timed = true;                  /* LD R,A / LD A,R */
            if (y == 2 || y == 3 || y == 4 || y == 5) def = all_but_c;
            return;
        default: return;
        }
        if (x == 2 && y >= 4 && z <= 3) {
            if (z == 0) def = FH | FPV | FN | FX | FY;
            else if (z == 1) def = all_but_c;
            else { def = FALL; timed = true; }
        }
        return;
    }
    if (x == 1) return;
    if (x == 2) { def = FALL; if (y == 1 || y == 3) use = FC; return; }
    if (x == 0) switch (z) {
    case 0:
        if (y == 1) { use = FALL; def = FALL; }                  /* EX AF,AF' */
        else if (y >= 4) use = cond_flag(y - 4);
        return;
    case 1: if (q) def = FH | FN | FC | FX | FY; return;        /* ADD HL,rr */
    case 4: case 5: def = all_but_c; return;
    case 7:
        switch (y) {
        case 0: case 1: def = FC | FN | FH | FX | FY; return;
        case 2: case 3: use = FC; def = FC | FN | FH | FX | FY; return;
        case 4: use = FC | FH | FN; def = FALL & ~FN; return;   /* DAA */
        case 5: def = FH | FN | FX | FY; return;                 /* CPL */
        case 6: use = FX | FY; def = FC | FH | FN | FX | FY; return; /* SCF */
        default: use = FC | FX | FY; def = FC | FH | FN | FX | FY; return; /* CCF */
        }
    default: return;
    }
    switch (z) { /* x == 3 */
    case 0: case 2: case 4: use = cond_flag(y); return;
    case 1: if (!q && p == 3) def = FALL; return;                /* POP AF */
    case 3: if (y == 2 || y == 3) timed = true; return;          /* OUT/IN (n) */
    case 5: if (!q && p == 3) use = FALL; return;                /* PUSH AF */
    case 6: def = FALL; if (y == 1 || y == 3) use = FC; return;
    default: return;
    }
}

/* Does the instruction compute new flags (Zilog's Q latch)?  POP AF and
 * EX AF,AF' load F without computing it; prefixes clear Q first. */
bool computes_flags(const z80_decoded_t& d) {
    const unsigned op = d.opcode, x = op >> 6, y = (op >> 3) & 7, z = op & 7, q = y & 1;
    if (d.group == 1) return x != 2 && x != 3;
    if (d.group == 2) {
        if (x == 1) {
            if (z == 0 || z == 2 || z == 4) return true;
            if (z == 7) return y >= 2 && y <= 5;
            return false;
        }
        return x == 2 && y >= 4 && z <= 3;
    }
    if (x == 0) {
        if (z == 1) return q != 0;
        return z == 4 || z == 5 || z == 7;
    }
    if (x == 2) return true;
    return x == 3 && z == 6;
}

class Emitter {
public:
    Emitter(Platform& p, const Options& opt) : p_(p), opt_(opt) {
        /* a sync per instruction makes large functions very costly to compile */
        if (opt_.precise) opt_.max_region_instructions = std::min<size_t>(opt_.max_region_instructions, 32);
        sb_.platform = &p;
    }
    std::string run(const std::vector<HotLoc>& hot, EmitStats& stats);

private:
    Platform& p_;
    Options opt_;
    Sandbox sb_;
    std::map<Loc, Ins> ins_;
    std::vector<std::vector<Loc>> regions_;
    uint32_t pend_cy_ = 0, pend_rf_ = 0;
    /* Sites of the instruction being emitted expand the out-of-line helpers
     * (sg_gen.h) when it ran this hot: PUSH/POP/RD/WR are the same bodies
     * without the call; flash pays a few bytes per site, and the budget
     * decides how many instructions fit. */
    uint32_t hot_threshold_ = 0xffffffffu;
    uint32_t cur_hits_ = 0;
    bool hot_site() const { return cur_hits_ >= hot_threshold_; }
    std::string rd_expr(const std::string& a) const { return std::string(hot_site() ? "RD(" : "sg_rd(") + a + ")"; }
    std::string wr_stmt(const std::string& a, const std::string& v) const {
        return std::string(hot_site() ? "WR(" : "sg_wr(") + a + ", " + v + ")";
    }
    std::string push_stmt(const std::string& v) const { return std::string(hot_site() ? "PUSH(" : "sg_push(") + v + ")"; }
    std::string pop_expr() const { return hot_site() ? "POP()" : "sg_pop()"; }
    EmitStats* stats_ = nullptr;
    bool track_wz_ = false;     ///< some BIT n,(HL) can read MEMPTR: keep Z.wz
    bool track_q_ = false;      ///< some SCF/CCF can read Q: keep Z.q
    bool track_li_ = false;     ///< some LD A,I/R: clear Z.li after other instructions
    std::string wz_line(const std::string &expr) const {
        return track_wz_ ? "    Z.wz = (uint16_t)(" + expr + ");\n" : "";
    }
    void emit_q(std::ostringstream& o, const z80_decoded_t& d) const {
        if (track_q_) o << "    Z.q = " << (computes_flags(d) ? 1 : 0) << ";\n";
    }
    void emit_li0(std::ostringstream& o) const {
        if (track_li_) o << "    Z.li = 0;\n";
    }

    static uint16_t addr_of(Loc l) { return static_cast<uint16_t>(l); }
    static unsigned page_of(Loc l) { return l >> 16; }

    bool decode(Loc loc, Ins& in);
    Ins* find(Loc a) { auto it = ins_.find(a); return it == ins_.end() ? nullptr : &it->second; }
    void plan();
    void flush(std::ostringstream& o) {
        if (pend_cy_ || pend_rf_) {
            if (!opt_.port) {
                if (pend_rf_) o << "    ADV(" << pend_cy_ << ", " << pend_rf_ << ");\n";
                else o << "    CY(" << pend_cy_ << ");\n";
            }
        }
        pend_cy_ = pend_rf_ = 0;
    }
    std::string region_name(int r) const { return opt_.region_prefix + std::to_string(r); }
    std::string guard(const Dest& d) const {
        return "machine.page[" + std::to_string(d.guard_slot) + "] == " + std::to_string(d.guard_page);
    }
    /* still in the caller's page after a call or an event (banked slots) */
    std::string page_check(const Ins& in) const {
        const int s = p_.slot_of(in.addr);
        if (s < 0) return "";
        return " || machine.page[" + std::to_string(s) + "] != " + std::to_string(page_of(in.loc));
    }
    void rflush(std::ostringstream& o) const {
        if (opt_.defer_refresh) o << "    SG_R_FLUSH();\n";
    }
    void transfer(std::ostringstream& o, const Ins& from, uint16_t target, const Dest& dest);
    void emit_region(std::ostringstream& o, int r);
    void emit_ins(std::ostringstream& o, Ins& in, const Ins* following);
    bool emit_native(std::ostringstream& o, const Ins& in, bool flags);
    std::string poll_skip(const Ins& back);
    void detect_port_waits();
    void emit_generic(std::ostringstream& o, const Ins& in);
    std::string reg8(unsigned r, const z80_decoded_t& d) const;
    std::string addr_hl(const z80_decoded_t& d) const;
    std::string pair(unsigned p, const z80_decoded_t& d) const;
    static std::string decoded(const z80_decoded_t& d);
};

bool Emitter::decode(Loc loc, Ins& in) {
    const uint16_t addr = addr_of(loc);
    if (!p_.in_code(loc)) return false;
    p_.select(loc);
    z80_t c{};
    c.user = &sb_; c.read = sb_read;
    c.pc = addr;
    in.addr = addr;
    in.loc = loc;
    if (!z80_decode(&c, &in.d)) return false;
    if (!p_.fits(loc, in.d.length) || !p_.translatable(in.d.group, in.d.opcode)) return false;
    if (p_.dynamic_operand(loc)) {
        /* Patched operands: the guard keeps the opcode byte only and the
         * runtime decodes and executes the live bytes at this address. */
        in.flow = Flow::Dynamic;
        in.use = FALL;
        in.def = 0;
        return true;
    }
    const z80_decoded_t& d = in.d;
    const unsigned op = d.opcode, x = op >> 6, y = (op >> 3) & 7, z = op & 7, p = y >> 1, q = y & 1;
    flag_info(d, in.use, in.def, in.timed);
    const uint16_t next = in.next();
    if (d.group == 0) {
        if (x == 0 && z == 0 && y >= 2) {
            in.flow = y == 2 ? Flow::Djnz : y == 3 ? Flow::Jump : Flow::JumpCond;
            in.target = static_cast<uint16_t>(next + static_cast<int8_t>(d.immediate));
        } else if (op == 0x76) in.flow = Flow::Halt;
        else if (x == 3) switch (z) {
        case 0: in.flow = Flow::RetCond; break;
        case 1: if (q && p == 0) in.flow = Flow::Ret; else if (q && p == 2) in.flow = Flow::JumpDyn; break;
        case 2: in.flow = Flow::JumpCond; in.target = d.immediate; break;
        case 3: if (y == 0) { in.flow = Flow::Jump; in.target = d.immediate; } else if (y == 7) in.flow = Flow::Ei; break;
        case 4: in.flow = Flow::CallCond; in.target = d.immediate; break;
        case 5: if (q && p == 0) { in.flow = Flow::Call; in.target = d.immediate; } break;
        case 7: in.flow = Flow::Call; in.target = static_cast<uint16_t>(y * 8); break;
        default: break;
        }
        /* LD (nn),A / LD (nn),HL onto the mapper register of this code's slot */
        if (x == 0 && z == 2 && !q && p >= 2) in.remap = p_.remaps(addr, d.immediate, p == 2 ? 2 : 1);
    } else if (d.group == 2) {
        if (x == 1 && z == 5) in.flow = Flow::Reti;
        else if (x == 2 && y >= 6 && z <= 3) in.flow = Flow::Repeat;
        if (x == 1 && z == 3 && !q) in.remap = p_.remaps(addr, d.immediate, 2); /* LD (nn),rr */
    }
    in.next_dest = p_.resolve(in.loc, next);
    if (in.jumps() || in.calls()) in.target_dest = p_.resolve(in.loc, in.target);
    /* Cycles from the interpreter: both outcomes of a condition. */
    sb_.wrote = false;
    Run a = measure(sb_, d, addr, 0x00, 0x0101), b = measure(sb_, d, addr, 0xff, 0x0201);
    /* PUSH, CALL, RST and EX (SP),HL write the stack, which does not alias the mapper registers */
    const bool stack_write = d.group == 0 && ((x == 3 && (z == 5 || z == 7)) || op == 0xe3);
    in.writes = sb_.wrote && !stack_write;
    in.stores = opt_.sync_stores && in.writes;
    const unsigned wait = d.refresh * p_.m1_wait();
    switch (in.flow) {
    case Flow::JumpCond: case Flow::CallCond: case Flow::RetCond: case Flow::Djnz: {
        const bool a_taken = a.pc != next, b_taken = b.pc != next;
        if (in.flow != Flow::RetCond && in.target == next) {
            /* JR/JP/CALL cc, DJNZ to the next instruction: PC cannot tell the outcomes apart, the cycles do (a taken
             * branch never costs less) */
            in.taken = std::max(a.cycles, b.cycles);
            in.cycles = std::min(a.cycles, b.cycles);
            break;
        }
        if (a_taken == b_taken) return false; /* not expected: leave to the interpreter */
        in.taken = a_taken ? a.cycles : b.cycles;
        in.cycles = a_taken ? b.cycles : a.cycles;
        break;
    }
    case Flow::Repeat: in.cycles = 16; in.taken = 21; break;
    default: in.cycles = in.taken = a.cycles; break;
    }
    in.cycles += wait; in.taken += wait;
    return true;
}

void Emitter::plan() {
    std::set<Loc> function_starts;
    if (opt_.port) {
        for (const auto& [a, in] : ins_) {
            (void)a;
            if ((in.flow == Flow::Call || in.flow == Flow::CallCond) &&
                in.target_dest.loc != NOLOC && ins_.count(in.target_dest.loc))
                function_starts.insert(in.target_dest.loc);
        }
    }
    /* Regions: runs of nearby instructions.  (Regions grown along the
     * control-flow graph instead were tried on Ristar: 72 k dispatch entries
     * instead of 39 k and 50 % more machine code, whatever the cap — a
     * routine split at the cap, and every overlapping instruction stream,
     * leaves through the dispatcher, where address proximity keeps a goto.) */
    const Ins* prev = nullptr;
    for (auto& [a, in] : ins_) {
        /* banked: one slot (and page) per region */
        bool split = !prev || in.loc > prev->loc + prev->d.length + 32 ||
                     (in.loc >> 16) != (prev->loc >> 16) || p_.slot_of(in.addr) != p_.slot_of(prev->addr) ||
                     in.flow == Flow::Dynamic || prev->flow == Flow::Dynamic ||
                     (opt_.port && function_starts.count(in.loc) != 0);
        if (!split && regions_.back().size() >= opt_.max_region_instructions &&
            !(prev->falls() && prev->next_dest.loc == in.loc))
            split = true;
        if (split) regions_.emplace_back();
        in.region = static_cast<int>(regions_.size() - 1);
        in.order = regions_.back().size();
        regions_.back().push_back(a);
        prev = &in;
    }
    /* A head nothing falls into (region start, or behind a jump or return) is
     * entered from outside: without a dispatch case its code would be dead. */
    for (auto& reg : regions_) {
        const Ins* before = nullptr;
        for (Loc a : reg) {
            Ins& f = ins_[a];
            if (!before || !before->falls() || before->next_dest.loc != f.loc) f.label = f.sw_case = true;
            before = &f;
        }
    }
    for (Loc v : p_.vectors())
        if (Ins* t = find(v)) t->label = t->sw_case = true;
    for (Loc v : opt_.entries) /* pushed return addresses, jump tables */
        if (Ins* t = find(v)) t->label = t->sw_case = true;
    for (auto& [a, in] : ins_) {
        if (in.falls()) {
            if (Ins* n = find(in.next_dest.loc)) {
                const bool adjacent = n->region == in.region && n->order == in.order + 1;
                if (!adjacent) { n->label = true; if (n->region != in.region) n->sw_case = true; }
                /* resumption points: after a call returns, after HALT, after
                 * the instruction that follows EI, after a mapper write, and
                 * after an EI or a repeating block (NMI can resume there) */
                if (in.calls() || in.flow == Flow::Halt || in.flow == Flow::Repeat || in.remap) n->label = n->sw_case = true;
                if (in.flow == Flow::Ei) {
                    n->label = n->sw_case = true;
                    if (Ins* m = find(n->next_dest.loc)) m->label = m->sw_case = true;
                }
            }
        }
        if (in.flow == Flow::Repeat) in.label = in.sw_case = in.loop_head = true;
        if (in.jumps() || in.calls()) {
            if (Ins* t = find(in.target_dest.loc)) {
                t->label = true;
                if (in.calls() || t->region != in.region) t->sw_case = true;
                if (!in.calls() && t->region == in.region && t->order <= in.order) t->loop_head = t->sw_case = true;
            }
        }
    }
    if (opt_.entry_all) for (auto& [a, in] : ins_) in.label = in.sw_case = true;
    /* Flag liveness, global least fixed point over every region: a direct
     * transfer between compiled regions (a goto, a jump or the run into the
     * next region) carries exactly what the target still reads there — the
     * same reasoning as inside one region.  Everything that leaves for the
     * interpreter, the callee side of a call and the return sites keep all
     * flags live. */
    auto liveness = [&]() {
        for (auto& [a, in] : ins_) in.live_in = in.live_out = 0;
        for (bool changed = true; changed;) {
            changed = false;
            for (auto& reg : regions_) {
                for (size_t k = reg.size(); k-- > 0;) {
                    Ins& in = ins_[reg[k]];
                    uint8_t out = 0;
                    if (opt_.precise || in.calls() || in.remap || in.stores || in.flow == Flow::Ei || in.flow == Flow::Bad) out = FALL;
                    if (in.falls()) {
                        Ins* n = find(in.next_dest.loc);
                        out |= n ? n->live_in : FALL;
                    }
                    if (in.jumps()) {
                        Ins* t = find(in.target_dest.loc);
                        out |= t ? t->live_in : FALL;
                    }
                    if (in.flow == Flow::Ret || in.flow == Flow::RetCond || in.flow == Flow::Reti ||
                        in.flow == Flow::JumpDyn || in.flow == Flow::Dynamic)
                        out = FALL;
                    /* a forced sync may take an interrupt that pushes AF */
                    const uint8_t live_in = in.sync_forced ? FALL : static_cast<uint8_t>(in.use | (out & ~in.def));
                    if (out != in.live_out || live_in != in.live_in) {
                        in.live_out = out;
                        in.live_in = live_in;
                        changed = true;
                    }
                }
            }
        }
    };
    liveness();
    /* Fast mode: an interrupt waits for the next sync, at loop heads (Ristar's
     * water: a line interrupt taken 185 T-states late, after a loop body,
     * reprogrammed the line counter after its reload; the next frame's
     * display-off came 21 lines early, 12 black lines).  Bounded syncs
     * (BSYNC, SG_BOUNDED_SYNC) keep that delay near sync_cycles: once that
     * many T-states have run since the last sync on the straight path, the
     * next instruction that needs no flag gets one, so that no dead flag has
     * to be computed for it (the interrupt pushes whatever Z.f holds there,
     * a value the code overwrites anyway); past twice the budget the sync is
     * forced and the flags are kept.  Counted along each region in order: a
     * label takes the longest of the path falling into it and the forward
     * jumps to it (backward jumps go to loop heads, which sync). */
    if (!opt_.precise && opt_.sync_cycles) {
        bool forced = false;
        for (auto& reg : regions_) {
            unsigned run = 0;
            for (Loc a : reg) {
                Ins& in = ins_[a];
                if (in.loop_head) run = 0;
                else run = std::max(run, in.sync_run);
                const unsigned cost = std::max(in.cycles, in.taken);
                if (run && run + cost > opt_.sync_cycles &&
                    (in.live_in == 0 || run + cost > 2 * opt_.sync_cycles)) {
                    in.sync_before = true;
                    if (in.live_in) in.sync_forced = forced = true;
                    run = 0;
                }
                run += cost;
                if (in.jumps())
                    if (Ins* t = find(in.target_dest.loc))
                        if (t->region == in.region && t->order > in.order) t->sync_run = std::max(t->sync_run, run);
                if (!in.falls() || in.calls() || in.flow == Flow::Ei || in.flow == Flow::Halt) run = 0;
            }
        }
        if (forced) liveness();
    }
}

std::string Emitter::reg8(unsigned r, const z80_decoded_t& d) const {
    static const char* n[8] = { "Z.b", "Z.c", "Z.d", "Z.e", "Z.h", "Z.l", nullptr, "Z.a" };
    if (r == 6) return rd_expr(addr_hl(d));
    return n[r];
}
std::string Emitter::addr_hl(const z80_decoded_t& d) const {
    if (!d.index) return "Z.hl";
    std::ostringstream o;
    o << "(uint16_t)(" << (d.index == 1 ? "Z.ix" : "Z.iy") << " + " << int(static_cast<int8_t>(d.displacement)) << ")";
    return o.str();
}
std::string Emitter::pair(unsigned p, const z80_decoded_t& d) const {
    if (p == 0) return "Z.bc";
    if (p == 1) return "Z.de";
    if (p == 2) return d.index == 1 ? "Z.ix" : d.index == 2 ? "Z.iy" : "Z.hl";
    return "Z.sp";
}

std::string Emitter::decoded(const z80_decoded_t& d) {
    std::ostringstream o;
    o << "{" << d.immediate << ", " << d.length << ", " << unsigned(d.opcode) << ", " << unsigned(d.index) << ", "
      << unsigned(d.group) << ", " << unsigned(d.displacement) << ", " << unsigned(d.refresh) << ", " << d.extra_cycles << "}";
    return o.str();
}

void Emitter::transfer(std::ostringstream& o, const Ins& from, uint16_t target, const Dest& dest) {
    const Ins* t = find(dest.loc);
    if (t && t->region == from.region && dest.guard_slot < 0) { o << "    goto " << lab(dest.loc) << ";\n"; return; }
    rflush(o);
    o << "    Z.pc = " << hex(target) << ";";
    if (t) { /* a jump, not a call: the target region replaces this frame (SG_TAIL, sg_gen.h) */
        if (dest.guard_slot >= 0) o << " if (" << guard(dest) << ")";
        o << " SG_TAIL(" << region_name(t->region) << ");";
    }
    o << " return;\n";
}

void Emitter::emit_generic(std::ostringstream& o, const Ins& in) {
    const z80_decoded_t& d = in.d;
    rflush(o);
    o << "    { static const z80_decoded_t d_ = " << decoded(d) << "; (void)sg_op(&d_); }\n";
    stats_->generic++;
}

/* Hand-written lowering of sequential instructions; false: use generic. */
bool Emitter::emit_native(std::ostringstream& o, const Ins& in, bool flags) {
    const z80_decoded_t& d = in.d;
    const unsigned op = d.opcode, x = op >> 6, y = (op >> 3) & 7, z = op & 7, p = y >> 1, q = y & 1;
    const bool ixhl = d.index != 0; /* H/L name IXH/IXL unless memory is involved */
    const uint8_t need = in.def & in.live_out; /* flags read later (all in precise mode) */
    const uint8_t SZXY = FS | FZ | FX | FY;
    auto ok = [&](unsigned r, bool plain) { return !(ixhl && !plain && (r == 4 || r == 5)); };
    std::string s;
    if (d.group == 1) {
        if (d.index && z != 6) return false; /* undocumented register copy */
        const unsigned r = d.index ? 6 : z;
        const std::string v = reg8(r, d);
        if (x == 1) { /* BIT: X/Y from the address high byte when indexed, from WZ for (HL) */
            if (!flags) { o << "    /* BIT: flags unused */\n"; return true; }
            const std::string mask = hex(1u << y, 2);
            if (d.index) {
                /* the indexed address feeds both the read and F5/F3: once */
                o << "    { uint16_t a_ = " << addr_hl(d) << "; uint8_t v_ = " << rd_expr("a_") << ";";
                if (track_wz_) o << " Z.wz = a_;";
                o << " Z.f = (uint8_t)((Z.f & 1) | 0x10 | ((a_ >> 8) & 0x28) | ((v_ & "
                  << mask << ") ? " << (y == 7 ? "0x80" : "0") << " : 0x44)); }\n";
            } else {
                const std::string xy = z == 6 ? std::string("(uint8_t)(Z.wz >> 8)") : std::string("v_");
                o << "    { uint8_t v_ = " << v << "; Z.f = (uint8_t)((Z.f & 1) | 0x10 | (" << xy << " & 0x28) | ((v_ & "
                  << mask << ") ? " << (y == 7 ? "0x80" : "0") << " : 0x44)); }\n";
            }
            return true;
        }
        if (x == 0) {
            std::string expr;
            if (flags) expr = "sg_rot" + std::to_string(y) + "(V_)";
            else {
                static const char* plain[8] = {
                    "(uint8_t)((V_ << 1) | (V_ >> 7))", "(uint8_t)((V_ >> 1) | (V_ << 7))",
                    "(uint8_t)((V_ << 1) | (Z.f & 1))", "(uint8_t)((V_ >> 1) | ((Z.f & 1) << 7))",
                    "(uint8_t)(V_ << 1)", "(uint8_t)((V_ >> 1) | (V_ & 0x80))",
                    "(uint8_t)((V_ << 1) | 1)", "(uint8_t)(V_ >> 1)" };
                expr = plain[y];
            }
            auto sub = [&](const std::string& val) { std::string e = expr; size_t pos;
                while ((pos = e.find("V_")) != std::string::npos) e.replace(pos, 2, val); return e; };
            if (r == 6) {
                o << "    { uint16_t a_ = " << addr_hl(d) << ";";
                if (d.index && track_wz_) o << " Z.wz = a_;";
                o << " uint8_t m_ = " << rd_expr("a_") << "; " << wr_stmt("a_", sub("m_")) << "; }\n";
            }
            else o << "    { uint8_t m_ = " << v << "; " << v << " = " << sub("m_") << "; }\n";
            return true;
        }
        const std::string mask = hex(1u << y, 2);
        if (r == 6) {
            o << "    { uint16_t a_ = " << addr_hl(d) << ";";
            if (d.index && track_wz_) o << " Z.wz = a_;";
            o << " " << wr_stmt("a_", "(uint8_t)(" + rd_expr("a_") + " " + (x == 2 ? std::string("& ~") : std::string("| ")) + mask + ")") << "; }\n";
        } else {
            o << "    " << reg8(r, d) << (x == 2 ? " &= (uint8_t)~" : " |= ") << mask << ";\n";
        }
        return true;
    }
    if (d.group == 2) {
        if (x == 1 && z == 4) { o << (flags ? "    sg_neg();\n" : "    Z.a = (uint8_t)-Z.a;\n"); return true; }
        if (x == 1 && z == 2) { o << wz_line("Z.hl + 1") << "    sg_hl16(" << q << ", " << pair(p, d) << ");\n"; return true; }
        if (x == 1 && z == 1) { /* OUT (C),r: port C (OUT (C),0 for y 6) */
            o << wz_line("Z.bc + 1") << "    " << opt_.io_out << "(Z.c, " << (y == 6 ? std::string("0") : reg8(y, d)) << ");\n";
            return true;
        }
        if (x == 1 && z == 0) { /* IN r,(C) (IN F,(C) for y 6: flags only) */
            o << wz_line("Z.bc + 1")
              << "    { uint8_t v_ = " << opt_.io_in << "(Z.c);" << (y == 6 ? "" : " " + reg8(y, d) + " = v_;")
              << (flags ? " Z.f = (uint8_t)((Z.f & 1) | z80_szp(v_));" : "") << " }\n";
            return true;
        }
        if (x == 1 && z == 3) { /* LD (nn),rr / LD rr,(nn) */
            const uint16_t nn = d.immediate, n1 = static_cast<uint16_t>(nn + 1);
            const std::string rr = pair(p, d);
            o << wz_line(hex(static_cast<uint16_t>(nn + 1)));
            if (!q) o << "    " << p_.mem_write(nn, "(uint8_t)" + rr) << " " << p_.mem_write(n1, "(uint8_t)(" + rr + " >> 8)") << "\n";
            else o << "    " << rr << " = (uint16_t)(" << p_.mem_read(nn) << " | (" << p_.mem_read(n1) << " << 8));\n";
            return true;
        }
        if (x == 2 && (y == 4 || y == 5) && z == 3) { /* OUTI / OUTD: unrolled VRAM uploads */
            o << (y == 4 ? "    sg_outi();\n" : "    sg_outd();\n");
            o << wz_line(std::string("Z.bc + ") + (y == 4 ? "1" : "-1"));
            return true;
        }
        if (x == 2 && (y == 4 || y == 5) && z == 0 && !flags) { /* LDI / LDD */
            const char* step = y == 4 ? "++" : "--";
            o << "    { uint8_t v_ = " << rd_expr("Z.hl") << "; " << wr_stmt("Z.de", "v_") << "; Z.hl" << step << "; Z.de" << step << "; Z.bc--; }\n";
            return true;
        }
        return false;
    }
    if (x == 1) {
        const bool plain = y == 6 || z == 6;
        if (!ok(y, plain) || !ok(z, plain)) return false;
        if (y == z) return true;
        if (d.index && (y == 6 || z == 6)) o << wz_line(addr_hl(d));
        if (y == 6) o << "    " << wr_stmt(addr_hl(d), reg8(z, d)) << ";\n";
        else o << "    " << reg8(y, d) << " = " << reg8(z, d) << ";\n";
        return true;
    }
    if (x == 2 || (x == 3 && z == 6)) {
        std::string v;
        if (x == 2) {
            if (!ok(z, z == 6)) return false;
            if (z == 6 && d.index) o << wz_line(addr_hl(d));
            v = reg8(z, d);
        } else v = hex(d.immediate & 255, 2);
        static const char* alu[8] = { "sg_add", "sg_adc", "sg_sub", "sg_sbc", "sg_and", "sg_xor", "sg_or", "sg_cp" };
        if (flags && !(need & ~(SZXY | FC))) { /* only S/Z/X/Y and carry read: inline */
            switch (y) {
            case 0: case 2: case 7: /* ADD, SUB, CP */
                if (need & ~(FZ | FC)) break;
                o << "    { uint32_t v_ = (uint32_t)Z.a " << (y ? "-" : "+") << " " << v << "; Z.f = (uint8_t)(((v_ >> 8) & 1) | ((uint8_t)v_ ? 0 : 0x40));"
                  << (y == 7 ? "" : " Z.a = (uint8_t)v_;") << " }\n";
                return true;
            case 4: case 5: case 6: /* AND, XOR, OR: carry cleared */
                o << "    Z.a " << (y == 4 ? "&" : y == 5 ? "^" : "|") << "= " << v << "; Z.f = z80_sz(Z.a);\n";
                return true;
            default: break;
            }
        }
        if (flags) switch (y) { /* all flags, inline (ADC/SBC keep the helper) */
        case 0: case 2: case 7: { /* ADD, SUB, CP (CP: X/Y from the operand) */
            if (!hot_site()) { o << "    " << alu[y] << "(" << v << ");\n"; return true; } /* a call, not 60 bytes, for what is not hot */
            const char* op = y ? "-" : "+";
            o << "    { uint32_t a_ = Z.a, b_ = " << v << ", r_ = a_ " << op << " b_; Z.f = (uint8_t)((r_ & 0x80) | ((uint8_t)r_ ? 0 : 0x40) | ("
              << (y == 7 ? "b_" : "r_") << " & 0x28) | ((a_ ^ b_ ^ r_) & 0x10) | (((" << (y ? "(a_ ^ b_)" : "~(a_ ^ b_)")
              << " & (a_ ^ r_)) >> 5) & 4) | " << (y ? "2 | " : "") << "((r_ >> 8) & 1));" << (y == 7 ? "" : " Z.a = (uint8_t)r_;") << " }\n";
            return true;
        }
        case 4: o << "    Z.a &= " << v << "; Z.f = (uint8_t)(z80_szp(Z.a) | 0x10);\n"; return true;
        case 5: o << "    Z.a ^= " << v << "; Z.f = z80_szp(Z.a);\n"; return true;
        case 6: o << "    Z.a |= " << v << "; Z.f = z80_szp(Z.a);\n"; return true;
        default: o << "    " << alu[y] << "(" << v << ");\n"; return true;
        }
        switch (y) {
        case 0: o << "    Z.a = (uint8_t)(Z.a + " << v << ");\n"; break;
        case 1: o << "    Z.a = (uint8_t)(Z.a + " << v << " + (Z.f & 1));\n"; break;
        case 2: o << "    Z.a = (uint8_t)(Z.a - " << v << ");\n"; break;
        case 3: o << "    Z.a = (uint8_t)(Z.a - " << v << " - (Z.f & 1));\n"; break;
        case 4: o << "    Z.a &= " << v << ";\n"; break;
        case 5: o << "    Z.a ^= " << v << ";\n"; break;
        case 6: o << "    Z.a |= " << v << ";\n"; break;
        default: o << "    /* CP: flags unused */\n"; break;
        }
        return true;
    }
    if (x == 0) switch (z) {
    case 0:
        if (y == 0) return true;
        if (y == 1) {
            o << "    { uint16_t t_ = (uint16_t)((Z.a << 8) | Z.f); Z.a = (uint8_t)(Z.af2 >> 8); Z.f = (uint8_t)Z.af2; Z.af2 = t_; }\n";
            return true;
        }
        return false;
    case 1:
        if (!q) { o << "    " << pair(p, d) << " = " << hex(d.immediate) << ";\n"; return true; }
        {
            const std::string hl = pair(2, d), rr = pair(p, d);
            const uint8_t need = in.def & in.live_out;
            o << wz_line(hl + " + 1");
            if (!need) o << "    " << hl << " = (uint16_t)(" << hl << " + " << rr << ");\n";
            else if (!(need & ~FC)) /* only the carry is read */
                o << "    { uint32_t v_ = (uint32_t)" << hl << " + " << rr << "; Z.f = (uint8_t)((Z.f & ~1) | (v_ >> 16)); " << hl << " = (uint16_t)v_; }\n";
            else
                o << "    { uint32_t a_ = " << hl << ", b_ = " << rr << ", v_ = a_ + b_; Z.f = (uint8_t)((Z.f & 0xc4) | ((v_ >> 8) & 0x28)"
                     " | (((a_ ^ b_ ^ v_) >> 8) & 0x10) | (v_ >> 16)); " << hl << " = (uint16_t)v_; }\n";
        }
        return true;
    case 2: {
        const uint16_t nn = d.immediate;
        if (p < 2) {
            const std::string a = p ? "Z.de" : "Z.bc";
            if (q) o << wz_line(a + " + 1") << "    Z.a = sg_rd(" << a << ");\n";
            else o << wz_line("(Z.a << 8) | ((" + std::string(p ? "Z.e" : "Z.c") + " + 1) & 0xff)") << "    sg_wr(" << a << ", Z.a);\n";
        } else if (p == 2) {
            const uint16_t n1 = static_cast<uint16_t>(nn + 1);
            o << wz_line(hex(static_cast<uint16_t>(nn + 1)));
            if (!q) o << "    " << p_.mem_write(nn, "(uint8_t)" + pair(2, d)) << " " << p_.mem_write(n1, "(uint8_t)(" + pair(2, d) + " >> 8)") << "\n";
            else o << "    " << pair(2, d) << " = (uint16_t)(" << p_.mem_read(nn) << " | (" << p_.mem_read(n1) << " << 8));\n";
        } else {
            if (!q) o << wz_line("(Z.a << 8) | ((" + hex(nn) + " + 1) & 0xff)") << "    " << p_.mem_write(nn, "Z.a") << "\n";
            else o << wz_line(hex(static_cast<uint16_t>(nn + 1))) << "    Z.a = " << p_.mem_read(nn) << ";\n";
        }
        return true;
    }
    case 3: o << "    " << pair(p, d) << (q ? "--" : "++") << ";\n"; return true;
    case 4: case 5: {
        if (!ok(y, false)) return false;
        const bool dec = z == 5;
        const bool sz = flags && !(need & ~SZXY); /* only S/Z/X/Y read: inline */
        if (y == 6) {
            if (d.index) o << wz_line(addr_hl(d));
            o << "    { uint16_t a_ = " << addr_hl(d) << "; ";
            if (sz) o << "uint8_t v_ = (uint8_t)(sg_rd(a_) " << (dec ? "- 1" : "+ 1") << "); sg_wr(a_, v_); Z.f = (uint8_t)((Z.f & ~0xe8) | z80_sz(v_)); }\n";
            else if (flags) o << "sg_wr(a_, " << (dec ? "sg_dec" : "sg_inc") << "(sg_rd(a_))); }\n";
            else o << "sg_wr(a_, (uint8_t)(sg_rd(a_) " << (dec ? "- 1" : "+ 1") << ")); }\n";
        } else {
            const std::string r = reg8(y, d);
            if (sz) o << "    " << r << (dec ? "--" : "++") << "; Z.f = (uint8_t)((Z.f & ~0xe8) | z80_sz(" << r << "));\n";
            else if (flags) o << "    " << r << " = " << (dec ? "sg_dec(" : "sg_inc(") << r << ");\n";
            else o << "    " << r << (dec ? "--" : "++") << ";\n";
        }
        return true;
    }
    case 7:
        switch (y) {
        case 0: o << "    { uint8_t r_ = (uint8_t)((Z.a << 1) | (Z.a >> 7)); Z.a = r_;" << (flags ? " Z.f = (uint8_t)((Z.f & 0xc4) | (r_ & 0x29));" : "") << " }\n"; break;
        case 1: o << "    { uint8_t c_ = Z.a & 1, r_ = (uint8_t)((Z.a >> 1) | (c_ << 7)); Z.a = r_;" << (flags ? " Z.f = (uint8_t)((Z.f & 0xc4) | (r_ & 0x28) | c_);" : "") << " }\n"; break;
        case 2: o << "    { " << (flags ? "uint8_t c_ = Z.a >> 7; " : "") << "uint8_t r_ = (uint8_t)((Z.a << 1) | (Z.f & 1)); Z.a = r_;" << (flags ? " Z.f = (uint8_t)((Z.f & 0xc4) | (r_ & 0x28) | c_);" : "") << " }\n"; break;
        case 3: o << "    { " << (flags ? "uint8_t c_ = Z.a & 1; " : "") << "uint8_t r_ = (uint8_t)((Z.a >> 1) | ((Z.f & 1) << 7)); Z.a = r_;" << (flags ? " Z.f = (uint8_t)((Z.f & 0xc4) | (r_ & 0x28) | c_);" : "") << " }\n"; break;
        case 4: o << "    sg_daa();\n"; break;
        case 5: o << "    Z.a = (uint8_t)~Z.a;" << (flags ? " Z.f = (uint8_t)((Z.f & 0xc5) | 0x12 | (Z.a & 0x28));" : "") << "\n"; break;
        case 6: if (flags) {
            const std::string q = d.index ? std::string("0") : std::string("Z.q");
            o << "    { uint8_t xy_ = " << q << " ? (Z.a & 0x28) : ((Z.f | Z.a) & 0x28);"
                 " Z.f = (uint8_t)((Z.f & 0xc4) | 0x01 | xy_); }\n";
        } break;
        default: if (flags) {
            const std::string q = d.index ? std::string("0") : std::string("Z.q");
            o << "    { unsigned c_ = Z.f & 1; uint8_t xy_ = " << q << " ? (Z.a & 0x28) : ((Z.f | Z.a) & 0x28);"
                 " Z.f = (uint8_t)((Z.f & 0xc4) | (c_ ? 0x10 : 0x01) | xy_); }\n";
        } break;
        }
        return true;
    case 6:
        if (!ok(y, false)) return false;
        if (y == 6) {
            if (d.index) o << wz_line(addr_hl(d));
            o << "    " << wr_stmt(addr_hl(d), hex(d.immediate & 255, 2)) << ";\n";
        } else o << "    " << reg8(y, d) << " = " << hex(d.immediate & 255, 2) << ";\n";
        return true;
    default: return false;
    }
    /* x == 3, sequential forms */
    switch (z) {
    case 1:
        if (!q) {
            if (p == 3) o << "    { uint16_t v_ = " << pop_expr() << "; Z.a = (uint8_t)(v_ >> 8); Z.f = (uint8_t)v_; }\n";
            else o << "    " << pair(p, d) << " = " << pop_expr() << ";\n";
            return true;
        }
        if (p == 1) {
            o << "    { uint16_t t_ = Z.bc; Z.bc = Z.bc2; Z.bc2 = t_; t_ = Z.de; Z.de = Z.de2; Z.de2 = t_;"
                 " t_ = Z.hl; Z.hl = Z.hl2; Z.hl2 = t_; }\n";
            return true;
        }
        if (p == 3) { o << "    Z.sp = " << pair(2, d) << ";\n"; return true; }
        return false;
    case 3:
        if (y == 2) {
            o << wz_line("(Z.a << 8) | ((" + hex(d.immediate & 255, 2) + " + 1) & 0xff)");
            if (opt_.port) o << "    sg_gen_port_out_const(" << hex(d.immediate & 255, 2) << ", Z.a);\n";
            else o << "    " << opt_.io_out << "(" << hex(d.immediate & 255, 2) << ", Z.a);\n";
            return true;
        }
        if (y == 3) {
            o << wz_line("((Z.a << 8) | " + hex(d.immediate & 255, 2) + ") + 1");
            if (opt_.port) o << "    Z.a = sg_gen_port_in_const(" << hex(d.immediate & 255, 2) << ");\n";
            else o << "    Z.a = " << opt_.io_in << "(" << hex(d.immediate & 255, 2) << ");\n";
            return true;
        }
        if (y == 5) { o << "    { uint16_t t_ = Z.de; Z.de = Z.hl; Z.hl = t_; }\n"; return true; }
        if (y == 4) {
            const std::string hl = pair(2, d);
            o << "    { uint16_t t_ = sg_rd16(Z.sp); sg_wr16(Z.sp, " << hl << "); " << hl << " = t_;";
            if (track_wz_) o << " Z.wz = t_;";
            o << " }\n";
            return true;
        }
        if (y == 6) { o << "    Z.iff1 = Z.iff2 = 0; Z.ei_delay = 0;\n"; return true; }
        return false;
    case 5:
        if (q) return false;
        if (p == 3) o << "    " << push_stmt("(uint16_t)((Z.a << 8) | Z.f)") << ";\n";
        else o << "    " << push_stmt(pair(p, d)) << ";\n";
        return true;
    default: return false;
    }
}

/* A game polling a flag its interrupt handler sets: LD A,(nn) from RAM, then
 * OR A / AND A / CP n / AND n, closed by JR/JP cc back (or by a JR cc out and
 * a JR back).  A lap only rewrites A and F from that byte, so while A still
 * agrees with it every lap before the next event is the same one: they are
 * spent at once (SG_IDLE).  Returns the C line for the back edge, or nothing.
 * An interrupt taken inside the lap may have changed the byte after A was
 * loaded, hence the comparison. */
std::string Emitter::poll_skip(const Ins& back) {
    const Ins* load = find(back.target_dest.loc);
    if (!load || load->addr != back.target) return "";
    /* BIT n,(HL) or CP (HL), or their (IX/IY+d) forms, then JR/JP Z or NZ back onto it: the test is one
     * instruction.  The byte may be any address at run time, so the laps are spent only while it is RAM and still
     * agrees with the flag. */
    const bool bit = load->d.group == 1 && (load->d.opcode >> 6) == 1 && (load->d.index || (load->d.opcode & 7) == 6);
    const bool compare = load->d.group == 0 && load->d.opcode == 0xbe;
    if (bit || compare) {
        const unsigned op = back.d.opcode, cc = back.d.group ? 8u
            : (op >> 6) == 0 ? ((op >> 3) & 7) - 4 : (op >> 3) & 7;
        if (back.flow != Flow::JumpCond || cc > 1 || load->next() != back.addr || !p_.polled_ram(0xc000)) return "";
        const std::string at = !load->d.index ? std::string("Z.hl")
            : "(uint16_t)(Z." + std::string(load->d.index == 1 ? "ix" : "iy") + " + " +
              std::to_string(int(int8_t(load->d.displacement))) + ")";
        stats_->idle++;
        if (opt_.port) return "";
        const std::string zero = bit
            ? "!(sg_rd(" + at + ") & " + hex(1u << ((load->d.opcode >> 3) & 7), 2) + ")"
            : "(sg_rd(" + at + ") == Z.a)";
        return "    if (" + at + " >= 0xc000u && " + zero + " == !!(Z.f & F_Z)) SG_IDLE(" +
               std::to_string(load->cycles + back.taken) + ", " +
               std::to_string(load->d.refresh + back.d.refresh) + ");\n";
    }
    if (load->d.group != 0 || load->d.opcode != 0x3a ||
        !p_.polled_ram(load->d.immediate)) return "";
    const Ins* test = find(load->next_dest.loc);
    if (!test || test->addr != load->next() || test->d.group != 0) return "";
    std::string value = "sg_rd(" + hex(load->d.immediate) + ")";
    const unsigned op = test->d.opcode;
    if (op == 0xe6) value = "(" + value + " & " + hex(test->d.immediate & 255, 2) + ")";
    else if (op != 0xb7 && op != 0xa7 && op != 0xfe) return "";
    const Ins* branch = find(test->next_dest.loc);
    if (!branch || branch->addr != test->next() || branch->flow == Flow::Djnz) return "";
    unsigned cycles = load->cycles + test->cycles;
    unsigned refresh = load->d.refresh + test->d.refresh + back.d.refresh;
    if (back.flow == Flow::JumpCond && branch->loc == back.loc) cycles += back.taken;
    else if (back.flow == Flow::Jump && branch->flow == Flow::JumpCond && branch->next() == back.addr &&
             branch->next_dest.loc == back.loc) {
        cycles += branch->cycles + back.cycles;
        refresh += branch->d.refresh;
    } else return "";
    stats_->idle++;
    if (opt_.port)
        return "    if (Z.a == " + value + ") { if (sg_gen_line_wait(" + hex(back.target) + ")) return; }\n";
    return "    if (Z.a == " + value + ") SG_IDLE(" + std::to_string(cycles) + ", " + std::to_string(refresh) + ");\n";
}

void Emitter::emit_ins(std::ostringstream& o, Ins& in, const Ins* following) {
    const z80_decoded_t& d = in.d;
    const uint16_t next = in.next();
    cur_hits_ = in.hits; /* helper-inlining decision for this instruction */
    if (in.label) {
        flush(o);
        o << lab(in.loc) << ":\n";
        if (in.loop_head && !opt_.precise && !opt_.sync_each_instruction && !opt_.port) o << "    SYNC(" << hex(in.addr) << ");\n";
    }
    if (in.sync_before && !opt_.sync_each_instruction && !opt_.port && !(in.label && in.loop_head)) { flush(o); o << "    BSYNC(" << hex(in.addr) << ");\n"; }
    if ((opt_.precise || opt_.sync_each_instruction) && !opt_.port) { flush(o); o << "    SYNC(" << hex(in.addr) << ");\n"; }
    const bool flags = (in.def & in.live_out) != 0;
    if (in.timed) { flush(o); rflush(o); }
    auto native_or_generic = [&]() {
        if (emit_native(o, in, flags)) { pend_rf_ += d.refresh; stats_->native++; emit_q(o, d); emit_li0(o); }
        else emit_generic(o, in); /* adds its own refresh */
        pend_cy_ += in.cycles;
    };
    switch (in.flow) {
    case Flow::Seq:
        native_or_generic();
        break;
    case Flow::Dynamic:
        flush(o);
        rflush(o);
        o << "    { unsigned cy_ = sg_ram_op(" << hex(in.addr) << "); if (Z.fault) return; CY(cy_); return; }\n";
        stats_->native++;
        return;
    case Flow::Bad:
        flush(o);
        rflush(o);
        o << "    Z.pc = " << hex(in.addr) << "; return;\n";
        return;
    case Flow::Jump:
        if (in.target == in.addr && in.loop_head) {
            /* JR $ / JP $, a game waiting for its interrupt: the loops
             * that run before the next event, all but the last at once
             * (SG_IDLE, sg_gen.h); the last and the label's SYNC as when
             * spinning */
            flush(o);
            if (track_q_) o << "    Z.q = 0;\n";
        emit_li0(o);
            if (track_wz_) o << "    Z.wz = " << hex(in.target) << ";\n";
            if (opt_.port) {
                o << "    if (sg_gen_port_wait(" << hex(in.addr) << ")) return;\n";
            } else {
                o << "    SG_IDLE(" << unsigned(in.cycles) << ", " << unsigned(d.refresh) << ");\n";
                stats_->idle++;
            }
        }
        pend_cy_ += in.cycles; pend_rf_ += d.refresh;
        flush(o);
        if (track_q_) o << "    Z.q = 0;\n";
        emit_li0(o);
        if (!(in.target == in.addr && in.loop_head) && track_wz_) o << "    Z.wz = " << hex(in.target) << ";\n";
        if (in.port_spin) o << "    { static unsigned spin_; " << port_spin(in.target) << " }\n";
        o << poll_skip(in);
        transfer(o, in, in.target, in.target_dest);
        return;
    case Flow::JumpCond: case Flow::Djnz: {
        const bool jpcc = in.flow == Flow::JumpCond && d.group == 0 && (d.opcode >> 6) == 3 && (d.opcode & 7) == 2;
        pend_rf_ += d.refresh;
        flush(o);
        if (track_q_) o << "    Z.q = 0;\n";
        emit_li0(o);
        if (jpcc && track_wz_) o << "    Z.wz = " << hex(in.target) << ";\n";
        if (in.port_spin) o << "    { static unsigned spin_;\n";
        if (in.flow == Flow::Djnz) o << "    if (--Z.b) {\n";
        else o << "    if (" << cond_expr(in.d.group == 0 && (d.opcode >> 6) == 0 ? ((d.opcode >> 3) & 7) - 4 : (d.opcode >> 3) & 7) << ") {\n";
        if (!jpcc && track_wz_) o << "        Z.wz = " << hex(in.target) << ";\n";
        if (!opt_.port) o << "    CY(" << in.taken << ");\n";
        if (opt_.port && in.port_wait)
            o << "        if (sg_gen_line_wait(" << hex(in.target) << ")) return;\n";
        if (in.port_spin) o << "        " << port_spin(in.target) << "\n";
        if (in.delay_cycles)
            o << "        if (sg_gen_port_delay(" << in.delay_cycles << "u, " << hex(in.target) << ")) return;\n";
        o << poll_skip(in);
        transfer(o, in, in.target, in.target_dest);
        o << "    }\n";
        if (in.port_spin) o << "    spin_ = 0; }\n"; /* the loop ended */
        pend_cy_ += in.cycles;
        break;
    }
    case Flow::Call: case Flow::CallCond: {
        pend_rf_ += d.refresh;
        flush(o);
        if (track_q_) o << "    Z.q = 0;\n";
        emit_li0(o);
        const Ins* t = find(in.target_dest.loc);
        if (!opt_.precise && in.flow == Flow::Call && p_.direct_call(in.target) >= 0) {
            /* a BIOS routine: what the interpreter would do through the stub (CALL, OUT (id),A, RET)
             * without the stack and the dispatch; the interrupt window between those three
             * instructions goes, so not in precise builds */
            if (!opt_.port) o << "    CY(" << in.taken << "); ";
            o << opt_.io_out << "(" << p_.direct_call(in.target) << ", Z.a)";
            if (!opt_.port) o << "; ADV(" << (21 + 2 * p_.m1_wait()) << ", 2)";
            o << ";\n";
            if (track_wz_) o << "    Z.wz = " << hex(next) << ";\n";
            break;
        }
        if (track_wz_) o << "    Z.wz = " << hex(in.target) << ";\n";
        if (in.flow == Flow::CallCond) o << "    if (" << cond_expr((d.opcode >> 3) & 7) << ") {\n";
        if (!opt_.port) o << "    CY(" << in.taken << "); ";
        o << push_stmt(hex(next)) << "; Z.pc = " << hex(in.target) << ";\n";
        rflush(o);
        if (opt_.port && t) o << "    /* direct call to translated function */\n";
        if (t && in.target_dest.guard_slot >= 0)
            o << "    if (" << guard(in.target_dest) << ") " << region_name(t->region) << "(); else sg_exec();\n";
        else o << "    " << (t ? region_name(t->region) + "()" : std::string("sg_exec()")) << ";\n";
        if (opt_.defer_refresh) o << "    SG_R_FLUSH();\n";
        o << "    if (Z.pc != " << hex(next) << page_check(in) << " || SG_STOPPED()) return;\n";
        if (in.flow == Flow::CallCond) {
            if (!opt_.port) o << "    } else CY(" << in.cycles << ");\n";
            else o << "    }\n";
        }
        break;
    }
    case Flow::Ret:
        pend_cy_ += in.cycles; pend_rf_ += d.refresh;
        flush(o);
        rflush(o);
        if (track_q_) o << "    Z.q = 0;\n";
        emit_li0(o);
        if (opt_.port) o << "    /* direct return */ ";
        o << "    { uint16_t t_ = " << pop_expr() << "; Z.pc = t_;";
        if (track_wz_) o << " Z.wz = t_;";
        o << " return; }\n";
        return;
    case Flow::Reti:
        pend_cy_ += in.cycles; pend_rf_ += d.refresh;
        flush(o);
        rflush(o);
        if (track_q_) o << "    Z.q = 0;\n";
        emit_li0(o);
        if (opt_.port) o << "    /* direct return */ ";
        o << "    { uint16_t t_ = " << pop_expr() << "; Z.pc = t_;";
        if (track_wz_) o << " Z.wz = t_;";
        o << " Z.iff1 = Z.iff2; return; }\n";
        return;
    case Flow::RetCond:
        pend_rf_ += d.refresh;
        flush(o);
        if (track_q_) o << "    Z.q = 0;\n";
        emit_li0(o);
        o << "    if (" << cond_expr((d.opcode >> 3) & 7) << ") { ";
        if (!opt_.port) o << "CY(" << in.taken << "); ";
        if (opt_.defer_refresh) o << "SG_R_FLUSH(); ";
        o << "uint16_t t_ = " << pop_expr() << "; Z.pc = t_;";
        if (track_wz_) o << " Z.wz = t_;";
        o << " return; }\n";
        pend_cy_ += in.cycles;
        break;
    case Flow::JumpDyn:
        pend_cy_ += in.cycles; pend_rf_ += d.refresh;
        flush(o);
        rflush(o);
        if (track_q_) o << "    Z.q = 0;\n";
        emit_li0(o);
        o << "    Z.pc = " << pair(2, d) << "; return;\n";
        return;
    case Flow::Halt:
        pend_cy_ += in.cycles; pend_rf_ += d.refresh;
        flush(o);
        if (track_q_) o << "    Z.q = 0;\n";
        emit_li0(o);
        if (opt_.defer_refresh) o << "    SG_R_FLUSH();\n";
        o << "    Z.halted = 1; Z.pc = " << hex(next) << "; sg_halt(); if (sg_event(" << hex(next) << ")) return;\n";
        break;
    case Flow::Repeat: {
        /* label + SYNC above.  Fast builds run LDIR/LDDR/OTIR/OTDR as C loops
         * (their flags unread), still interruptible between iterations. */
        flush(o);
        const unsigned op = d.opcode, y = (op >> 3) & 7, z = op & 7;
        if (!opt_.precise && (z == 0 || z == 3)) {
            const char* step = (y & 1) ? "--" : "++";
            const unsigned xy = (static_cast<unsigned>(in.addr) >> 8) & 0x28u;
            const unsigned rw = d.refresh * p_.m1_wait();
            o << "    for (;;) {\n";
            if (track_q_) o << "        Z.q = 1;\n";
            emit_li0(o);
            if (z == 0) { /* LDI flags every iteration; interrupted repeat: PC.13/11 in X/Y */
                o << "        uint8_t v_ = " << rd_expr("Z.hl") << "; " << wr_stmt("Z.de", "v_") << "; Z.hl" << step << "; Z.de" << step << "; Z.bc--;\n"
                  << "        { uint8_t n_ = (uint8_t)(Z.a + v_); Z.f = (uint8_t)((Z.f & 0xc1) | (n_ & 0x08) | ((n_ & 0x02) << 4)); }\n"
                  << "        if (!Z.bc) { ";
                if (!opt_.port) o << "ADV(" << (16u + rw) << ", " << unsigned(d.refresh) << "); ";
                o << "break; }\n"
                  << "        Z.f = (uint8_t)(((Z.f | 0x04) & (uint8_t)~0x28) | " << hex(xy) << ");\n";
                if (track_wz_) o << "        Z.wz = " << hex(static_cast<uint16_t>(in.addr + 1)) << ";\n";
            } else { /* OUTI flags every iteration; interrupted repeat: Banks' H/P/V fix */
                o << "        uint8_t v_ = " << rd_expr("Z.hl") << "; Z.b--; Z.hl" << step << ";";
                if (track_wz_) o << " Z.wz = (uint16_t)(Z.bc " << (y & 1 ? "- 1" : "+ 1") << ");";
                o << " " << opt_.io_out << "(Z.c, v_);\n"
                  << "        { unsigned s_ = v_ + Z.l; Z.f = (uint8_t)(z80_sz(Z.b) | (v_ & 0x80 ? 2 : 0) | (s_ > 255 ? 0x11 : 0) | z80_parity((s_ & 7) ^ Z.b)); }\n"
                  << "        if (!Z.b) { ";
                if (!opt_.port) o << "ADV(" << (16u + rw) << ", " << unsigned(d.refresh) << "); ";
                o << "break; }\n"
                  << "        { uint8_t pf_ = Z.f & 4;\n"
                  << "          if (Z.f & 1) {\n"
                  << "            if (v_ & 0x80) { if (z80_parity((uint8_t)((Z.b - 1) & 7))) pf_ ^= 4; pf_ ^= 4; Z.f = (uint8_t)((Z.f & (uint8_t)~0x10) | ((Z.b & 0x0f) == 0 ? 0x10 : 0)); }\n"
                  << "            else { if (z80_parity((uint8_t)((Z.b + 1) & 7))) pf_ ^= 4; pf_ ^= 4; Z.f = (uint8_t)((Z.f & (uint8_t)~0x10) | ((Z.b & 0x0f) == 0x0f ? 0x10 : 0)); }\n"
                  << "          } else { if (z80_parity((uint8_t)(Z.b & 7))) pf_ ^= 4; pf_ ^= 4; }\n"
                  << "          Z.f = (uint8_t)((Z.f & (uint8_t)~(uint8_t)(0x28 | 0x04)) | " << hex(xy) << " | pf_); }\n";
            }
            if (!opt_.port)
                o << "        ADV(" << (21u + rw) << ", " << unsigned(d.refresh) << ");\n"
                  << "        SYNC(" << hex(in.addr) << ");\n";
            o << "    }\n";
            if (!opt_.port) o << "    SYNC(" << hex(in.next()) << ");\n";
            stats_->native++;
            break;
        }
        rflush(o);
        o << "    Z.pc = " << hex(in.addr) << ";\n";
        if (opt_.port) o << "    { static const z80_decoded_t d_ = " << decoded(d) << "; (void)sg_op(&d_); }\n";
        else o << "    { static const z80_decoded_t d_ = " << decoded(d) << "; CY(sg_op(&d_)); }\n";
        o << "    if (Z.pc == " << hex(in.addr) << ") goto " << lab(in.loc) << ";\n";
        stats_->generic++;
        break;
    }
    case Flow::Ei: {
        if (opt_.port) {
            if (track_q_) o << "    Z.q = 0;\n";
        emit_li0(o);
            o << "    Z.iff1 = Z.iff2 = 1; Z.ei_delay = 0;\n";
            if (!following || following->loc != in.next_dest.loc || in.next_dest.guard_slot >= 0) {
                transfer(o, in, next, in.next_dest);
            }
            return;
        }
        /* The next instruction runs in the interpreter, which ends the EI
         * delay and forces a sync; the generated code resumes after it. */
        pend_cy_ += in.cycles; pend_rf_ += d.refresh;
        flush(o);
        if (track_q_) o << "    Z.q = 0;\n";
        emit_li0(o);
        o << "    Z.iff1 = Z.iff2 = 1; Z.ei_delay = 1;\n";
        const Ins* n = in.next_dest.guard_slot < 0 ? find(in.next_dest.loc) : nullptr;
        if (!n) { rflush(o); o << "    Z.pc = " << hex(next) << "; return;\n"; return; }
        const uint16_t after = n->next();
        if (n->flow == Flow::Jump || n->flow == Flow::Ret || n->flow == Flow::Reti) {
            /* EI; JP/JR/RET/RETI: the delay ends with the transfer (the idle
             * loop EI / JP $-1 and the handler end EI / RETI) */
            o << "    SYNC(" << hex(next) << ");\n";
            pend_cy_ += n->cycles; pend_rf_ += n->d.refresh;
            flush(o);
            o << "    EI_DONE();\n";
            if (n->flow == Flow::Jump) {
                if (!opt_.precise) o << "    SYNC(" << hex(n->target) << ");\n";
                transfer(o, in, n->target, n->target_dest);
            } else {
                rflush(o);
                o << "    Z.pc = " << pop_expr() << ";" << (n->flow == Flow::Reti ? " Z.iff1 = Z.iff2;" : "") << " return;\n";
            }
            stats_->native++;
            return;
        }
        if (n->flow == Flow::Seq) {
            /* EI; N; ...: N inline, then the delay ends and a sync takes a
             * pending interrupt before the instruction after N (the usual
             * EI / NOP / DI window costs no interpreter step).  A sync right
             * after EI lets an NMI in before N (maskable IRQ still waits). */
            o << "    SYNC(" << hex(next) << ");\n";
            if (n->timed) { flush(o); rflush(o); }
            if (emit_native(o, *n, (n->def & n->live_out) != 0)) { pend_rf_ += n->d.refresh; stats_->native++; emit_q(o, n->d); emit_li0(o); }
            else emit_generic(o, *n);
            pend_cy_ += n->cycles;
            flush(o);
            o << "    EI_DONE();\n";
            if (!opt_.precise) o << "    SYNC(" << hex(after) << ");\n";
            transfer(o, in, after, n->next_dest);
            return;
        }
        o << "    Z.pc = " << hex(next) << "; if (!sg_step(" << hex(after) << ")) return;\n";
        o << "    SYNC(" << hex(after) << ");\n";
        transfer(o, in, after, n->next_dest);
        return;
    }
    }
    /* A store that may have moved the windows: the sync takes the dispatcher back if so. */
    if (in.stores && !opt_.precise && !opt_.port && in.flow == Flow::Seq && !in.remap) { flush(o); o << "    SYNC(" << hex(next) << ");\n"; }
    /* Fall through to the next instruction, inline or by transfer. */
    if (in.remap) { /* the mapper may have moved this code: back to the dispatcher */
        flush(o);
        rflush(o);
        o << "    Z.pc = " << hex(next) << "; return;\n";
        return;
    }
    if (!following || following->loc != in.next_dest.loc || in.next_dest.guard_slot >= 0) {
        flush(o);
        transfer(o, in, next, in.next_dest);
    }
}

void Emitter::emit_region(std::ostringstream& o, int r) {
    const auto& reg = regions_[static_cast<size_t>(r)];
    pend_cy_ = pend_rf_ = 0;
    std::vector<std::pair<Loc, unsigned>> bytes;
    for (Loc a : reg) bytes.emplace_back(a, ins_[a].d.length);
    o << "\nvoid " << region_name(r) << "(void) {\n";
    if (opt_.defer_refresh) o << "    uint8_t sg_rf_ = 0;\n";
    if (opt_.stack_guard) o << "    ENTER();\n";
    {
        std::vector<std::pair<Loc, unsigned>> guarded;
        guarded.reserve(bytes.size());
        for (const auto &b : bytes)
            guarded.emplace_back(b.first, p_.guarded_bytes(b.first, b.second));
        o << p_.region_guard(guarded);
    }
    if (!opt_.precise && !opt_.sync_each_instruction && !opt_.port) o << "    SYNC(Z.pc);\n";
    o << "    switch (Z.pc) {\n";
    for (Loc a : reg) if (ins_[a].sw_case) o << "    case " << hex(addr_of(a)) << ": goto " << lab(a) << ";\n";
    o << "    default: return;\n    }\n";
    std::ostringstream body;
    /* an instruction with no label after an exit is text GCC would throw
     * away: do not emit it (the next label always restarts a live path) */
    bool falls_in = true;
    for (size_t k = 0; k < reg.size(); k++) {
        Ins& in = ins_[reg[k]];
        const Ins* following = k + 1 < reg.size() ? &ins_[reg[k + 1]] : nullptr;
        if (!falls_in && !in.label) continue;
        /* an Ei/Ret/Jump... ends the straight line: the next one needs a label */
        emit_ins(body, in, following);
        /* Flow::Ei inlines the instruction after it in the faithful model;
         * the port keeps the following instruction on the normal path. */
        falls_in = in.falls() && (opt_.port || in.flow != Flow::Ei);
    }
    flush(body);
    o << body.str() << "}\n";
}

void Emitter::detect_port_waits() {
    if (!opt_.port) return;
    for (auto& [a, br] : ins_) {
        if (br.flow != Flow::JumpCond && br.flow != Flow::Djnz) continue;
        if (br.target_dest.loc == NOLOC || br.target_dest.loc >= br.loc) continue;
        const Ins* body = find(br.target_dest.loc);
        if (!body || body->region != br.region) continue;
        bool ok = false, loaded = false;
        const Ins* cur = body;
        for (int n = 0; n < 32; n++) {
            if (!cur) break;
            if (cur->loc == br.loc) { ok = true; break; }
            if (cur->flow != Flow::Seq || cur->stores || cur->remap) break;
            const unsigned op = cur->d.opcode, x = op >> 6, y = (op >> 3) & 7, z = op & 7;
            bool allowed = false;
            if (cur->d.group == 0 && x == 3 && z == 3 && y == 3) allowed = true; /* IN A,(n) */
            else if (cur->d.group == 0 && x == 3 && z == 6) allowed = true; /* ALU A,n (AND/OR/XOR/CP/ADD...) */
            else if (cur->d.group == 0 && (op == 0x2F || op == 0x37 || op == 0x3F || op == 0x07 || op == 0x0F ||
                                           op == 0x17 || op == 0x1F)) allowed = true; /* flag/rotate A */
            else if (cur->d.group == 0 && op == 0x3A && p_.polled_ram(cur->d.immediate)) allowed = loaded = true;
            /* a poll through HL: nothing in the body moves HL, so only an
             * interrupt ends the loop.  AND A / OR A only after a memory
             * load: on a status port the handler eats the flag first */
            else if (cur->d.group == 0 && (op == 0x7E || op == 0xA6 || op == 0xB6 || op == 0xBE))
                allowed = loaded = true;
            else if (cur->d.group == 1 && (op & 0xC7) == 0x46) allowed = true; /* BIT n,(HL) */
            else if (cur->d.group == 0 && loaded && (op == 0xA7 || op == 0xB7)) allowed = true;
            if (!allowed) break;
            cur = find(cur->next_dest.loc);
        }
        if (ok) {
            br.port_wait = true;
            stats_->port_waits++;
            char row[80];
            std::snprintf(row, sizeof row, "%04x -> %04x poll io/status", br.addr, br.target);
            stats_->port_wait_rows.emplace_back(row);
        }
    }
    /* Any other short loop may wait too (on a port, or on RAM an interrupt
     * writes): no cycles pass, so it has to reach the next event after a
     * while or it would spin forever.  Loops storing through a pointer are
     * copies and fills, not waits. */
    for (auto& [a, br] : ins_) {
        (void)a;
        if (br.port_wait || (br.flow != Flow::Jump && br.flow != Flow::JumpCond && br.flow != Flow::Djnz)) continue;
        if (br.target_dest.loc == NOLOC || br.target_dest.loc >= br.loc) continue;
        const Ins* cur = find(br.target_dest.loc);
        bool ok = false;
        for (int n = 0; cur && n < 64; n++) {
            if (cur->region != br.region) break;
            if (cur->loc == br.loc) { ok = true; break; }
            const unsigned op = cur->d.opcode;
            const bool fixed = (cur->d.group == 0 && (op == 0x22 || op == 0x32)) ||   /* LD (nn),HL / A */
                               (cur->d.group == 2 && (op & 0xCF) == 0x43);            /* LD (nn),rr */
            /* a call only pushes its return address: a loop may wait around one */
            const bool call = cur->flow == Flow::Call || cur->flow == Flow::CallCond;
            if (cur->writes && !fixed && !call) break;
            if (!call && cur->flow != Flow::Seq && cur->flow != Flow::JumpCond && cur->flow != Flow::Ei) break;
            cur = find(cur->next_dest.loc);
        }
        if (ok) br.port_spin = true;
    }
    /* A loop on registers only is a delay the game means: it lasts as long as
     * on the machine, without spinning's jumps to the next event. */
    for (auto& [a, br] : ins_) {
        (void)a;
        if (!br.port_spin || (br.flow != Flow::JumpCond && br.flow != Flow::Djnz)) continue;
        const Ins* cur = find(br.target_dest.loc);
        unsigned cycles = 0;
        for (int n = 0; cur && n < 64 && cur->loc != br.loc; n++) {
            if (cur->flow != Flow::Seq || !register_only(cur->d)) break;
            cycles += cur->cycles;
            cur = find(cur->next_dest.loc);
        }
        if (cur && cur->loc == br.loc) {
            br.delay_cycles = cycles + br.taken;
            br.port_spin = false;
        }
    }
    /* self-jump waits are already catalogued by the emitter */
    for (auto& [a, in] : ins_) {
        (void)a;
        if (in.flow == Flow::Jump && in.target == in.addr && in.loop_head) {
            stats_->port_waits++;
            char row[80];
            std::snprintf(row, sizeof row, "%04x -> %04x self-jmp", in.addr, in.target);
            stats_->port_wait_rows.emplace_back(row);
        }
    }
}

std::string Emitter::run(const std::vector<HotLoc>& hot, EmitStats& stats) {
    stats_ = &stats;
    p_.begin(hot);
    track_wz_ = p_.may_read_wz();
    track_q_ = p_.may_read_q();
    track_li_ = p_.may_interrupt_li();
    /* Only the instruction heads the profile holds are decoded. */
    auto add = [&](Loc a, uint32_t hits) {
        if (ins_.size() >= opt_.max_instructions || a == NOLOC || ins_.count(a)) return;
        Ins in;
        if (!decode(a, in)) return;
        in.covered = true;
        in.hits = hits;
        ins_[a] = in;
    };
    for (const HotLoc& h : hot) add(h.loc, h.hits);
    /* Sites this hot expand the memory and stack helpers inline (sg_gen.h):
     * the body is the helper's, the call itself is the cost on a Cortex-M0+;
     * within a factor of the hottest execution count, flash permitting. */
    hot_threshold_ = hot.empty() ? 0xffffffffu :
        std::max_element(hot.begin(), hot.end(), [](const HotLoc& a, const HotLoc& b) { return a.hits < b.hits; })->hits / 64 + 1;
    stats.covered = ins_.size();
    stats.compiled = ins_.size();
    stats.speculative = 0;
    stats.locations.clear();
    for (const auto& [a, in] : ins_) stats.locations.push_back(static_cast<uint32_t>(a));
    plan();
    detect_port_waits();
    std::ostringstream o;
    o << p_.banner();
    if (opt_.port) o << "/* True port: direct C calls and returns, constant ports resolved, waits to events. */\n";
    /* noinline: regions call each other; inlining chains of them explodes
     * compile time and flash. */
    for (size_t r = 0; r < regions_.size(); r++)
        o << "void " << region_name(static_cast<int>(r)) << "(void) __attribute__((noinline));\n";
    for (size_t r = 0; r < regions_.size(); r++) emit_region(o, static_cast<int>(r));
    std::vector<Entry> entries;
    for (auto& [a, in] : ins_) if (in.sw_case) entries.push_back({in.loc, in.region});
    stats.regions = regions_.size();
    stats.entries = entries.size();
    o << p_.lookup(entries);
    return o.str();
}

} // namespace

std::string hex(unsigned v, int w) {
    std::ostringstream o;
    o << "0x" << std::hex << std::setw(w) << std::setfill('0') << v;
    return o.str();
}
std::string Platform::mem_read(uint16_t a) const { return "sg_rd(" + hex(a) + ")"; }
std::string Platform::mem_write(uint16_t a, const std::string& v) const { return "sg_wr(" + hex(a) + ", " + v + ");"; }

/* Open-addressing table over the entry keys: one multiply, usually one probe
 * and no RAM (the lookup used to keep a direct-mapped cache in front of a
 * binary search).  Twice as many slots as entries, a power of two. */
std::string hash_tables(const std::vector<Entry>& entries, bool wide, unsigned& bits,
                        const std::string& region_prefix) {
    std::ostringstream o;
    const char* key = wide ? "uint32_t" : "uint16_t";
    /* SG_ENTRY_ATTR (sg_gen.h): flash on the ESP8266, which reads it by
     * 32-bit words only, so not the SG-1000's 16-bit keys. */
    o << "\nstatic const " << key << " entry_pc[" << std::max<size_t>(entries.size(), 1) << "]"
      << (wide ? " SG_ENTRY_ATTR" : "") << " = {";
    for (size_t i = 0; i < entries.size(); i++)
        o << (i % 12 ? " " : "\n    ") << (wide ? hex(entries[i].loc, 6) : hex(static_cast<uint16_t>(entries[i].loc))) << ",";
    if (entries.empty()) o << "0";
    o << "\n};\nstatic const sg_fn entry_fn[" << std::max<size_t>(entries.size(), 1) << "] SG_ENTRY_ATTR = {";
    for (size_t i = 0; i < entries.size(); i++) o << (i % 8 ? " " : "\n    ") << "r_" << entries[i].region << ",";
    if (entries.empty()) o << "0";
    bits = 4;
    while ((size_t(1) << bits) < entries.size() * 2) bits++;
    const size_t slots = size_t(1) << bits;
    std::vector<uint32_t> slot(slots, 0xffffffffu);
    for (size_t i = 0; i < entries.size(); i++) {
        const uint32_t k = wide ? entries[i].loc : static_cast<uint16_t>(entries[i].loc);
        size_t h = (static_cast<uint32_t>(k * 0x9e3779b1u)) >> (32 - bits);
        while (slot[h] != 0xffffffffu) h = (h + 1) & (slots - 1);
        slot[h] = static_cast<uint32_t>(i);
    }
    /* 16 bits hold the entry index until a large cartridge has more of them */
    if (entries.size() >= 0xffffu)
        o << "\n};\ntypedef uint32_t sg_slot_t;\n";
    else
        o << "\n};\n#if defined(ESP8266)\ntypedef uint32_t sg_slot_t; /* flash is read by words */\n#else\ntypedef uint16_t sg_slot_t;\n#endif\n";
    o << "static const sg_slot_t entry_slot[" << slots << "] SG_ENTRY_ATTR = {";
    for (size_t i = 0; i < slots; i++) o << (i % 12 ? " " : "\n    ") << (slot[i] == 0xffffffffu ? std::string("(sg_slot_t)~0u") : std::to_string(slot[i])) << ",";
    o << "\n};\n";
    return o.str();
}

std::string translate(Platform& platform, const std::vector<HotLoc>& hot, const Options& options, EmitStats& stats) {
    Emitter e(platform, options);
    return e.run(hot, stats);
}

} // namespace m0boy::z80tr
