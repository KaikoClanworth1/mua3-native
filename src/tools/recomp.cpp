// recomp: ahead-of-time recompiler for the guest's AArch64 code.
//
//   recomp <module.bin> <load base> <text size> <out dir> [--profile pcs.txt] [--coverage 0.95] [--max-funcs N]
//
// <module.bin> is a flat module image from nsodump (text at offset 0). Function entries come from BL targets, the
// module's relative relocations that point into text (vtables, function pointers) and its function symbols. Each
// basic block is translated with dynarmic's A64 frontend and the IR is emitted as C++ against recomp::State (see
// src/core/cpu/recomp/recomp_rt.h). Blocks using IR opcodes the emitter does not know exit to the JIT.
//
// With --profile (lines "<pc hex> <count>", written by MUA3_RECOMP_PROFILE), only the hottest functions covering
// the given fraction of samples are emitted.
#include <algorithm>
#include <chrono>
#include <stdexcept>
#include <fmt/format.h>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "core/ips.h"
#include "core/main_code_patches.h"

#include <dynarmic/frontend/A64/a64_location_descriptor.h>
#include <dynarmic/frontend/A64/translate/a64_translate.h>
#include <dynarmic/interface/A64/config.h>
#include <dynarmic/common/fp/fpcr.h>
#include <dynarmic/ir/acc_type.h>
#include <dynarmic/ir/basic_block.h>
#include <dynarmic/ir/microinstruction.h>
#include <dynarmic/ir/opcodes.h>
#include <dynarmic/ir/opt/passes.h>
#include <dynarmic/ir/terminal.h>

// Garbage in text (literal pools after noreturn calls) can trip dynarmic's asserts: turn them into exceptions so the
// block is just marked unsupported. Defining this here keeps mcl's terminating version out of the link.
namespace mcl::detail {
[[noreturn]] void assert_terminate_impl(const char* expr_str, fmt::string_view, fmt::format_args) {
    throw std::runtime_error(expr_str);
}
} // namespace mcl::detail

using namespace Dynarmic;
using Op = IR::Opcode;
using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

namespace {

struct Module {
    std::vector<u8> image;
    u64 base, text_end;
};
std::vector<Module> g_mods;
// module being scanned by FindEntries
std::vector<u8> g_image;
u64 g_base = 0, g_text_end = 0;

const Module* ModOf(u64 a) {
    for (const auto& m : g_mods)
        if (a >= m.base && a < m.text_end)
            return &m;
    return nullptr;
}
bool InText(u64 a) { return (a & 3) == 0 && ModOf(a); }
u32 Word(u64 a) {
    const Module* m = ModOf(a);
    u32 w;
    std::memcpy(&w, m->image.data() + (a - m->base), 4);
    // main's frame-rate patches (the runtime applies the same words before any code runs)
    if (m->base == mua3patches::kMainLoadBase)
        for (const auto& p : mua3patches::kCodePatches)
            if (a - m->base == p.site && w == p.original)
                return p.Ldr();
    return w;
}
template <typename T>
T ImgRead(u64 off) {
    T v{};
    if (off + sizeof(T) <= g_image.size())
        std::memcpy(&v, g_image.data() + off, sizeof(T));
    return v;
}

IR::Block TranslateAt(u64 pc) {
    A64::TranslationOptions opt;
    opt.define_unpredictable_behaviour = true;
    opt.wall_clock_cntpct = true;
    opt.hook_hint_instructions = false;
    IR::Block b = A64::Translate(A64::LocationDescriptor{pc, FP::FPCR{0}},
                                 [](u64 a) -> std::optional<u32> {
                                     if (!InText(a))
                                         return std::nullopt;
                                     return Word(a);
                                 },
                                 opt);
    A64::UserConfig conf{};
    conf.dczid_el0 = 4;
    Optimization::A64CallbackConfigPass(b, conf);
    Optimization::A64GetSetElimination(b);
    Optimization::DeadCodeElimination(b);
    Optimization::ConstantPropagation(b);
    Optimization::DeadCodeElimination(b);
    Optimization::IdentityRemovalPass(b);
    return b;
}

u64 PcOf(const IR::LocationDescriptor& l) { return A64::LocationDescriptor{l}.PC(); }

// ---------------------------------------------------------------- block analysis
struct BlockInfo {
    u64 end = 0;
    std::vector<u64> succ;     // static successors inside the function (incl. call return points)
    std::vector<u64> calls;    // BL targets
    bool supported = true;
    u64 ret = 0;               // call blocks: the return point
    u64 svc_next = 0;          // blocks with an SVC: where the thread continues (a thread halted in the SVC resumes there)
    bool untranslatable = false; // dynarmic cannot decode the first instruction: the block raises the guest exception
    bool switch_like = false;    // ends in an unresolved register branch fed by an indexed table load (a switch)
    bool tail_call = false;      // ends in a register branch that is certainly a call (PLT stub, after an epilogue)
    u64 plt_target = 0;          // PLT stub: the function its GOT slot imports (checked against the loaded pointer)
    std::vector<std::string> unsupported_ops;
};

// Addresses outside text that code materialises with ADRP + ADD / ADR (rodata objects, jump tables): the next one
// after a jump table bounds a table whose entry count the scan cannot find (see JumpTableTargets).
std::set<u64> g_data_refs;
std::vector<std::pair<u64, u64>> g_ref_sites; // (instruction, referenced address outside text)
size_t g_jt_unbounded = 0; // jump tables read up to the next referenced address (no bound check recognised)

// Switch statements compiled to a jump table ending a block:
//   [adrp xB, page; add xB, xB, #lo] ... cmp wI/xI, #N; b.hi default ... ldrsw xT, [xB, xI, lsl #2];
//   add xT, xT, xB (or xB, xT); br xT
// The table holds N+1 signed 32-bit offsets from its base. Returns the targets (empty if the pattern is not found).
// When the base is found but not the bound (the check is on a copy of the index made long before, the index comes
// from the stack, the check sits in another block), the table is read up to the next address the code references,
// while its entries give plausible code addresses: extra targets cost only code, a missing one stops the game.
std::vector<u64> JumpTableTargets(u64 br) {
    std::vector<u64> out;
    const u32 w_br = Word(br);
    if ((w_br & 0xFFFFFC1Fu) != 0xD61F0000u)
        return out;
    const u32 t = (w_br >> 5) & 31;
    // ADD xT, xT, xB (shifted register, LSL #0) a few instructions before the BR (others may sit in between, e.g.
    // "mov w8, #1"), then LDRSW xT, [xB, xI, LSL #2] shortly before that.
    auto writes = [](u32 w, u32 r) { return (w & 31) == r && (w & 0x9F000000u) != 0x14000000u; }; // rough: Rd field
    u64 add_at = 0;
    for (u64 a = br - 4; a + 4 * 24 > br && InText(a); a -= 4) {
        const u32 w = Word(a);
        if ((w & 0xFFE0FC00u) == 0x8B000000u && (w & 31) == t) {
            add_at = a;
            break;
        }
        if (writes(w, t))
            return out;
    }
    if (!add_at)
        return out;
    const u32 w_add = Word(add_at);
    const u32 an = (w_add >> 5) & 31, am = (w_add >> 16) & 31;
    // LDRSW Xl, [Xb, Xi, LSL #2] where Xl is one ADD operand and Xb the other (Xl may differ from the branch
    // register: "ldrsw x11, [x10, x9, lsl #2]; add x10, x11, x10; br x10")
    u64 ld_at = 0;
    for (u64 a = add_at - 4; a + 4 * 10 > add_at && InText(a); a -= 4) {
        const u32 w = Word(a);
        if ((w & 0xFFE0FC00u) == 0xB8A07800u) {
            const u32 rt = w & 31, rb = (w >> 5) & 31;
            if ((rt == an && rb == am) || (rt == am && rb == an)) {
                ld_at = a;
                break;
            }
        }
    }
    if (!ld_at)
        return out;
    const u32 w_ld = Word(ld_at);
    u32 base_reg = (w_ld >> 5) & 31;
    u32 idx_reg = (w_ld >> 16) & 31;
    // Walk back for the bound (CMP idx, #imm then B.HI / B.HS; the index may have been copied with MOV after the
    // check) and the base: ADRP + ADD of base_reg, or ADR. Loops keep the table base in a callee-saved register set
    // up long before, so the base search goes further back than the bound search.
    std::optional<u64> page, lo, adr;
    std::optional<u32> count, mask_count;
    for (u64 a = ld_at - 4; a + 4 * 600 > ld_at && InText(a); a -= 4) {
        const u32 w = Word(a);
        const bool near = a + 4 * 32 > ld_at;
        if (near && !count) {
            // MOV Wd, Wm (ORR Wd, WZR, Wm) / MOV Xd, Xm into the index: follow the copy
            if ((w & 0x7FE0FFE0u) == 0x2A0003E0u && (w & 31) == idx_reg)
                idx_reg = (w >> 16) & 31;
            // a masked index: AND idx, x, #(2^k - 1) / UBFX idx, x, #lsb, #k. Only an upper limit (the switch may
            // also check a smaller bound on the source, "and w8, w1, #0xff; cmp w8, #6; b.hi; and x8, x1, #0xff"),
            // so the table is read like an unbounded one, at most 2^k entries; the bound search goes on with the
            // source register.
            else if ((w & 0x7F800000u) == 0x12000000u && (w & 31) == idx_reg) {
                const u32 sf = w >> 31, n = (w >> 22) & 1, immr = (w >> 16) & 63, imms = (w >> 10) & 63;
                if (immr == 0 && n == sf && imms < (sf ? 63u : 31u) && imms < 12 && !mask_count)
                    mask_count = 1u << (imms + 1);
                idx_reg = (w >> 5) & 31;
            } else if ((w & 0x7F800000u) == 0x53000000u && (w & 31) == idx_reg) {
                const u32 immr = (w >> 16) & 63, imms = (w >> 10) & 63;
                if (imms >= immr && imms - immr < 12 && !mask_count)
                    mask_count = 1u << (imms - immr + 1);
                idx_reg = (w >> 5) & 31;
            }
            // CMP Wn/Xn, #imm12 (SUBS with Rd = zr, no shift), then a B.HI or B.HS right after it
            else if ((w & 0x7FC0001Fu) == 0x7100001Fu && ((w >> 5) & 31) == idx_reg) {
                // the B.HI / B.HS may follow a few instructions later (stores and moves scheduled in between;
                // anything that sets flags or branches ends the search)
                const u32 n = (w >> 10) & 0xFFF;
                for (u64 b = a + 4; b <= a + 40 && InText(b); b += 4) {
                    const u32 next = Word(b);
                    if ((next & 0xFF00001Fu) == 0x54000008u) { // B.HI
                        count = n + 1;
                        break;
                    }
                    if ((next & 0xFF00001Fu) == 0x54000002u) { // B.HS
                        count = n;
                        break;
                    }
                    const bool sets_flags = (next & 0x1F000000u) == 0x11000000u ? (next >> 29) & 1 // add/sub imm
                                          : (next & 0x1F000000u) == 0x0B000000u ? (next >> 29) & 1 // add/sub reg
                                          : (next & 0x7F800000u) == 0x72000000u;                  // ands/tst imm
                    if (sets_flags || (next & 0x7C000000u) == 0x14000000u || (next & 0xFE000000u) == 0x54000000u ||
                        (next & 0xFE000000u) == 0xD6000000u)
                        break;
                }
            }
        }
        if (!lo && !adr && (w & 0xFFE0FFE0u) == 0xAA0003E0u && (w & 31) == base_reg)
            base_reg = (w >> 16) & 31; // MOV xB, xC: the base was built in xC
        else if (!lo && !adr && (w & 0xFFC00000u) == 0x91000000u && (w & 31) == base_reg && ((w >> 5) & 31) == base_reg)
            lo = (w >> 10) & 0xFFF; // ADD xB, xB, #imm12
        else if (lo && !page && (w & 0x9F000000u) == 0x90000000u && (w & 31) == base_reg) { // ADRP xB
            const int64_t imm = int64_t(int32_t((((w >> 5) & 0x7FFFF) << 2 | ((w >> 29) & 3)) << 11) >> 11);
            page = (a & ~0xFFFull) + u64(imm << 12);
        } else if (!lo && !adr && (w & 0x9F000000u) == 0x10000000u && (w & 31) == base_reg) { // ADR xB
            const int64_t imm = int64_t(int32_t((((w >> 5) & 0x7FFFF) << 2 | ((w >> 29) & 3)) << 11) >> 11);
            adr = a + u64(imm);
        }
        if (count && (adr || (page && lo)))
            break;
        if (!near && !count && (adr || (page && lo)))
            break; // base found, no bound near the load: read the table up to the next reference
    }
    if (!(adr || (page && lo)) || (count && (*count == 0 || *count > 4096)))
        return out;
    const u64 table = adr ? *adr : *page + *lo;
    const Module* m = ModOf(br);
    const bool bounded = count.has_value();
    if (!bounded) {
        // up to the next referenced address (another table or object), at most 1024 entries (or the mask's limit)
        const auto next = g_data_refs.upper_bound(table);
        u64 limit = next == g_data_refs.end() ? 1024 : std::min<u64>((*next - table) / 4, 1024);
        if (mask_count)
            limit = std::min<u64>(limit, *mask_count);
        count = u32(limit);
    }
    for (u32 k = 0; k < *count; k++) {
        const u64 at = table + u64(k) * 4;
        if (at < m->base || at + 4 > m->base + m->image.size())
            return bounded ? std::vector<u64>{} : out;
        int32_t off;
        std::memcpy(&off, m->image.data() + (at - m->base), 4);
        const u64 target = table + u64(int64_t(off));
        // a wrong base gives scattered garbage: real cases sit near their switch and start with code
        if (!InText(target) || (target & 3) || (target > br ? target - br : br - target) > (1u << 20) ||
            Word(target) == 0) {
            if (bounded)
                return {};
            break; // the end of an unbounded table
        }
        out.push_back(target);
    }
    if (!bounded) {
        if (out.size() < 2)
            return {};
        g_jt_unbounded++;
    }
    return out;
}
size_t g_jump_tables = 0, g_jump_targets = 0;
// Jump table targets: resume points of every function containing them, so a register branch from a function that
// does not hold the target (block lists are capped, entries split functions) still finds it through Dispatch.
std::unordered_set<u64> g_jt_targets;
std::unordered_set<u64> g_ext_targets; // jump targets outside the jumping function that are no entry
std::vector<u64> g_unresolved_br;      // register branches (not calls/returns) without a recognised jump table
// Dynamic linking, for PLT stubs: exported functions (name -> address; a name several modules export resolves to
// the lowest-loaded one, the order rtld searches) and GOT slots of imports (slot -> symbol, addend).
std::unordered_map<std::string, std::pair<u64, u64>> g_exports; // name -> (module base, address)
std::unordered_map<u64, std::pair<std::string, u64>> g_got;
size_t g_plt_bound = 0;
// "adrp x16, page; ldr x17, [x16, #off]; add x16, x16, #off; br x17": the imported function, or 0
u64 PltTarget(u64 br) {
    if (!InText(br - 12) || Word(br) != 0xD61F0220u)
        return 0;
    const u32 adrp = Word(br - 12), ldr = Word(br - 8), add = Word(br - 4);
    if ((adrp & 0x9F00001Fu) != 0x90000010u || (ldr & 0xFFC003FFu) != 0xF9400211u || (add & 0xFFC003FFu) != 0x91000210u)
        return 0;
    const int64_t imm = int64_t(int32_t((((adrp >> 5) & 0x7FFFF) << 2 | ((adrp >> 29) & 3)) << 11) >> 11);
    const u64 slot = ((br - 12) & ~0xFFFull) + u64(imm << 12) + ((ldr >> 10) & 0xFFF) * 8;
    const auto g = g_got.find(slot);
    if (g == g_got.end())
        return 0;
    // NVN entry points may get host implementations at run time (table overrides a direct call would skip)
    const auto e = g_exports.find(g->second.first);
    if (e == g_exports.end() || g->second.first.rfind("nvn", 0) == 0)
        return 0;
    const u64 t = e->second.second + g->second.second;
    return InText(t) ? t : 0;
}
std::set<u64> g_missing;             // --missing: pcs the runtime had to run on the JIT
bool g_sweep = false;                 // --sweep: entries for every code gap no scan reached
bool g_module = false;                // --module: a patch module (only the functions --ips changed, one file)
std::unordered_set<u64> g_extra_resume; // of those, block starts of recompiled functions

const std::unordered_set<std::string>& GenericOps() {
    static const std::unordered_set<std::string> ops = {
        "Pack2x32To1x64", "Pack2x64To1x128", "LeastSignificantWord", "LeastSignificantHalf", "LeastSignificantByte",
        "MostSignificantWord", "MostSignificantBit", "IsZero32", "IsZero64", "TestBit", "ConditionalSelect32",
        "ConditionalSelect64", "ConditionalSelectNZCV", "NZCVFromPackedFlags", "GetCFlagFromNZCV",
        "LogicalShiftLeft32", "LogicalShiftLeft64", "LogicalShiftRight32", "LogicalShiftRight64",
        "ArithmeticShiftRight32", "ArithmeticShiftRight64", "RotateRight32", "RotateRight64",
        "LogicalShiftLeftMasked32", "LogicalShiftLeftMasked64", "LogicalShiftRightMasked32",
        "LogicalShiftRightMasked64", "ArithmeticShiftRightMasked32", "ArithmeticShiftRightMasked64",
        "RotateRightMasked32", "RotateRightMasked64", "Add32", "Add64", "Sub32", "Sub64", "Mul32", "Mul64",
        "SignedMultiplyHigh64", "UnsignedMultiplyHigh64", "UnsignedDiv32", "UnsignedDiv64", "SignedDiv32",
        "SignedDiv64", "And32", "And64", "AndNot32", "AndNot64", "Eor32", "Eor64", "Or32", "Or64", "Not32", "Not64",
        "SignExtendByteToWord", "SignExtendHalfToWord", "SignExtendByteToLong", "SignExtendHalfToLong",
        "SignExtendWordToLong", "ZeroExtendByteToWord", "ZeroExtendHalfToWord", "ZeroExtendByteToLong",
        "ZeroExtendHalfToLong", "ZeroExtendWordToLong", "ZeroExtendLongToQuad", "ByteReverseWord",
        "ByteReverseHalf", "ByteReverseDual", "CountLeadingZeros32", "CountLeadingZeros64", "ExtractRegister32",
        "ExtractRegister64", "ReplicateBit32", "ReplicateBit64", "MaxSigned32", "MaxSigned64", "MaxUnsigned32",
        "MaxUnsigned64", "MinSigned32", "MinSigned64", "MinUnsigned32", "MinUnsigned64", "CRC32Castagnoli8",
        "CRC32Castagnoli16", "CRC32Castagnoli32", "CRC32Castagnoli64", "CRC32ISO8", "CRC32ISO16", "CRC32ISO32",
        "CRC32ISO64", "VectorGetElement8", "VectorGetElement16", "VectorGetElement32", "VectorGetElement64",
        "VectorSetElement8", "VectorSetElement16", "VectorSetElement32", "VectorSetElement64", "VectorZeroUpper",
        "ZeroVector", "VectorAnd", "VectorAndNot", "VectorOr", "VectorEor", "VectorNot", "VectorBroadcast8",
        "VectorBroadcast16", "VectorBroadcast32", "VectorBroadcast64", "VectorBroadcastLower8",
        "VectorBroadcastLower16", "VectorBroadcastLower32",
        "FPAbs32", "FPAbs64", "FPNeg32", "FPNeg64", "FPAdd32", "FPAdd64", "FPSub32", "FPSub64", "FPMul32",
        "FPMul64", "FPDiv32", "FPDiv64", "FPSqrt32", "FPSqrt64", "FPMulAdd32", "FPMulAdd64", "FPMulSub32",
        "FPMulSub64", "FPCompare32", "FPCompare64", "FPMax32", "FPMax64", "FPMin32", "FPMin64", "FPMaxNumeric32",
        "FPMaxNumeric64", "FPMinNumeric32", "FPMinNumeric64", "FPMulX32", "FPMulX64", "FPSingleToDouble",
        "FPDoubleToSingle", "FPFixedU16ToSingle", "FPFixedU16ToDouble", "FPFixedS16ToSingle", "FPFixedS16ToDouble",
        "FPFixedU32ToSingle", "FPFixedU32ToDouble", "FPFixedS32ToSingle", "FPFixedS32ToDouble",
        "FPFixedU64ToSingle", "FPFixedU64ToDouble", "FPFixedS64ToSingle", "FPFixedS64ToDouble",
        "FPVectorAbs32", "FPVectorAbs64", "FPVectorAdd32", "FPVectorAdd64", "FPVectorDiv32", "FPVectorDiv64",
        "FPVectorEqual32", "FPVectorEqual64", "FPVectorFromSignedFixed32", "FPVectorFromSignedFixed64",
        "FPVectorFromUnsignedFixed32", "FPVectorFromUnsignedFixed64", "FPVectorGreater32", "FPVectorGreater64",
        "FPVectorGreaterEqual32", "FPVectorGreaterEqual64", "FPVectorMax32", "FPVectorMax64",
        "FPVectorMaxNumeric32", "FPVectorMaxNumeric64", "FPVectorMin32", "FPVectorMin64", "FPVectorMinNumeric32",
        "FPVectorMinNumeric64", "FPVectorMul32", "FPVectorMul64", "FPVectorMulAdd32", "FPVectorMulAdd64",
        "FPVectorMulX32", "FPVectorMulX64", "FPVectorNeg32", "FPVectorNeg64", "FPVectorPairedAdd32",
        "FPVectorPairedAdd64", "FPVectorPairedAddLower32", "FPVectorPairedAddLower64", "FPVectorSqrt32",
        "FPVectorSqrt64", "FPVectorSub32", "FPVectorSub64", "VectorAdd16", "VectorAdd32", "VectorAdd64",
        "VectorAdd8", "VectorArithmeticShiftRight16", "VectorArithmeticShiftRight32",
        "VectorArithmeticShiftRight64", "VectorArithmeticShiftRight8", "VectorBroadcastElement16",
        "VectorBroadcastElement32", "VectorBroadcastElement64", "VectorBroadcastElement8",
        "VectorBroadcastElementLower16", "VectorBroadcastElementLower32", "VectorBroadcastElementLower8",
        "VectorEqual128", "VectorEqual16", "VectorEqual32", "VectorEqual64", "VectorEqual8", "VectorExtract",
        "VectorExtractLower", "VectorGreaterS16", "VectorGreaterS32", "VectorGreaterS64", "VectorGreaterS8",
        "VectorInterleaveLower16", "VectorInterleaveLower32", "VectorInterleaveLower64", "VectorInterleaveLower8",
        "VectorInterleaveUpper16", "VectorInterleaveUpper32", "VectorInterleaveUpper64", "VectorInterleaveUpper8",
        "VectorLogicalShiftLeft16", "VectorLogicalShiftLeft32", "VectorLogicalShiftLeft64",
        "VectorLogicalShiftLeft8", "VectorLogicalShiftRight16", "VectorLogicalShiftRight32",
        "VectorLogicalShiftRight64", "VectorLogicalShiftRight8", "VectorMaxS16", "VectorMaxS32", "VectorMaxS8",
        "VectorMaxU16", "VectorMaxU32", "VectorMaxU8", "VectorMinS16", "VectorMinS32", "VectorMinS8",
        "VectorMinU16", "VectorMinU32", "VectorMinU8", "VectorMultiply16", "VectorMultiply32", "VectorNarrow16",
        "VectorNarrow32", "VectorNarrow64", "VectorSignExtend16", "VectorSignExtend32", "VectorSignExtend8",
        "VectorSub16", "VectorSub32", "VectorSub64", "VectorSub8", "VectorZeroExtend16", "VectorZeroExtend32",
        "VectorZeroExtend64", "VectorZeroExtend8",
        "VectorTableLookup128", "VectorLogicalVShift8", "VectorLogicalVShift16", "VectorLogicalVShift32",
        "VectorLogicalVShift64", "VectorArithmeticVShift8", "VectorArithmeticVShift16", "VectorArithmeticVShift32",
        "VectorArithmeticVShift64", "VectorRotateWholeVectorRight",
        "SHA256Hash", "SHA256MessageSchedule0", "SHA256MessageSchedule1", "VectorMultiplySignedWiden16",
        "VectorMultiplySignedWiden32", "VectorMultiplySignedWiden8", "VectorPolynomialMultiplyLong64",
        "VectorPopulationCount", "VectorReduceAdd16", "VectorReduceAdd32", "VectorReduceAdd64", "VectorReduceAdd8",
        "VectorReverseElementsInHalfGroups8", "VectorReverseElementsInLongGroups16",
        "VectorReverseElementsInLongGroups32", "VectorReverseElementsInLongGroups8",
        "VectorReverseElementsInWordGroups16", "VectorReverseElementsInWordGroups8", "VectorTranspose16",
        "VectorTranspose32", "VectorTranspose64", "VectorTranspose8", "AESEncryptSingleRound",
        "AESDecryptSingleRound", "AESMixColumns", "AESInverseMixColumns",
    };
    return ops;
}

// Generic opcodes implemented as runtime functions taking the State (soft-float with FPCR): Name(s, args...).
const std::unordered_set<std::string>& StateOps() {
    static const std::unordered_set<std::string> ops = {
        "FPRoundInt32", "FPRoundInt64", "FPRecipEstimate32", "FPRecipEstimate64", "FPRSqrtEstimate32",
        "FPRSqrtEstimate64", "FPRecipStepFused32", "FPRecipStepFused64", "FPRSqrtStepFused32", "FPRSqrtStepFused64",
        "FPRecipExponent32", "FPRecipExponent64", "FPHalfToSingle", "FPHalfToDouble", "FPSingleToHalf",
        "FPVectorRecipEstimate32", "FPVectorRecipEstimate64", "FPVectorRSqrtEstimate32", "FPVectorRSqrtEstimate64",
        "FPVectorRecipStepFused32", "FPVectorRecipStepFused64", "FPVectorRSqrtStepFused32",
        "FPVectorRSqrtStepFused64", "FPVectorRoundInt32", "FPVectorRoundInt64", "FPVectorToSignedFixed32",
        "FPVectorToUnsignedFixed32", "FPVectorToSignedFixed64", "FPVectorToUnsignedFixed64",
        "NAME",
        "VectorSignedSaturatedAdd8",
        "VectorSignedSaturatedAdd16",
        "VectorSignedSaturatedAdd32",
        "VectorSignedSaturatedAdd64",
        "VectorSignedSaturatedSub8",
        "VectorSignedSaturatedSub16",
        "VectorSignedSaturatedSub32",
        "VectorSignedSaturatedSub64",
        "VectorUnsignedSaturatedAdd8",
        "VectorUnsignedSaturatedAdd16",
        "VectorUnsignedSaturatedAdd32",
        "VectorUnsignedSaturatedAdd64",
        "VectorUnsignedSaturatedSub8",
        "VectorUnsignedSaturatedSub16",
        "VectorUnsignedSaturatedSub32",
        "VectorUnsignedSaturatedSub64",
        "VectorSignedSaturatedAbs8",
        "VectorSignedSaturatedAbs16",
        "VectorSignedSaturatedAbs32",
        "VectorSignedSaturatedAbs64",
        "VectorSignedSaturatedNeg8",
        "VectorSignedSaturatedNeg16",
        "VectorSignedSaturatedNeg32",
        "VectorSignedSaturatedNeg64",
        "VectorSignedSaturatedNarrowToSigned16",
        "VectorSignedSaturatedNarrowToSigned32",
        "VectorSignedSaturatedNarrowToSigned64",
        "VectorSignedSaturatedNarrowToUnsigned16",
        "VectorSignedSaturatedNarrowToUnsigned32",
        "VectorSignedSaturatedNarrowToUnsigned64",
        "VectorUnsignedSaturatedNarrow16",
        "VectorUnsignedSaturatedNarrow32",
        "VectorUnsignedSaturatedNarrow64",
        "VectorSignedSaturatedDoublingMultiplyHigh16",
        "VectorSignedSaturatedDoublingMultiplyHigh32",
        "VectorSignedSaturatedDoublingMultiplyHighRounding16",
        "VectorSignedSaturatedDoublingMultiplyHighRounding32",
        "VectorSignedSaturatedShiftLeft8", "VectorSignedSaturatedShiftLeft16", "VectorSignedSaturatedShiftLeft32",
        "VectorSignedSaturatedShiftLeft64", "SignedSaturatedAdd8", "SignedSaturatedAdd16", "SignedSaturatedAdd32",
        "SignedSaturatedAdd64", "SignedSaturatedSub8", "SignedSaturatedSub16", "SignedSaturatedSub32",
        "SignedSaturatedSub64", "SignedSaturatedDoublingMultiplyReturnHigh16",
        "SignedSaturatedDoublingMultiplyReturnHigh32",
        "FPDoubleToHalf", "FPSingleToFixedS16", "FPSingleToFixedS32", "FPSingleToFixedS64", "FPSingleToFixedU16",
        "FPSingleToFixedU32", "FPSingleToFixedU64", "FPDoubleToFixedS16", "FPDoubleToFixedS32",
        "FPDoubleToFixedS64", "FPDoubleToFixedU16", "FPDoubleToFixedU32", "FPDoubleToFixedU64",
    };
    return ops;
}

// Opcodes the emitter handles itself (state access, memory, system).
bool IsSpecialSupported(Op o) {
    switch (o) {
    case Op::Void:
    case Op::Identity:
    case Op::A64SetCheckBit:
    case Op::A64GetCFlag:
    case Op::A64GetNZCVRaw:
    case Op::A64SetNZCVRaw:
    case Op::A64SetNZCV:
    case Op::A64GetW:
    case Op::A64GetX:
    case Op::A64GetS:
    case Op::A64GetD:
    case Op::A64GetQ:
    case Op::A64GetSP:
    case Op::A64GetFPCR:
    case Op::A64GetFPSR:
    case Op::A64SetW:
    case Op::A64SetX:
    case Op::A64SetS:
    case Op::A64SetD:
    case Op::A64SetQ:
    case Op::A64SetSP:
    case Op::A64SetFPSR:
    case Op::A64SetFPCR:
    case Op::A64SetPC:
    case Op::A64CallSupervisor:
    case Op::A64DataCacheOperationRaised:
    case Op::A64InstructionCacheOperationRaised:
    case Op::A64DataSynchronizationBarrier:
    case Op::A64DataMemoryBarrier:
    case Op::A64InstructionSynchronizationBarrier:
    case Op::A64GetCNTFRQ:
    case Op::A64GetCNTPCT:
    case Op::A64GetCTR:
    case Op::A64GetDCZID:
    case Op::A64GetTPIDR:
    case Op::A64GetTPIDRRO:
    case Op::A64SetTPIDR:
    case Op::PushRSB:
    case Op::A64ClearExclusive:
    case Op::A64ReadMemory8:
    case Op::A64ReadMemory16:
    case Op::A64ReadMemory32:
    case Op::A64ReadMemory64:
    case Op::A64ReadMemory128:
    case Op::A64ExclusiveReadMemory8:
    case Op::A64ExclusiveReadMemory16:
    case Op::A64ExclusiveReadMemory32:
    case Op::A64ExclusiveReadMemory64:
    case Op::A64ExclusiveReadMemory128:
    case Op::A64WriteMemory8:
    case Op::A64WriteMemory16:
    case Op::A64WriteMemory32:
    case Op::A64WriteMemory64:
    case Op::A64WriteMemory128:
    case Op::A64ExclusiveWriteMemory8:
    case Op::A64ExclusiveWriteMemory16:
    case Op::A64ExclusiveWriteMemory32:
    case Op::A64ExclusiveWriteMemory64:
    case Op::A64ExclusiveWriteMemory128:
    case Op::GetCarryFromOp:
    case Op::GetOverflowFromOp:
    case Op::GetNZCVFromOp:
        return true;
    case Op::VectorTable: // only 128-bit tables (TBL/TBX on Q registers); 64-bit lookups stay on the JIT
        return true;
    default:
        return false;
    }
}

bool IsAddSub(Op o) { return o == Op::Add32 || o == Op::Add64 || o == Op::Sub32 || o == Op::Sub64; }

struct BlockShape {
    bool has_push_rsb = false, has_svc = false;
    u64 ret_loc = 0;
    std::optional<u64> setpc_imm; // last SetPC, when its value is an immediate
};
BlockShape Shape(const IR::Block& b) {
    BlockShape sh;
    for (const auto& inst : b) {
        switch (inst.GetOpcode()) {
        case Op::PushRSB:
            sh.has_push_rsb = true;
            sh.ret_loc = PcOf(IR::LocationDescriptor{inst.GetArg(0).GetU64()});
            break;
        case Op::A64CallSupervisor:
            sh.has_svc = true;
            break;
        case Op::A64SetPC:
            if (inst.GetArg(0).IsImmediate())
                sh.setpc_imm = inst.GetArg(0).GetU64();
            else
                sh.setpc_imm.reset();
            break;
        default:
            break;
        }
    }
    return sh;
}

bool IsDynamic(const IR::Terminal& t) {
    return boost::get<IR::Term::PopRSBHint>(&t) || boost::get<IR::Term::FastDispatchHint>(&t) ||
           boost::get<IR::Term::ReturnToDispatch>(&t);
}

void CollectTargets(const IR::Terminal& t, const BlockShape& sh, bool is_call, BlockInfo& bi) {
    if (auto* l = boost::get<IR::Term::LinkBlock>(&t)) {
        (is_call ? bi.calls : bi.succ).push_back(PcOf(l->next));
    } else if (auto* l = boost::get<IR::Term::LinkBlockFast>(&t)) {
        (is_call ? bi.calls : bi.succ).push_back(PcOf(l->next));
    } else if (auto* i = boost::get<IR::Term::If>(&t)) {
        CollectTargets(i->then_, sh, is_call, bi);
        CollectTargets(i->else_, sh, is_call, bi);
    } else if (auto* c = boost::get<IR::Term::CheckBit>(&t)) {
        CollectTargets(c->then_, sh, is_call, bi);
        CollectTargets(c->else_, sh, is_call, bi);
    } else if (auto* h = boost::get<IR::Term::CheckHalt>(&t)) {
        CollectTargets(h->else_, sh, is_call, bi);
    } else if (IsDynamic(t) && sh.setpc_imm && !is_call) {
        bi.succ.push_back(*sh.setpc_imm);
    }
}

std::unordered_map<u64, BlockInfo> g_blocks;
size_t g_emit_failures = 0;

const BlockInfo& Analyze(u64 pc) {
    auto it = g_blocks.find(pc);
    if (it != g_blocks.end())
        return it->second;
    BlockInfo bi;
    std::optional<IR::Block> tb;
    try {
        tb.emplace(TranslateAt(pc));
    } catch (const std::exception&) {
        // An encoding the decoder rejects: like the hardware (and the JIT), executing it raises the guest's
        // undefined-instruction exception, which the generated code does by calling Undefined().
        bi.end = pc + 4;
        bi.untranslatable = true;
        return g_blocks.emplace(pc, std::move(bi)).first->second;
    }
    IR::Block& b = *tb;
    bi.end = PcOf(b.EndLocation());
    for (const auto& inst : b) {
        const Op o = inst.GetOpcode();
        if (IsSpecialSupported(o) || GenericOps().count(IR::GetNameOf(o)) || StateOps().count(IR::GetNameOf(o)))
            continue;
        bi.supported = false;
        bi.unsupported_ops.push_back(IR::GetNameOf(o));
    }
    const BlockShape sh = Shape(b);
    const bool is_call = sh.has_push_rsb && !sh.has_svc;
    const IR::Terminal term = b.GetTerminal();
    // An Interpret terminal (UDF #0 after no-return calls, unallocated encodings) is emitted as Undefined(); only an
    // Invalid terminal is unexpected.
    if (boost::get<IR::Term::Invalid>(&term)) {
        bi.supported = false;
        bi.unsupported_ops.push_back("(invalid terminal)");
    }
    CollectTargets(term, sh, is_call, bi);
    if (is_call)
    {
        bi.succ.push_back(sh.ret_loc);
        bi.ret = sh.ret_loc;
    }
    if (sh.has_svc && sh.setpc_imm)
        bi.svc_next = *sh.setpc_imm;
    // A register branch through a jump table: its targets are blocks of this function.
    if (!is_call && IsDynamic(term) && !sh.setpc_imm && bi.end >= pc + 4) {
        if (const auto targets = JumpTableTargets(bi.end - 4); !targets.empty()) {
            g_jump_tables++, g_jump_targets += targets.size();
            bi.succ.insert(bi.succ.end(), targets.begin(), targets.end());
            g_jt_targets.insert(targets.begin(), targets.end());
        } else if ((bi.plt_target = PltTarget(bi.end - 4))) {
            bi.tail_call = true;
            g_plt_bound++;
        } else if ((Word(bi.end - 4) & 0xFFFFFC1Fu) == 0xD61F0000u) { // BR Xn (not RET / BLR) left unresolved
            g_unresolved_br.push_back(bi.end - 4);
            // A switch whose table form is not recognised: an indexed load (LDR/LDRB/LDRH/LDRSW... [Xn, Xm/Wm])
            // shortly before. Its function keeps a switch over all its blocks and all of them become resume
            // points. Other register branches (PLT stubs, tail calls through pointers) go straight to Dispatch.
            for (u64 a = bi.end - 8; a + 4 * 8 > bi.end && a >= pc && InText(a); a -= 4) {
                const u32 w = Word(a);
                if ((w & 0x3B200C00u) == 0x38200800u && ((w >> 22) & 3) != 0) {
                    bi.switch_like = true;
                    break;
                }
            }
            // certainly a call: "ldr x17, [x16, #..]; add x16, x16, #..; br x17" (PLT), or the instruction before
            // the BR pops the frame (LDP/LDR post-index on SP, or ADD SP, SP, #imm)
            if (!bi.switch_like && InText(bi.end - 8)) {
                const u32 p = Word(bi.end - 8);
                const bool post_sp = ((p & 0x7FC00000u) == 0x28C00000u || (p & 0xFFE00C00u) == 0xF8400400u) &&
                                     ((p >> 5) & 31) == 31; // LDP/LDR Xt, [SP], #imm
                const bool add_sp = (p & 0xFF8003FFu) == 0x910003FFu;  // ADD SP, SP, #imm
                const bool plt = (p & 0xFFC003FFu) == 0x91000210u;     // ADD X16, X16, #imm
                bi.tail_call = post_sp || add_sp || plt;
            }
        }
    }
    return g_blocks.emplace(pc, std::move(bi)).first->second;
}

// ---------------------------------------------------------------- functions
struct Function {
    u64 entry;
    std::vector<u64> blocks; // sorted
    double weight = 0;
};

std::set<u64> g_entries;
// C library routines (by symbol) whose generated function is a call into the host's version: the guest's are
// hand-unrolled NEON loops that cost dozens of emitted ops per 16 bytes.
std::map<u64, std::string> g_intrinsics;
const std::set<std::string>& IntrinsicNames() {
    static const std::set<std::string> n = {"memcpy", "memmove", "memset", "memcmp", "strlen",
                                            "strcmp", "strncmp", "memchr", "strchr"};
    return n;
}
constexpr size_t kMaxBlocks = 20000;

// seeds: more block starts of the function (relative-offset table targets inside it, see "data tables" in main)
Function Discover(u64 entry, const std::vector<u64>& seeds = {}) {
    Function f{entry};
    std::set<u64> seen{entry};
    std::vector<u64> work{entry};
    for (u64 s : seeds)
        if (InText(s) && !g_entries.count(s) && seen.insert(s).second)
            work.push_back(s);
    while (!work.empty() && seen.size() < kMaxBlocks) {
        const u64 pc = work.back();
        work.pop_back();
        f.blocks.push_back(pc);
        const BlockInfo& bi = Analyze(pc);
        for (u64 s : bi.succ) {
            if (!InText(s) || seen.count(s) || (g_entries.count(s) && s != entry))
                continue;
            seen.insert(s);
            work.push_back(s);
        }
    }
    std::sort(f.blocks.begin(), f.blocks.end());
    return f;
}

void FindEntries(u64 text_size) {
    // BL targets
    for (u64 a = g_base; a < g_text_end; a += 4) {
        const u32 w = Word(a);
        if ((w & 0xFC000000u) == 0x94000000u) {
            const int64_t off = int64_t(int32_t(w << 6) >> 6) * 4;
            const u64 t = a + off;
            if (InText(t))
                g_entries.insert(t);
        }
    }
    const size_t from_bl = g_entries.size();
    // Code addresses materialised with ADRP + ADD (thread entry points, callbacks handed to the OS): PIC code needs no
    // relocation for them, so they are neither BL targets nor relocations. Accepted when the target starts a
    // function by the usual layout: the word before it ends the previous one (RET, B, BR, UDF/padding, BRK, NOP).
    auto ends_function = [](u32 w) {
        return w == 0xD65F03C0u ||                 // RET
               (w & 0xFC000000u) == 0x14000000u || // B
               (w & 0xFFFFFC1Fu) == 0xD61F0000u || // BR
               w == 0 ||                           // UDF #0 / padding
               (w & 0xFFE0001Fu) == 0xD4200000u || // BRK
               w == 0xD503201Fu;                   // NOP
    };
    size_t from_adrp = 0;
    for (u64 a = g_base; a < g_text_end; a += 4) {
        const u32 w = Word(a);
        if ((w & 0x9F000000u) == 0x10000000u) { // ADR: a referenced address (a jump table next to the code)
            const int64_t imm = int64_t(int32_t((((w >> 5) & 0x7FFFF) << 2 | ((w >> 29) & 3)) << 11) >> 11);
            if (!InText(a + u64(imm))) {
                g_data_refs.insert(a + u64(imm));
                g_ref_sites.emplace_back(a, a + u64(imm));
            }
            continue;
        }
        if ((w & 0x9F000000u) != 0x90000000u) // ADRP
            continue;
        const u32 rd = w & 31;
        const int64_t imm = int64_t(int32_t((((w >> 5) & 0x7FFFF) << 2 | ((w >> 29) & 3)) << 11) >> 11);
        const u64 page = (a & ~0xFFFull) + u64(imm << 12);
        for (u64 b = a + 4; b < a + 4 * 8 && b < g_text_end; b += 4) {
            const u32 x = Word(b);
            // ADD Xd, Xrd, #imm12 (64-bit, shift 0)
            if ((x & 0xFFC00000u) == 0x91000000u && ((x >> 5) & 31) == rd) {
                const u64 t = page + ((x >> 10) & 0xFFF);
                if (!InText(t)) {
                    g_data_refs.insert(t);
                    g_ref_sites.emplace_back(b, t);
                }
                if (InText(t) && Word(t) != 0 && ends_function(Word(t - 4)) && g_entries.insert(t).second)
                    from_adrp++;
                break;
            }
            // LDR Xt / Wt, [Xrd, #imm] (unsigned offset): a referenced data slot
            if ((x & 0xBFC00000u) == 0xB9400000u && ((x >> 5) & 31) == rd) {
                g_data_refs.insert(page + ((x >> 10) & 0xFFF) * ((x >> 30) & 1 ? 8 : 4));
            }
            if ((x & 31) == rd && (x & 0x9F000000u) != 0x90000000u)
                break; // rd overwritten by something else
        }
    }
    // MOD0 -> dynamic -> RELA (relative relocations into text) and function symbols
    const u32 mod0 = ImgRead<u32>(4);
    if (ImgRead<u32>(mod0) != 0x30444F4D) {
        std::printf("no MOD0\n");
        return;
    }
    const u64 dyn = mod0 + int32_t(ImgRead<u32>(mod0 + 4));
    u64 rela = 0, relasz = 0, symtab = 0, strtab = 0, hash = 0, jmprel = 0, pltrelsz = 0;
    for (u64 p = dyn; p < g_image.size(); p += 16) {
        const u64 tag = ImgRead<u64>(p), val = ImgRead<u64>(p + 8);
        if (tag == 0)
            break;
        if (tag == 23)
            jmprel = val;
        else if (tag == 2)
            pltrelsz = val;
        else if (tag == 7)
            rela = val;
        else if (tag == 8)
            relasz = val;
        else if (tag == 6)
            symtab = val;
        else if (tag == 4)
            hash = val;
        else if (tag == 5)
            strtab = val;
    }
    size_t from_rel = 0, from_sym = 0;
    for (u64 p = rela; p + 24 <= rela + relasz; p += 24) {
        if ((ImgRead<u64>(p + 8) & 0xFFFFFFFF) != 1027) // R_AARCH64_RELATIVE
            continue;
        const u64 t = g_base + ImgRead<u64>(p + 16);
        if (InText(t) && g_entries.insert(t).second)
            from_rel++;
    }
    if (symtab && hash) {
        const u32 nchain = ImgRead<u32>(hash + 4);
        for (u32 i = 0; i < nchain; i++) {
            const u64 s = symtab + u64(i) * 24;
            const u8 info = ImgRead<u8>(s + 4);
            const u64 value = ImgRead<u64>(s + 8);
            if ((info & 0xF) == 2 && value && InText(g_base + value) && g_entries.insert(g_base + value).second)
                from_sym++;
            if ((info & 0xF) == 2 && value && strtab) {
                std::string name;
                for (u64 p = strtab + ImgRead<u32>(s); p < g_image.size() && ImgRead<u8>(p); p++)
                    name += char(ImgRead<u8>(p));
                if (IntrinsicNames().count(name))
                    g_intrinsics[g_base + value] = name;
                // exports for PLT stubs: defined global/weak functions
                if (ImgRead<u16>(s + 6) && ((info >> 4) == 1 || (info >> 4) == 2)) {
                    auto [e, fresh] = g_exports.try_emplace(name, g_base, g_base + value);
                    if (!fresh && g_base < e->second.first)
                        e->second = {g_base, g_base + value};
                }
            }
        }
        // GOT slots of imported functions (JUMP_SLOT in the PLT relocations, GLOB_DAT in either table)
        auto sym_name = [&](u32 si) {
            std::string name;
            for (u64 p = strtab + ImgRead<u32>(symtab + u64(si) * 24); p < g_image.size() && ImgRead<u8>(p); p++)
                name += char(ImgRead<u8>(p));
            return name;
        };
        for (auto [table, size] : {std::pair{rela, relasz}, std::pair{jmprel, pltrelsz}})
            for (u64 p = table; table && p + 24 <= table + size; p += 24) {
                const u64 inf = ImgRead<u64>(p + 8);
                const u32 type = u32(inf), si = u32(inf >> 32);
                if ((type == 1025 || type == 1026) && si && strtab)
                    g_got[g_base + ImgRead<u64>(p)] = {sym_name(si), ImgRead<u64>(p + 16)};
            }
    }
    std::printf("entries: %zu from BL, %zu from ADRP+ADD, %zu from relocations, %zu from symbols\n", from_bl, from_adrp,
                from_rel, from_sym);
}

// ---------------------------------------------------------------- emission
struct Emitter {
    std::ostringstream& out;
    const Function& f;
    const std::unordered_set<u64>& blockset;
    const std::unordered_map<u64, u32>& gen_index;
    std::ostringstream o; // current block
    std::unordered_map<const IR::Inst*, unsigned> names;
    unsigned next_name = 0;
    u64 cur = 0;
    const BlockInfo* cur_bi = nullptr;
    std::set<u64> halt_targets; // loop heads where a halt request leaves the function (resume points)
    BlockShape sh;
    bool is_call = false;
    std::set<u64>* called = nullptr; // generated functions this shard calls directly (for its declarations)
    // Inline cache slots (recomp_rt.h): register call / jump sites of this shard, numbered in ic_<shard>[]
    u32* ic_count = nullptr;
    std::string ic_array;
    // (a patch module has no inline caches: it lives outside mua3.exe, whose image base the slots are relative to)
    std::string IcSite() {
        return g_module ? std::string("Dispatch(s)")
                        : "CallIc(s, " + ic_array + "[" + std::to_string((*ic_count)++) + "])";
    }
    // Function-wide register promotion: the guest registers, SP and NZCV a function touches
    // live in locals for the whole function (MSVC cannot keep s.x[] in host registers: guest stores may alias the
    // State). They are loaded once on entry, stay in locals across the function's own gotos, and are written back
    // (@FLUSH@) before anything that leaves the function or lets other code see the State (calls, Dispatch, SVCs,
    // returns), then reloaded (@RELOAD@ after SVCs, @RELOADC@ after guest calls) where control returns into the
    // function. The placeholders are expanded once the whole function is emitted (Expand): a write-back stores only
    // the locals that may have changed since the last sync, a call reload skips the callee-saved registers.
    std::set<int> used_regs, dirty_regs;
    bool sp_used = false, sp_dirty = false, nz_used = false, nz_dirty = false;
    // Write-back is limited to what may differ from the State: a forward dataflow over the function's own gotos
    // tracks, per block, the locals possibly written since the last sync (entry, resume point or reload). Masks:
    // bit r = x_r (0..30), kSpBit = x_sp, kNzBit = nzcv. Every write-back site and goto edge records the writes since
    // the block start (or since a reload inside the block); the masks are resolved once the function is emitted.
    static constexpr int kSpBit = 31, kNzBit = 32;
    struct SyncPoint {
        u64 block;
        u64 writes;
        bool synced; // a reload happened earlier in the block: the block's incoming dirt does not reach here
    };
    std::vector<SyncPoint> flush_sites;               // "@F<n>@"
    // per flush site: a guest call (BL / BLR) or return. AAPCS64 does not keep NZCV across either, and no runtime
    // or HLE code reads s.nzcv after a guest call, so those write-backs leave NZCV out: the compiler then no longer
    // packs flags only a call would have seen (SUBS + B.cond compiles to cmp + jcc).
    std::vector<bool> flush_abi;
    std::vector<std::pair<SyncPoint, u64>> edges;     // goto edges: (from, target)
    u64 cw = 0;                                       // writes since block start / last reload in this block
    bool csynced = false;
    std::unordered_map<u64, u64> dirty_in;            // resolved: may-be-unsynced locals at block entry
    // NZCV liveness for the halt exits at back edges: a halted thread resumes at the loop head with nzcv = s.nzcv,
    // so the write-back needs NZCV only if some path from the loop head reads the flags before setting them. Keeping
    // NZCV out of those write-backs lets the compiler keep the flags in EFLAGS through the loop (no packing).
    // Per block: gen = the flags are read (or written back at an exit) before the block sets them, kill = the block
    // sets them. Reads and exits after a reload inside the block count too (the reload reads s.nzcv).
    struct NzBlock {
        bool gen = false, kill = false;
    };
    std::unordered_map<u64, NzBlock> nzb;
    std::unordered_map<size_t, u64> halt_flush; // flush site -> loop head it resumes at
    void NzUse() {
        NzBlock& n = nzb[cur];
        if (!n.kill)
            n.gen = true;
    }
    void BeginBlock(u64 pc) {
        cur = pc;
        cw = 0;
        csynced = false;
        nzb[pc] = {};
    }
    std::string R(int r) {
        used_regs.insert(r);
        return "x_" + std::to_string(r);
    }
    std::string RW(int r) {
        dirty_regs.insert(r);
        cw |= 1ull << r;
        return R(r);
    }
    std::string SpR() {
        sp_used = true;
        return "x_sp";
    }
    std::string SpW() {
        sp_dirty = true;
        cw |= 1ull << kSpBit;
        return SpR();
    }
    std::string NzR() {
        nz_used = true;
        NzUse();
        return "nzcv";
    }
    std::string NzW() {
        nz_used = nz_dirty = true;
        cw |= 1ull << kNzBit;
        nzb[cur].kill = true;
        return "nzcv";
    }
    // A write-back site of the current block at this point. A non-ABI write-back hands the flags to other code.
    std::string FlushMark(bool abi = false) {
        flush_sites.push_back({cur, cw, csynced});
        flush_abi.push_back(abi);
        if (!abi)
            NzUse();
        return "@F" + std::to_string(flush_sites.size() - 1) + "@";
    }
    // The halt exit at a back edge to loop head t: not a use (the flags flow on to t, see NzLive).
    std::string HaltFlushMark(u64 t) {
        flush_sites.push_back({cur, cw, csynced});
        flush_abi.push_back(false);
        halt_flush[flush_sites.size() - 1] = t;
        return "@F" + std::to_string(flush_sites.size() - 1) + "@";
    }
    // Blocks where the incoming flags may still be read: backward dataflow over the function's goto edges. Blocks
    // without a record (not emitted here) count as live.
    std::unordered_map<u64, bool> NzLive() const {
        std::unordered_map<u64, std::vector<u64>> succ;
        for (const auto& [sp, to] : edges)
            succ[sp.block].push_back(to);
        std::unordered_map<u64, bool> live;
        for (const auto& [b, n] : nzb)
            live[b] = n.gen;
        for (bool changed = true; changed;) {
            changed = false;
            for (const auto& [b, n] : nzb) {
                if (live[b] || n.kill)
                    continue;
                auto it = succ.find(b);
                if (it == succ.end())
                    continue;
                for (u64 t : it->second) {
                    auto l = live.find(t);
                    if (l == live.end() || l->second) {
                        live[b] = changed = true;
                        break;
                    }
                }
            }
        }
        return live;
    }
    std::string FlushText(const std::string&) { return FlushMark(); }
    void Flush(const std::string& pad, bool abi = false) { o << pad << FlushMark(abi) << "\n"; }
    void Edge(u64 target) { edges.push_back({{cur, cw, csynced}, target}); }
    // A call returned into the function and reloaded: nothing is dirty on the way to the return block.
    void EdgeAfterReload(u64 target) { edges.push_back({{cur, 0, true}, target}); }
    void Resolve() {
        dirty_in.clear();
        for (bool changed = true; changed;) {
            changed = false;
            for (const auto& [sp, to] : edges) {
                u64 m = sp.writes | (sp.synced ? 0 : dirty_in[sp.block]);
                u64& d = dirty_in[to];
                if ((d | m) != d) {
                    d |= m;
                    changed = true;
                }
            }
        }
    }
    std::string ExpandFlush(u64 mask) const {
        std::string t;
        for (int r : dirty_regs)
            if (mask >> r & 1)
                t += "s.x[" + std::to_string(r) + "] = x_" + std::to_string(r) + "; ";
        if (sp_dirty && (mask >> kSpBit & 1))
            t += "s.sp = x_sp; ";
        if (nz_dirty && (mask >> kNzBit & 1))
            t += "s.nzcv = nzcv; ";
        return t;
    }
    // after_call would skip x19-x29 and SP (AAPCS64 callee-saved), but a BL target is not always an ABI function
    // (machine-outlined code may write them), so calls reload everything too until callees are summarised.
    static constexpr bool kTrustCalleeSaved = false;
    std::string ExpandLoad(bool declare, bool after_call = false) const {
        after_call = after_call && kTrustCalleeSaved;
        std::string t;
        for (int r : used_regs)
            if (!after_call || r < 19 || r > 29)
                t += (declare ? "u64 x_" : "x_") + std::to_string(r) + " = s.x[" + std::to_string(r) + "]; ";
        if (sp_used && !after_call)
            t += std::string(declare ? "u64 x_sp" : "x_sp") + " = s.sp; ";
        if (nz_used)
            t += std::string(declare ? "u32 nzcv" : "nzcv") + " = s.nzcv; ";
        return t;
    }
    // The function's declarations and entry loads, and its body with the placeholders expanded.
    std::string Declarations() const { return "  " + ExpandLoad(true) + "\n"; }
    std::string Expand(std::string body) {
        Resolve();
        const auto nz_live = NzLive();
        const std::string reload = ExpandLoad(false), reload_call = ExpandLoad(false, true);
        std::string outp;
        outp.reserve(body.size() + body.size() / 4);
        size_t at = 0;
        for (;;) {
            const size_t p = body.find('@', at);
            if (p == std::string::npos)
                break;
            outp.append(body, at, p - at);
            if (body.compare(p, 2, "@F") == 0 && p + 2 < body.size() && std::isdigit(u8(body[p + 2]))) {
                size_t q = p + 2;
                size_t n = 0;
                while (std::isdigit(u8(body[q])))
                    n = n * 10 + size_t(body[q++] - '0');
                const SyncPoint& sp = flush_sites.at(n);
                auto it = dirty_in.find(sp.block);
                u64 mask = sp.writes | (sp.synced || it == dirty_in.end() ? 0 : it->second);
                if (flush_abi.at(n))
                    mask &= ~(1ull << kNzBit);
                if (auto h = halt_flush.find(n); h != halt_flush.end()) {
                    auto l = nz_live.find(h->second);
                    if (l != nz_live.end() && !l->second)
                        mask &= ~(1ull << kNzBit);
                }
                outp += ExpandFlush(mask);
                at = q + 1; // closing '@'
            } else if (body.compare(p, 9, "@RELOADC@") == 0) {
                outp += reload_call;
                at = p + 9;
            } else if (body.compare(p, 8, "@RELOAD@") == 0) {
                outp += reload;
                at = p + 8;
            } else {
                outp += '@';
                at = p + 1;
            }
        }
        outp.append(body, at, std::string::npos);
        return outp;
    }

    std::string Fn(u64 pc) const {
        if (called)
            called->insert(pc);
        return fmt("f_%llx", pc);
    }
    static std::string fmt(const char* f, unsigned long long v) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), f, v);
        return buf;
    }
    std::string Hex(u64 v) const { return fmt("0x%llxull", v); }

    std::string Arg(const IR::Value& v) {
        if (v.IsImmediate()) {
            switch (v.GetType()) {
            case IR::Type::U1: return v.GetU1() ? "true" : "false";
            case IR::Type::U8: return fmt("u8(%llu)", v.GetU8());
            case IR::Type::U16: return fmt("u16(%llu)", v.GetU16());
            case IR::Type::U32: return fmt("0x%llxu", v.GetU32());
            case IR::Type::U64: return Hex(v.GetU64());
            case IR::Type::A64Reg: return std::to_string(int(v.GetA64RegRef()));
            case IR::Type::A64Vec: return std::to_string(int(v.GetA64VecRef()));
            case IR::Type::Cond: return std::to_string(int(v.GetCond()));
            case IR::Type::AccType: return std::to_string(int(v.GetAccType()));
            default: throw std::runtime_error("immediate type");
            }
        }
        const IR::Inst* i = v.GetInst();
        auto it = names.find(i);
        if (it == names.end())
            throw std::runtime_error("use before def");
        return fmt("v%llu", it->second);
    }
    std::string Def(const IR::Inst& i) {
        const unsigned n = next_name++;
        names[&i] = n;
        return fmt("v%llu", n);
    }

    std::string cur_op;
    void Inst(const IR::Inst& in) {
        const Op op = in.GetOpcode();
        cur_op = IR::GetNameOf(op);
        auto A = [&](size_t k) { return Arg(in.GetArg(k)); };
        auto ordered = [&](size_t k) {
            const auto acc = in.GetArg(k).GetAccType();
            return acc == IR::AccType::ORDERED || acc == IR::AccType::ORDEREDRW || acc == IR::AccType::LIMITEDORDERED;
        };
        switch (op) {
        case Op::Void: return;
        case Op::Identity: o << "auto " << Def(in) << " = " << A(0) << ";\n"; return;
        case Op::A64SetCheckBit: o << "cbit = " << A(0) << ";\n"; return;
        case Op::A64GetCFlag: o << "bool " << Def(in) << " = (" << NzR() << " & kC) != 0;\n"; return;
        case Op::A64GetNZCVRaw: o << "u32 " << Def(in) << " = " << NzR() << ";\n"; return;
        case Op::A64SetNZCVRaw: o << NzW() << " = " << A(0) << " & 0xF0000000u;\n"; return;
        case Op::A64SetNZCV: o << NzW() << " = " << A(0) << ";\n"; return;
        case Op::A64GetW: o << "u32 " << Def(in) << " = u32(" << R(int(in.GetArg(0).GetA64RegRef())) << ");\n"; return;
        case Op::A64GetX: o << "u64 " << Def(in) << " = " << R(int(in.GetArg(0).GetA64RegRef())) << ";\n"; return;
        case Op::A64GetS: o << "V128 " << Def(in) << " = VZ32(s.v[" << A(0) << "]);\n"; return;
        case Op::A64GetD: o << "V128 " << Def(in) << " = VZ64(s.v[" << A(0) << "]);\n"; return;
        case Op::A64GetQ: o << "V128 " << Def(in) << " = s.v[" << A(0) << "];\n"; return;
        case Op::A64GetSP: o << "u64 " << Def(in) << " = " << SpR() << ";\n"; return;
        case Op::A64GetFPCR: o << "u32 " << Def(in) << " = s.fpcr;\n"; return;
        case Op::A64GetFPSR: o << "u32 " << Def(in) << " = s.fpsr;\n"; return;
        case Op::A64SetW: o << RW(int(in.GetArg(0).GetA64RegRef())) << " = u64(" << A(1) << ");\n"; return;
        case Op::A64SetX: o << RW(int(in.GetArg(0).GetA64RegRef())) << " = " << A(1) << ";\n"; return;
        case Op::A64SetS: o << "s.v[" << A(0) << "] = VZ32(" << A(1) << ");\n"; return;
        case Op::A64SetD: o << "s.v[" << A(0) << "] = VZ64(" << A(1) << ");\n"; return;
        case Op::A64SetQ: o << "s.v[" << A(0) << "] = " << A(1) << ";\n"; return;
        case Op::A64SetSP: o << SpW() << " = " << A(0) << ";\n"; return;
        case Op::A64SetFPSR: o << "s.fpsr = " << A(0) << ";\n"; return;
        case Op::A64SetFPCR: o << "SetFpcr(s, " << A(0) << ");\n"; return;
        case Op::A64SetPC: o << "s.pc = " << A(0) << ";\n"; return;
        case Op::A64CallSupervisor:
            // Handlers may redirect the thread (SetPC) or stop it (Halt).
            // (the handler reads and writes the State: write the locals back first, reload them after)
            o << "\n" << FlushText("  ") << "  Svc(s, " << A(0) << "); if (*s.halt || s.pc != " << Hex(sh.setpc_imm.value_or(0))
              << ") return;\n@RELOAD@";
            cw = 0; // everything was reloaded
            csynced = true;
            return;
        case Op::A64DataCacheOperationRaised:
        case Op::A64InstructionCacheOperationRaised:
        case Op::A64InstructionSynchronizationBarrier:
        case Op::PushRSB: return;
        case Op::A64DataSynchronizationBarrier:
        case Op::A64DataMemoryBarrier: o << "Barrier();\n"; return;
        case Op::A64GetCNTFRQ: o << "u32 " << Def(in) << " = 19200000u;\n"; return;
        case Op::A64GetCNTPCT: o << "u64 " << Def(in) << " = Cntpct(s);\n"; return;
        case Op::A64GetCTR: o << "u32 " << Def(in) << " = 0x8444c004u;\n"; return;
        case Op::A64GetDCZID: o << "u32 " << Def(in) << " = 4u;\n"; return;
        case Op::A64GetTPIDR: o << "u64 " << Def(in) << " = s.tpidr;\n"; return;
        case Op::A64GetTPIDRRO: o << "u64 " << Def(in) << " = s.tpidrro;\n"; return;
        case Op::A64SetTPIDR: o << "s.tpidr = " << A(0) << ";\n"; return;
        case Op::A64ClearExclusive: o << "ClearExclusive(s);\n"; return;
        case Op::A64ReadMemory8:
        case Op::A64ReadMemory16:
        case Op::A64ReadMemory32:
        case Op::A64ReadMemory64: {
            static const char* ty[] = {"u8", "u16", "u32", "u64"};
            const char* t = ty[int(op) - int(Op::A64ReadMemory8)];
            o << t << " " << Def(in) << " = " << (ordered(2) ? "RdOrdered<" : "Rd<") << t << ">(gm, " << A(1) << ");\n";
            return;
        }
        case Op::A64ReadMemory128:
            o << "V128 " << Def(in) << " = Rd128(gm, " << A(1) << ");" << (ordered(2) ? " _ReadWriteBarrier();" : "")
              << "\n";
            return;
        case Op::A64ExclusiveReadMemory8: o << "u8 " << Def(in) << " = ExRead8(s, " << A(1) << ");\n"; return;
        case Op::A64ExclusiveReadMemory16: o << "u16 " << Def(in) << " = ExRead16(s, " << A(1) << ");\n"; return;
        case Op::A64ExclusiveReadMemory32: o << "u32 " << Def(in) << " = ExRead32(s, " << A(1) << ");\n"; return;
        case Op::A64ExclusiveReadMemory64: o << "u64 " << Def(in) << " = ExRead64(s, " << A(1) << ");\n"; return;
        case Op::A64ExclusiveReadMemory128: o << "V128 " << Def(in) << " = ExRead128(s, " << A(1) << ");\n"; return;
        case Op::A64WriteMemory8:
        case Op::A64WriteMemory16:
        case Op::A64WriteMemory32:
        case Op::A64WriteMemory64: {
            static const char* ty[] = {"u8", "u16", "u32", "u64"};
            const char* t = ty[int(op) - int(Op::A64WriteMemory8)];
            if (ordered(3))
                o << "WrOrdered(gm, " << A(1) << ", " << t << "(" << A(2) << "));\n";
            else
                o << "Wr<" << t << ">(gm, " << A(1) << ", " << A(2) << ");\n";
            return;
        }
        case Op::A64WriteMemory128: o << "Wr128(gm, " << A(1) << ", " << A(2) << ");\n"; return;
        case Op::A64ExclusiveWriteMemory8:
        case Op::A64ExclusiveWriteMemory16:
        case Op::A64ExclusiveWriteMemory32:
        case Op::A64ExclusiveWriteMemory64:
        case Op::A64ExclusiveWriteMemory128: {
            static const char* n[] = {"8", "16", "32", "64", "128"};
            o << "u32 " << Def(in) << " = ExWrite" << n[int(op) - int(Op::A64ExclusiveWriteMemory8)] << "(s, " << A(1)
              << ", " << A(2) << ");\n";
            return;
        }
        case Op::VectorTable: {
            std::string args;
            int n = 0;
            for (size_t k = 0; k < in.NumArgs(); k++) {
                if (in.GetArg(k).IsEmpty())
                    continue;
                if (in.GetArg(k).GetType() != IR::Type::U128)
                    throw std::runtime_error("64-bit table");
                args += (n++ ? ", " : "") + A(k);
            }
            o << "op::Tbl " << Def(in) << "{{" << args << "}, " << n << "};\n";
            return;
        }
        case Op::GetCarryFromOp: o << "bool " << Def(in) << " = " << A(0) << "f.c;\n"; return;
        case Op::GetOverflowFromOp: o << "bool " << Def(in) << " = " << A(0) << "f.v;\n"; return;
        case Op::GetNZCVFromOp: {
            // the parent may have been constant-folded into an immediate
            const IR::Value pv = in.GetArg(0);
            if (!pv.IsImmediate() && IsAddSub(pv.GetInst()->GetOpcode()))
                o << "u32 " << Def(in) << " = " << A(0) << "f.nzcv;\n";
            else
                o << "u32 " << Def(in) << " = NZOf(" << A(0) << ");\n";
            return;
        }
        default: break;
        }
        // Generic opcode -> op::Name(args)
        const std::string name = IR::GetNameOf(op);
        std::string args;
        const bool state_op = StateOps().count(name) != 0;
        if (name.rfind("ConditionalSelect", 0) == 0)
            args = NzR();
        else if (state_op)
            args = "s";
        for (size_t k = 0; k < in.NumArgs(); k++)
            args += (args.empty() ? "" : ", ") + A(k);
        if (IsAddSub(op) && in.HasAssociatedPseudoOperation()) {
            const std::string v = Def(in);
            o << "auto " << v << "f = op::" << name << "F(" << args << "); auto " << v << " = " << v << "f.r;\n";
        } else {
            o << "auto " << Def(in) << " = " << (state_op ? "" : "op::") << name << "(" << args << ");\n";
        }
    }

    void Jump(u64 t, int depth) {
        const std::string pad(depth * 2, ' ');
        if (is_call && !sh.has_svc) {
            Flush(pad, true);
            const u64 ret = sh.ret_loc;
            o << pad << "s.pc = " << Hex(t) << "; ";
            if (gen_index.count(t))
                o << Fn(t) << "(s);";
            else
                o << "Dispatch(s);";
            if (blockset.count(ret)) {
                o << " if (s.pc != " << Hex(ret) << ") return; @RELOADC@ goto b_" << std::hex << ret << std::dec << ";\n";
                EdgeAfterReload(ret);
            } else
                o << " return;\n";
            return;
        }
        if (blockset.count(t) && (t == f.entry || !g_entries.count(t))) {
            if (t <= cur) {
                // a halt request leaves at back edges: the loop head must be a resume point to come back to.
                // Guest memory accesses are not volatile: the compiler barrier makes every loop iteration read
                // memory again (wait loops on a flag another thread sets).
                o << pad << "_ReadWriteBarrier(); if (*hp) { " << HaltFlushMark(t) << " s.pc = " << Hex(t) << "; return; }\n";
                halt_targets.insert(t);
            }
            o << pad << "goto b_" << std::hex << t << std::dec << ";\n";
            Edge(t);
            return;
        }
        Flush(pad);
        o << pad << "s.pc = " << Hex(t) << "; ";
        if (gen_index.count(t))
            o << "return " << Fn(t) << "(s);\n";
        else
            o << "return;\n";
    }

    void Term(const IR::Terminal& t, int depth) {
        const std::string pad(depth * 2, ' ');
        if (auto* l = boost::get<IR::Term::LinkBlock>(&t)) {
            Jump(PcOf(l->next), depth);
        } else if (auto* l = boost::get<IR::Term::LinkBlockFast>(&t)) {
            Jump(PcOf(l->next), depth);
        } else if (auto* i = boost::get<IR::Term::If>(&t)) {
            o << pad << "if (CondHolds(" << NzR() << ", " << int(i->if_) << ")) {\n";
            Term(i->then_, depth + 1);
            o << pad << "} else {\n";
            Term(i->else_, depth + 1);
            o << pad << "}\n";
        } else if (auto* c = boost::get<IR::Term::CheckBit>(&t)) {
            o << pad << "if (cbit) {\n";
            Term(c->then_, depth + 1);
            o << pad << "} else {\n";
            Term(c->else_, depth + 1);
            o << pad << "}\n";
        } else if (auto* h = boost::get<IR::Term::CheckHalt>(&t)) {
            // Halts are checked right after the SVC and at back edges.
            Term(h->else_, depth);
        } else if (IsDynamic(t)) {
            if (sh.setpc_imm && !(is_call && !sh.has_svc)) {
                Jump(*sh.setpc_imm, depth);
            } else if (is_call) {
                Flush(pad, true);
                o << pad << IcSite() << ";";
                if (blockset.count(sh.ret_loc)) {
                    o << " if (s.pc != " << Hex(sh.ret_loc) << ") return; @RELOADC@ goto b_" << std::hex << sh.ret_loc
                      << std::dec << ";\n";
                    EdgeAfterReload(sh.ret_loc);
                } else
                    o << " return;\n";
            } else if (boost::get<IR::Term::PopRSBHint>(&t)) {
                Flush(pad, true);
                o << pad << "return;\n";
            } else {
                // Register branch: a local jump table target, a tail call or unknown code. The block's own
                // jump table targets when it has one, else every block of a function of reasonable size.
                // (locals stay live into the local targets: write them back only on the way to Dispatch)
                // Only the block's own jump table targets when it has one: a switch over every block makes each of
                // them a successor of every register branch, which costs MSVC's optimizer ~16% of guest speed.
                // Targets outside this function are resume points elsewhere and reached through Dispatch.
                std::vector<u64> local;
                for (u64 b : cur_bi->succ)
                    if (g_jt_targets.count(b) && blockset.count(b))
                        local.push_back(b);
                // unrecognised switch, or a computed jump of unknown form: any block may be the target (PLT stubs and
                // tail calls right after an epilogue's stack pop go straight to Dispatch)
                if (local.empty() && (cur_bi->switch_like || (!cur_bi->tail_call && f.blocks.size() <= 4096)))
                    local = f.blocks;
                std::sort(local.begin(), local.end());
                local.erase(std::unique(local.begin(), local.end()), local.end());
                if (!local.empty()) {
                    // (these gotos can close loops too: same barrier as at back edges)
                    o << pad << "_ReadWriteBarrier();\n" << pad << "switch (s.pc) {\n";
                    for (u64 b : local) {
                        o << pad << "case " << Hex(b) << ": goto b_" << std::hex << b << std::dec << ";\n";
                        Edge(b);
                    }
                    o << pad << "default: break;\n" << pad << "}\n";
                }
                Flush(pad);
                // PLT stub: a direct tail call when the GOT holds the import found at build time (it always should;
                // anything else still goes through Dispatch)
                if (cur_bi->plt_target && gen_index.count(cur_bi->plt_target))
                    o << pad << "if (s.pc == " << Hex(cur_bi->plt_target) << ") return " << Fn(cur_bi->plt_target)
                      << "(s);\n";
                o << pad << IcSite() << "; return;\n";
            }
        } else if (auto* in = boost::get<IR::Term::Interpret>(&t)) {
            // An instruction dynarmic cannot decode (UDF #0 after no-return calls, unallocated encodings): the
            // guest's undefined-instruction exception, raised natively.
            Flush(pad);
            o << pad << "s.pc = " << Hex(PcOf(in->next)) << "; Undefined(s); return;\n";
        } else {
            Flush(pad);
            o << pad << "s.pc = " << Hex(cur) << "; return;\n";
        }
    }

    // Returns the number of guest instructions in the block (0 when it exits to the JIT immediately).
    void Block(u64 pc, const BlockInfo& bi) {
        o.str("");
        o.clear();
        try {
            BlockBody(pc, bi);
            out << o.str();
        } catch (const std::exception& e) {
            BeginBlock(pc);
            out << "b_" << std::hex << pc << std::dec << ": { " << FlushMark() << " s.pc = " << Hex(pc) << "; return; } // " << e.what()
                << " in " << cur_op << "\n";
            g_emit_failures++;
            g_blocks[pc].supported = false;
        }
    }
    void BlockBody(u64 pc, const BlockInfo& bi) {
        BeginBlock(pc);
        cur_bi = &bi;
        o << "b_" << std::hex << pc << std::dec << ": {\n";
        if (bi.untranslatable) {
            o << "  " << FlushMark() << " s.pc = " << Hex(pc) << "; Undefined(s); return;\n}\n";
            return;
        }
        if (!bi.supported) {
            o << "  " << FlushMark() << " s.pc = " << Hex(pc) << "; return;\n}\n";
            return;
        }
        IR::Block b = TranslateAt(pc);
        sh = Shape(b);
        is_call = sh.has_push_rsb && !sh.has_svc;
        names.clear();
        for (const auto& in : b) {
            o << "  ";
            Inst(in);
        }
        Term(b.GetTerminal(), 1);
        o << "}\n";
    }
};

// Output file that is only rewritten when its content changes, so a regeneration that touches one shard does not
// make the build recompile all of them.
struct ChangedFile : std::ostringstream {
    std::filesystem::path path;
    explicit ChangedFile(std::filesystem::path p) : path(std::move(p)) {}
    ~ChangedFile() {
        const std::string now = str();
        {
            std::ifstream in(path, std::ios::binary);
            const std::string old{std::istreambuf_iterator<char>(in), {}};
            if (in && old == now)
                return;
        }
        std::ofstream(path, std::ios::binary) << now;
    }
};

u64 Fnv(u64 h, u32 w) {
    for (int i = 0; i < 4; i++) {
        h ^= (w >> (i * 8)) & 0xFF;
        h *= 0x100000001b3ull;
    }
    return h;
}

} // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 5) {
        std::printf("usage: recomp <out dir> <module.bin> <base> <text size> [<module.bin> <base> <text size>...] "
                    "[--profile f] [--coverage x] [--max-funcs n]\n");
        return 1;
    }
    const std::filesystem::path out = argv[1];
    std::vector<std::string> profiles;
    double coverage = 1.0;
    size_t max_funcs = SIZE_MAX;
    bool stats_only = false, all_funcs = false, enter_all = false, cold_split = false;
    std::set<u64> noopt_funcs, skip_funcs, nogm_funcs, hugeopt_funcs;
    std::vector<std::string> ips_files;
    std::string module_name;
    std::set<u64> code_modules;
    int i = 2;
    for (; i + 2 < argc && argv[i][0] != '-'; i += 3) {
        Module m;
        std::ifstream in(argv[i], std::ios::binary);
        m.image.assign(std::istreambuf_iterator<char>(in), {});
        m.base = std::strtoull(argv[i + 1], nullptr, 16);
        m.text_end = m.base + std::strtoull(argv[i + 2], nullptr, 16);
        g_mods.push_back(std::move(m));
    }
    for (; i + 1 < argc; i += 2) {
        const std::string k = argv[i];
        if (k == "--profile")
            profiles.push_back(argv[i + 1]);
        else if (k == "--coverage")
            coverage = std::atof(argv[i + 1]);
        else if (k == "--all") // profiles only add entries; emit every function
            all_funcs = true;
        else if (k == "--nogm") { // functions that keep the old s.mem accesses (see "u8* const gm" below)
            std::ifstream in(argv[i + 1]);
            for (std::string a; in >> a;)
                nogm_funcs.insert(std::strtoull(a.c_str(), nullptr, 16));
        } else if (k == "--hugeopt") { // big functions worth /d2OptimizeHugeFunctions (see kSplitMin below)
            std::ifstream in(argv[i + 1]);
            for (std::string a; in >> a;)
                hugeopt_funcs.insert(std::strtoull(a.c_str(), nullptr, 16));
        } else if (k == "--noopt") { // file with function entries (hex) to compile without optimisation
            std::ifstream in(argv[i + 1]);
            for (std::string a; in >> a;)
                noopt_funcs.insert(std::strtoull(a.c_str(), nullptr, 16));
        } else if (k == "--skip") { // functions MSVC cannot compile at all: left to the JIT
            std::ifstream in(argv[i + 1]);
            for (std::string a; in >> a;)
                skip_funcs.insert(std::strtoull(a.c_str(), nullptr, 16));
        } else if (k == "--missing") { // recomp_missing.txt from the runtime ("<pc hex> <count>" lines)
            std::ifstream in(argv[i + 1]);
            std::string a, n;
            while (in >> a >> n)
                g_missing.insert(std::strtoull(a.c_str(), nullptr, 16));
        } else if (k == "--sweep")
            g_sweep = argv[i + 1][0] != '0';
        else if (k == "--stats")
            stats_only = true;
        else if (k == "--enter-all") // every block start becomes enterable (a resume point of one function)
            enter_all = argv[i + 1][0] != '0';
        else if (k == "--cold-split") // unprofiled functions in files the builders compile more cheaply
            cold_split = argv[i + 1][0] != '0';
        else if (k == "--max-funcs")
            max_funcs = std::strtoull(argv[i + 1], nullptr, 10);
        else if (k == "--ips") // an exefs mod's patch of main (applied in the order given)
            ips_files.push_back(argv[i + 1]);
        else if (k == "--module") { // write only the functions the patches change, as patch module <name>.cpp
            g_module = true;
            module_name = argv[i + 1];
        } else if (k == "--code-module") // --module: every function of the image at this base too (a mod's own subsdkN)
            code_modules.insert(std::strtoull(argv[i + 1], nullptr, 16));
    }
    std::filesystem::create_directories(out);

    // --ips: main's image as the patches leave it (the runtime writes the same records into guest memory, see
    // core/ips.h); the unpatched copy tells which functions changed (--module)
    std::vector<u8> main_unpatched;
    for (auto& m : g_mods) {
        if (m.base != mua3patches::kMainLoadBase || ips_files.empty())
            continue;
        main_unpatched = m.image;
        for (const auto& path : ips_files) {
            std::ifstream in(path, std::ios::binary);
            const std::vector<u8> d((std::istreambuf_iterator<char>(in)), {});
            const ips::Patch p = ips::Parse(d);
            if (!p.error.empty()) {
                std::printf("%s: %s\n", path.c_str(), p.error.c_str());
                return 2;
            }
            const size_t n = ips::Apply(p, m.image.data(), m.image.size());
            std::printf("%s: %zu of %zu records applied\n", path.c_str(), n, p.records.size());
        }
    }
    if (g_module && main_unpatched.empty()) {
        std::printf("--module needs --ips and main's image (base %llx)\n", (unsigned long long)mua3patches::kMainLoadBase);
        return 2;
    }

    for (const auto& m : g_mods) {
        g_image = m.image;
        g_base = m.base;
        g_text_end = m.text_end;
        FindEntries(m.text_end - m.base);
    }
    // Profiles (each normalised to the same total, so a sampled-PC profile and a JIT-exit profile weigh alike)
    std::unordered_map<u64, double> samples;
    double total_samples = 0;
    for (const auto& path : profiles) {
        std::unordered_map<u64, double> one;
        double sum = 0;
        std::ifstream in(path);
        std::string a;
        double n;
        while (in >> a >> n) {
            one[std::strtoull(a.c_str(), nullptr, 16)] += n;
            sum += n;
        }
        for (auto [pc, w] : one)
            samples[pc] += w * 1e6 / std::max(sum, 1.0);
        total_samples += 1e6;
    }
    std::vector<Function> funcs;
    for (u64 e : g_entries)
        funcs.push_back(Discover(e));
    // Profiled pcs no discovered function reaches (code only reached through computed pointers): new entries.
    {
        std::unordered_set<u64> inside;
        for (auto& f : funcs)
            for (u64 b : f.blocks)
                for (u64 a = b; a < g_blocks[b].end; a += 4)
                    inside.insert(a);
        size_t added = 0;
        for (auto [pc, w] : samples) {
            if (InText(pc) && !inside.count(pc) && g_entries.insert(pc).second) {
                funcs.push_back(Discover(pc));
                added++;
            }
        }
        std::printf("%zu entries added from uncovered profile pcs\n", added);
    }
    // pcs where the JIT had to start (recomp_missing.txt from the runtime): a block start of a recompiled function
    // becomes one of its resume points; anything else becomes a function entry of its own (even inside another
    // function's block: code reached through a pointer the scans cannot see).
    {
        std::unordered_set<u64> starts;
        for (auto& f : funcs)
            starts.insert(f.blocks.begin(), f.blocks.end());
        size_t entries = 0;
        for (u64 pc : g_missing) {
            if (!InText(pc) || g_entries.count(pc))
                continue;
            if (starts.count(pc)) {
                g_extra_resume.insert(pc);
            } else {
                g_entries.insert(pc);
                funcs.push_back(Discover(pc));
                entries++;
            }
        }
        std::printf("missing pcs: %zu, %zu new entries, %zu resume points\n", g_missing.size(), entries,
                    g_extra_resume.size());
    }
    // Linear sweep (--sweep): text segments hold code and padding only (jump tables and constants are in rodata),
    // so every non-zero word no discovered block covers is code of a function no scan reached (called through a
    // pointer computed at run time, or dead). Each gap start becomes an entry until the text is covered.
    {
        auto coverage = [&](size_t& covered, size_t& code) {
            covered = code = 0;
            for (const auto& m : g_mods) {
                std::vector<bool> in((m.text_end - m.base) / 4);
                for (auto& [b, bi] : g_blocks)
                    if (b >= m.base && b < m.text_end)
                        for (u64 a = b; a < bi.end && a < m.text_end; a += 4)
                            in[(a - m.base) / 4] = true;
                for (size_t i = 0; i < in.size(); i++) {
                    const bool nz = Word(m.base + i * 4) != 0;
                    code += nz;
                    covered += nz && in[i];
                }
            }
        };
        size_t covered, code;
        coverage(covered, code);
        std::printf("text coverage before sweep: %zu of %zu code words (%.3f%%)\n", covered, code,
                    100.0 * double(covered) / double(std::max<size_t>(code, 1)));
        if (g_sweep) {
            size_t added = 0;
            for (int pass = 0; pass < 8; pass++) {
                size_t pass_added = 0;
                for (const auto& m : g_mods) {
                    std::vector<bool> in((m.text_end - m.base) / 4);
                    for (auto& [b, bi] : g_blocks)
                        if (b >= m.base && b < m.text_end)
                            for (u64 a = b; a < bi.end && a < m.text_end; a += 4)
                                in[(a - m.base) / 4] = true;
                    bool boundary = true; // previous word ended code (block end, padding, start of text)
                    for (size_t i = 0; i < in.size(); i++) {
                        const u64 a = m.base + i * 4;
                        const u32 w = Word(a);
                        if (in[i] || w == 0 || w == 0xD503201Fu) { // covered, UDF #0 padding, NOP
                            boundary = true;
                            continue;
                        }
                        if (boundary && !g_entries.count(a)) {
                            g_entries.insert(a);
                            Function f = Discover(a);
                            for (u64 b : f.blocks)
                                for (u64 x = b; x < g_blocks[b].end && x < m.text_end; x += 4)
                                    if (x >= a)
                                        in[(x - m.base) / 4] = true;
                            funcs.push_back(std::move(f));
                            pass_added++;
                        }
                        boundary = false;
                    }
                }
                added += pass_added;
                if (!pass_added)
                    break;
            }
            coverage(covered, code);
            std::printf("sweep: %zu entries added; text coverage %zu of %zu code words (%.3f%%)\n", added, covered,
                        code, 100.0 * double(covered) / double(std::max<size_t>(code, 1)));
        }
        // what is left (uncovered.txt: "<pc> <word>"), for checking it is padding or data and not lost code
        if (FILE* uf = std::fopen((out / "uncovered.txt").string().c_str(), "w")) {
            for (const auto& m : g_mods) {
                std::vector<bool> in((m.text_end - m.base) / 4);
                for (auto& [b, bi] : g_blocks)
                    if (b >= m.base && b < m.text_end)
                        for (u64 a = b; a < bi.end && a < m.text_end; a += 4)
                            in[(a - m.base) / 4] = true;
                for (size_t i = 0; i < in.size(); i++)
                    if (const u32 w = Word(m.base + i * 4); w && !in[i])
                        std::fprintf(uf, "%llx %08x\n", (unsigned long long)(m.base + i * 4), w);
            }
            std::fclose(uf);
        }
    }
    // Data scans for code addresses no relocation or instruction names:
    // 1. Aligned 8-byte words outside text that already hold an address in text (the images are unrelocated, so a
    //    pointer normally shows up only as a RELATIVE relocation, which FindEntries made an entry): new entries.
    // 2. Relative-offset tables (the jump-table form): 32-bit words read from an address the code materialises,
    //    which as offsets from it land inside the referencing function. Each run of 2+ such words gives block
    //    starts of that function (splits, not entries: an entry would cut the function in two and send its own jumps
    //    through Dispatch); --enter-all makes them enterable like every block start.
    {
        size_t abs_new = 0;
        for (const auto& m : g_mods)
            for (u64 off = (m.text_end - m.base + 7) & ~7ull; off + 8 <= m.image.size(); off += 8) {
                u64 v;
                std::memcpy(&v, m.image.data() + off, 8);
                if (v && InText(v) && Word(v) != 0 && !g_entries.count(v)) {
                    g_entries.insert(v);
                    funcs.push_back(Discover(v));
                    abs_new++;
                }
            }
        // block -> functions holding it, for the referencing instruction's functions
        std::vector<std::pair<u64, u32>> starts;
        std::vector<std::pair<u64, u64>> span(funcs.size()); // [lowest block, highest block end)
        for (u32 i = 0; i < funcs.size(); i++) {
            span[i] = {~0ull, 0};
            for (u64 b : funcs[i].blocks) {
                starts.emplace_back(b, i);
                span[i].first = std::min(span[i].first, b);
                span[i].second = std::max(span[i].second, std::max(g_blocks[b].end, b + 4));
            }
        }
        std::sort(starts.begin(), starts.end());
        std::map<u32, std::vector<u64>> seeds;
        size_t tables = 0, words = 0;
        std::set<std::pair<u32, u64>> done; // (function, table) read already
        for (auto [site, table] : g_ref_sites) {
            const Module* m = nullptr;
            for (const auto& mm : g_mods)
                if (table >= mm.base && table < mm.base + mm.image.size())
                    m = &mm;
            if (!m || (table & 3))
                continue;
            auto it = std::upper_bound(starts.begin(), starts.end(), std::make_pair(site, ~0u));
            std::set<u32> owners;
            for (auto j = it; j != starts.begin();) {
                --j;
                if (site - j->first > 0x4000)
                    break;
                if (site < std::max(g_blocks[j->first].end, j->first + 4))
                    owners.insert(j->second);
            }
            for (u32 i : owners) {
                if (!done.emplace(i, table).second)
                    continue;
                std::vector<u64> got;
                for (u32 k = 0; k < 1024; k++) {
                    const u64 at = table + u64(k) * 4;
                    if (at + 4 > m->base + m->image.size())
                        break;
                    int32_t off;
                    std::memcpy(&off, m->image.data() + (at - m->base), 4);
                    const u64 t = table + u64(int64_t(off));
                    if ((t & 3) || !InText(t) || t < span[i].first || t >= span[i].second || Word(t) == 0)
                        break;
                    got.push_back(t);
                }
                // a switch's cases sit close together; a table whose targets spread wider is data that happened to
                // land inside a big function (it grew a few subsdk1 functions past 1 MB of C++ each)
                if (got.size() < 2 || *std::max_element(got.begin(), got.end()) -
                                          *std::min_element(got.begin(), got.end()) > 0x4000)
                    continue;
                tables++;
                for (u64 t : got)
                    if (!std::binary_search(funcs[i].blocks.begin(), funcs[i].blocks.end(), t) && !g_entries.count(t)) {
                        seeds[i].push_back(t);
                        words++;
                    }
            }
        }
        size_t grown = 0, rejected = 0, before_blocks = 0, after_blocks = 0;
        for (auto& [i, s] : seeds) {
            std::sort(s.begin(), s.end());
            s.erase(std::unique(s.begin(), s.end()), s.end());
            Function f = Discover(funcs[i].entry, s);
            // more than twice the blocks (and 512 more): the seeds led into code that isn't this function's
            if (f.blocks.size() > 2 * funcs[i].blocks.size() + 512) {
                rejected++;
                continue;
            }
            before_blocks += funcs[i].blocks.size();
            f.weight = funcs[i].weight;
            after_blocks += f.blocks.size();
            funcs[i] = std::move(f);
            grown++;
        }
        std::printf("data scans: %zu entries from absolute pointers in data; %zu relative tables inside their function, "
                    "%zu new block starts; %zu functions grown (%zu -> %zu blocks), %zu kept as they were (seeds "
                    "more than doubled them)\n",
                    abs_new, tables, words, grown, before_blocks, after_blocks, rejected);
    }
    size_t nblocks = 0;
    for (auto& f : funcs)
        nblocks += f.blocks.size();
    std::printf("%zu functions, %zu blocks (%zu unique)\n", funcs.size(), nblocks, g_blocks.size());

    // Profile weighting: samples are block-start pcs; credit every function containing them.
    std::map<std::string, double> unsupported_weight;
    if (!samples.empty()) {
        // interval map of block ranges -> owning functions
        std::vector<std::pair<u64, size_t>> starts;
        for (size_t i = 0; i < funcs.size(); i++)
            for (u64 b : funcs[i].blocks)
                starts.emplace_back(b, i);
        std::sort(starts.begin(), starts.end());
        double covered = 0;
        for (auto [pc, cnt] : samples) {
            auto it = std::upper_bound(starts.begin(), starts.end(), std::make_pair(pc, SIZE_MAX));
            bool hit = false;
            std::set<size_t> owners;
            // walk back over blocks starting at or before pc whose range contains it
            for (auto j = it; j != starts.begin();) {
                --j;
                if (pc - j->first > 0x4000)
                    break;
                const BlockInfo& bi = g_blocks[j->first];
                if (pc < bi.end && owners.insert(j->second).second) {
                    funcs[j->second].weight += cnt;
                    hit = true;
                    if (j->first == pc && !bi.supported)
                        for (auto& op : bi.unsupported_ops)
                            unsupported_weight[op] += cnt / bi.unsupported_ops.size();
                }
            }
            if (hit)
                covered += cnt;
        }
        std::printf("profile: %.0f samples, %.1f%% inside discovered functions\n", total_samples,
                    100.0 * covered / std::max(total_samples, 1.0));
        std::sort(funcs.begin(), funcs.end(), [](auto& x, auto& y) { return x.weight > y.weight; });
        // keep the hottest functions until `coverage` of the (attributed) weight is reached
        double sum = 0, acc = 0;
        for (auto& f : funcs)
            sum += f.weight;
        size_t keep = 0;
        while (keep < funcs.size() && funcs[keep].weight > 0 && acc < coverage * sum) {
            acc += funcs[keep].weight;
            keep++;
        }
        if (!all_funcs)
            funcs.resize(keep);
    }
    if (stats_only) {
        // Static coverage over every discovered block, weighted by guest instruction count.
        std::map<std::string, u64> ops;
        u64 total = 0, bad = 0;
        for (auto& [pc, bi] : g_blocks) {
            const u64 n = (std::max(bi.end, pc + 4) - pc) / 4;
            total += n;
            if (bi.supported)
                continue;
            bad += n;
            for (auto& op : bi.unsupported_ops)
                ops[op] += n;
        }
        std::printf("static: %llu instructions in %zu blocks, %.2f%% in unsupported blocks\n", total, g_blocks.size(),
                    100.0 * double(bad) / double(total));
        std::vector<std::pair<u64, std::string>> v;
        for (auto& [k, n] : ops)
            v.emplace_back(n, k);
        std::sort(v.rbegin(), v.rend());
        for (size_t i = 0; i < v.size() && i < 60; i++)
            std::printf("  %8llu %s\n", v[i].first, v[i].second.c_str());
        size_t listed = 0;
        for (auto& [pc, bi] : g_blocks)
            if (!bi.supported && listed++ < 40)
                std::printf("  unsupported block %llx (%s)\n", (unsigned long long)pc,
                            bi.unsupported_ops.empty() ? "?" : bi.unsupported_ops[0].c_str());
        return 0;
    }
    if (funcs.size() > max_funcs)
        funcs.resize(max_funcs);
    // A function whose first block cannot run natively would bounce between the JIT trap and the native exit.
    std::erase_if(funcs, [](const Function& f) { return !g_blocks[f.entry].supported; });
    std::sort(funcs.begin(), funcs.end(), [](auto& x, auto& y) { return x.entry < y.entry; });

    // --module: keep the functions whose words differ from the unpatched image (patched code, and new code in
    // padding the patches filled), then, until nothing changes, every function holding a block such a function jumps
    // to from outside itself (patched code that jumps back into the middle of another function).
    if (g_module) {
        const Module* mm = nullptr;
        for (const auto& m : g_mods)
            if (m.base == mua3patches::kMainLoadBase)
                mm = &m;
        auto changed = [&](const Function& f) {
            for (const auto& m : g_mods)
                if (code_modules.count(m.base) && f.entry >= m.base && f.entry < m.text_end)
                    return true;
            for (u64 b : f.blocks)
                for (u64 a = b; a < std::max(g_blocks[b].end, b + 4); a += 4)
                    if (a >= mm->base && a + 4 <= mm->base + main_unpatched.size() &&
                        std::memcmp(&main_unpatched[a - mm->base], &mm->image[a - mm->base], 4) != 0)
                        return true;
            return false;
        };
        std::vector<bool> keep(funcs.size());
        std::unordered_map<u64, std::vector<u32>> holders; // block -> functions holding it
        for (u32 k = 0; k < funcs.size(); k++)
            for (u64 b : funcs[k].blocks)
                holders[b].push_back(k);
        std::vector<u32> work;
        for (u32 k = 0; k < funcs.size(); k++)
            if (changed(funcs[k]))
                keep[k] = true, work.push_back(k);
        const size_t direct = work.size();
        while (!work.empty()) {
            const Function& f = funcs[work.back()];
            work.pop_back();
            const std::unordered_set<u64> own(f.blocks.begin(), f.blocks.end());
            for (u64 b : f.blocks)
                for (u64 t : g_blocks[b].succ)
                    if (!own.count(t) && !g_entries.count(t))
                        for (u32 h : holders[t])
                            if (!keep[h])
                                keep[h] = true, work.push_back(h);
        }
        std::vector<Function> kept;
        for (u32 k = 0; k < funcs.size(); k++)
            if (keep[k])
                kept.push_back(std::move(funcs[k]));
        funcs = std::move(kept);
        std::printf("module: %zu functions changed by the patches, %zu with the functions they jump into\n", direct,
                    funcs.size());
        if (FILE* mf = std::fopen((out / (module_name + ".funcs.txt")).string().c_str(), "w")) {
            for (const Function& f : funcs)
                std::fprintf(mf, "%llx\n", (unsigned long long)f.entry);
            std::fclose(mf);
        }
    }

    std::unordered_map<u64, u32> gen_index;
    for (u32 i = 0; i < funcs.size(); i++)
        gen_index[funcs[i].entry] = i;

    // Shards hold the functions of one 256 KB guest code window, named after it: adding or changing a function
    // only rewrites its own shard (and the table).
    std::filesystem::remove(out / "recomp_decls.h");
    size_t shard = 0, emitted_blocks = 0, unsupported_blocks = 0;
    std::ostringstream cur;
    std::set<u64> called, defined;
    std::set<std::string> written;
    u64 cur_bucket = ~0ull;
    u32 shard_ic = 0;                                 // inline cache sites of the shard being emitted
    std::vector<std::pair<std::string, u32>> ic_shards; // array name, site count
    auto ic_name = [](u64 bucket) { return Emitter::fmt("ic_%llx", bucket); };
    // MSVC compiles a function above ~380 KB of C++ with no optimisation at all (warning C4883) unless the file is
    // compiled with /d2OptimizeHugeFunctions, and that flag on a whole shard can need over 20 GB (shard 229). So a
    // function between kSplitMin and kSplitMax bytes goes to a file of its own, recomp_<shard>_<entry>.cpp, which the
    // builders compile with the flag when it is marked (hugeopt.txt, see below); bigger ones stay in their shard as
    // before. Its inline cache sites stay numbered in its shard's ic_<shard>[] array.
    constexpr size_t kSplitMin = 300'000, kSplitMax = 1'000'000;
    bool bucket_used = false;
    size_t split_funcs = 0, huge_marked = 0;
    // --cold-split: functions no profile saw run (weight 0) go to recomp_<shard>_0.cpp (no function lives at 0), and
    // the cold ones big enough for a file of their own get the same mark: the builders compile those files without
    // the SLP vectorizer, about 40% of clang's time on this code, and keep the profiled functions' flags as they are.
    // Only with profiles (without them every function would count as cold).
    static constexpr const char* kColdMark = "// mua3: cold";
    const bool split_cold = cold_split && !samples.empty() && !g_module;
    std::ostringstream cold;
    std::set<u64> cold_called;
    size_t hot_bytes = 0, cold_bytes = 0;
    auto flush = [&] {
        if (!bucket_used || g_module) // (a module is one file, written after the last function)
            return;
        bucket_used = false;
        const std::string name = Emitter::fmt("recomp_%llx.cpp", cur_bucket);
        written.insert(name);
        shard++;
        ChangedFile f(out / name);
        const std::string ic = ic_name(cur_bucket);
        f << "#include \"core/cpu/recomp/recomp_rt.h\"\n#pragma warning(disable : 4102 4189 4100)\nnamespace recomp {\n";
        f << "extern u64 " << ic << "[];\n";
        for (u64 c : called) // including functions defined further down this shard
            f << "void f_" << std::hex << c << std::dec << "(State& s);\n";
        f << cur.str();
        // the slots, and the count this shard was built with (checked against the table at startup)
        f << "alignas(64) u64 " << ic << "[" << std::max<u32>(shard_ic, 1) << "] = {};\nextern const u32 " << ic
          << "_n = " << shard_ic << ";\n}\n";
        ic_shards.emplace_back(ic, shard_ic);
        // the shard's functions no profile saw run, in a file of their own the builders compile more cheaply
        if (cold.tellp() > 0) {
            const std::string cname = Emitter::fmt("recomp_%llx_0.cpp", cur_bucket);
            written.insert(cname);
            ChangedFile cf(out / cname);
            cf << kColdMark << "\n#include \"core/cpu/recomp/recomp_rt.h\"\n#pragma warning(disable : 4102 4189 4100)\n"
                  "namespace recomp {\nextern u64 " << ic << "[];\n";
            for (u64 c : cold_called)
                cf << "void f_" << std::hex << c << std::dec << "(State& s);\n";
            cf << cold.str() << "}\n";
        }
        cold.str("");
        cold.clear();
        cold_called.clear();
        cur.str("");
        cur.clear();
        called.clear();
        defined.clear();
        shard_ic = 0;
    };
    std::vector<std::pair<u64, u64>> all_ranges;
    std::vector<std::tuple<u64, u32, u32, u64>> table; // entry, range_first, range_count, hash
    std::vector<std::pair<u64, u32>> resumes;           // pc, function index
    std::set<u64> disabled;                             // entry block failed to emit: not registered
    // Jumps that leave their function for a block that is no function's entry (block lists capped at kMaxBlocks,
    // gap-sweep entries that start in the middle of a bigger function): the target must be a resume point of the
    // functions holding it, or nothing could continue there (Run looks targets up in the entry/resume table).
    {
        size_t n = 0;
        for (const Function& f : funcs) {
            const std::unordered_set<u64> own(f.blocks.begin(), f.blocks.end());
            for (u64 b : f.blocks)
                for (u64 t : g_blocks[b].succ)
                    if (!own.count(t) && !g_entries.count(t) && g_ext_targets.insert(t).second)
                        n++;
        }
        std::printf("%zu jump targets outside their function become resume points\n", n);
    }
    // Functions that can be entered at all: not skipped, a supported first block, not a host C library routine
    // (those have no blocks of their own to resume in).
    auto emits_blocks = [&](const Function& f) {
        return g_blocks[f.entry].supported && !skip_funcs.count(f.entry) && !g_intrinsics.count(f.entry);
    };
    // --enter-all: every block start of an emitted function can be entered from Dispatch, so no register branch
    // (an unresolved switch, a pointer into the middle of a function) can reach code the table does not know. A block
    // the usual rules leave unenterable becomes a resume point of one function holding it: the coldest by profile
    // weight, then one that already has a resume switch, then the smallest.
    std::unordered_map<u64, u64> force_owner; // block -> entry of the function where it becomes a resume point
    auto resumes_of = [&](const Function& f) {
        // Resume points: call-return blocks (the JIT can come back into this function after a callee it ran), the
        // blocks after SVCs (a thread halted inside an SVC continues there), jump targets reached from elsewhere,
        // and the blocks --enter-all assigns to this function.
        // A function with an unrecognised switch: every block is a resume point (the switch's targets are unknown,
        // and the same code may also be reached from a function that split it off).
        // (loop heads are not resume points: without the JIT only a thread stop leaves at a back edge, and with
        // it the JIT runs from there; the extra entry edges into loops would cost the optimizer)
        std::vector<u64> resume;
        bool switchy = false;
        for (u64 b : f.blocks)
            switchy |= g_blocks[b].switch_like;
        auto own = [&](u64 r) { return std::binary_search(f.blocks.begin(), f.blocks.end(), r); };
        for (u64 b : f.blocks) {
            const auto fo = force_owner.find(b);
            for (const u64 r : {g_blocks[b].ret, g_blocks[b].svc_next, g_extra_resume.count(b) ? b : 0,
                                g_jt_targets.count(b) ? b : 0, g_ext_targets.count(b) ? b : 0, switchy ? b : 0,
                                fo != force_owner.end() && fo->second == f.entry ? b : 0})
                if (r && r != f.entry && own(r) && g_blocks[r].supported)
                    resume.push_back(r);
        }
        std::sort(resume.begin(), resume.end());
        resume.erase(std::unique(resume.begin(), resume.end()), resume.end());
        return resume;
    };
    // what the table will make enterable: the entries and resume points of every function that emits its blocks
    auto enterable_set = [&] {
        std::unordered_set<u64> e;
        for (const Function& f : funcs) {
            if (g_blocks[f.entry].supported && !skip_funcs.count(f.entry))
                e.insert(f.entry);
            if (emits_blocks(f))
                for (u64 r : resumes_of(f))
                    e.insert(r);
        }
        return e;
    };
    if (enter_all) {
        const auto t0 = std::chrono::steady_clock::now();
        const std::unordered_set<u64> before = enterable_set();
        // per block not yet enterable: the best owner so far (function index)
        std::unordered_map<u64, u32> best;
        size_t unique_blocks = 0;
        {
            std::unordered_set<u64> all;
            for (const Function& f : funcs)
                all.insert(f.blocks.begin(), f.blocks.end());
            unique_blocks = all.size();
        }
        std::vector<u32> has_resume(funcs.size(), 2); // cached: 2 = unknown
        auto rs = [&](u32 i) {
            if (has_resume[i] == 2)
                has_resume[i] = !resumes_of(funcs[i]).empty();
            return has_resume[i] == 1;
        };
        auto better_c = [&](u32 a, u32 b) {
            const Function &x = funcs[a], &y = funcs[b];
            if (x.weight != y.weight)
                return x.weight < y.weight;
            if (rs(a) != rs(b))
                return rs(a);
            return x.blocks.size() < y.blocks.size();
        };
        for (u32 i = 0; i < funcs.size(); i++) {
            if (!emits_blocks(funcs[i]))
                continue;
            for (u64 b : funcs[i].blocks) {
                if (before.count(b) || !g_blocks[b].supported)
                    continue;
                auto [it, fresh] = best.try_emplace(b, i);
                if (!fresh && better_c(i, it->second))
                    it->second = i;
            }
        }
        std::unordered_map<u32, size_t> per_owner;
        size_t in_hot = 0;
        for (auto [b, i] : best) {
            force_owner[b] = funcs[i].entry;
            per_owner[i]++;
            if (funcs[i].weight > 0)
                in_hot++;
        }
        std::printf("enter-all: %zu unique block starts, %zu enterable before, %zu become resume points in %zu "
                    "functions (%zu of them in %zu profiled functions) [%.1f s]\n",
                    unique_blocks, before.size(), best.size(), per_owner.size(), in_hot,
                    size_t(std::count_if(per_owner.begin(), per_owner.end(),
                                         [&](auto& p) { return funcs[p.first].weight > 0; })),
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
    }
    // Static check (not_enterable.txt, "<pc> <reason>"): known or possible indirect targets that Dispatch could not
    // enter. A release build should list none.
    {
        const std::unordered_set<u64> enterable = enterable_set();
        std::map<u64, std::string> bad;
        for (const Function& f : funcs) {
            for (u64 b : f.blocks) {
                if (enterable.count(b))
                    continue;
                if (!g_blocks[b].supported)
                    bad.try_emplace(b, "untranslatable block (exits to the JIT)");
                else if (enter_all)
                    bad.try_emplace(b, g_intrinsics.count(f.entry) ? "block of a C library routine run on the host"
                                                                   : "block only in functions that emit no blocks");
            }
        }
        for (u64 t : g_jt_targets)
            if (!enterable.count(t))
                bad.try_emplace(t, "jump table target");
        for (u64 e : g_entries)
            if (!enterable.count(e))
                bad.try_emplace(e, g_blocks.count(e) && !g_blocks[e].supported ? "entry with an untranslatable first block"
                                                                                : "entry not emitted");
        for (u64 pc : g_missing)
            if (InText(pc) && !enterable.count(pc))
                bad.try_emplace(pc, "pc from recomp_missing");
        if (FILE* nf = std::fopen((out / "not_enterable.txt").string().c_str(), "w")) {
            for (auto& [pc, why] : bad)
                std::fprintf(nf, "%llx %s\n", (unsigned long long)pc, why.c_str());
            std::fclose(nf);
        }
        std::map<std::string, size_t> by;
        for (auto& [pc, why] : bad)
            by[why]++;
        std::printf("not enterable: %zu (not_enterable.txt)\n", bad.size());
        for (auto& [why, n] : by)
            std::printf("  %zu %s\n", n, why.c_str());
    }
    for (u32 idx = 0; idx < funcs.size(); idx++) {
        const Function& f = funcs[idx];
        if ((f.entry >> 18) != cur_bucket) {
            flush();
            cur_bucket = f.entry >> 18;
        }
        bucket_used = true;
        defined.insert(f.entry);
        // the function's text: appended to the shard, or written to a file of its own (kSplitMin)
        std::ostringstream fo;
        std::set<u64> fcalled;
        std::ostream& shard_out = cur;
        {
        std::ostream& cur = fo;
        cur << "u8 ok_" << std::hex << f.entry << std::dec << ";\n";
        std::unordered_set<u64> blockset(f.blocks.begin(), f.blocks.end());
        // Blocks first: a block that fails to emit becomes an exit stub, and must not be the entry or a resume point.
        std::ostringstream body;
        Emitter em{body, f, blockset, gen_index};
        em.called = &fcalled;
        em.ic_count = &shard_ic;
        em.ic_array = ic_name(cur_bucket);
        em.Block(f.entry, g_blocks[f.entry]);
        for (u64 b : f.blocks) {
            const BlockInfo& bi = g_blocks[b];
            emitted_blocks++;
            unsupported_blocks += !bi.supported;
            if (b != f.entry)
                em.Block(b, bi);
        }
        // MSVC cannot compile a handful of functions even unoptimised: an empty stub (exits at once, so the JIT runs
        // it). Keeping the slot keeps every other function's index, so only this shard is rebuilt.
        const bool skip = skip_funcs.count(f.entry) != 0;
        if (!g_blocks[f.entry].supported || skip)
            disabled.insert(f.entry);
        if (skip)
            cur << "void f_" << std::hex << f.entry << std::dec << "(State& s) {}\n\n";
        // MSVC's optimizer crashes (internal compiler error) on a few functions: build those unoptimised.
        const bool noopt = !skip && noopt_funcs.count(f.entry) != 0;
        if (skip) {
        } else if (auto in = g_intrinsics.find(f.entry); in != g_intrinsics.end()) {
            cur << "void f_" << std::hex << f.entry << std::dec << "(State& s) {\n  if (!ok_" << std::hex << f.entry
                << std::dec << ") return;\n  Libc_" << in->second << "(s);\n  s.pc = s.x[30];\n}\n\n";
        } else {
        if (noopt)
            cur << "#pragma optimize(\"\", off)\n";
        // Guest accesses go through `gm`, the fastmem base cached in a local: a guest store may alias the State, so
        // s.mem would be read again after every store. For a few functions MSVC's optimizer then takes hours (a
        // 224-instruction copy loop in f_83c2ed0, shard 20f): those, listed in nogm.txt, keep reading s.mem.
        const bool nogm = nogm_funcs.count(f.entry) != 0;
        if (nogm)
            cur << "#define gm s.mem\n#define hp s.halt\n";
        cur << "void f_" << std::hex << f.entry << std::dec << "(State& s) {\n  if (!ok_" << std::hex << f.entry << std::dec
            << " || reinterpret_cast<u64>(_AddressOfReturnAddress()) < s.stack_limit) return;\n"
               // One count per function entry: all the runtime needs to tell a function that ran from one that refused
               // (RunNativeChain's progress check). A per-block count kept in a local cost ~10% of the hot functions'
               // instructions and spills (its write-backs and reloads around every call).
               "  s.icount++;\n  bool cbit = false;\n" << (nogm ? "" : "  u8* const gm = s.mem; volatile u32* const hp = s.halt;\n")
            << em.Declarations();
        // (see resumes_of) A patch module's functions take over from functions of mua3.exe whose resume points
        // were laid out by another analysis: every block of them can be entered.
        std::vector<u64> resume = resumes_of(f);
        if (g_module) {
            resume.clear();
            for (u64 b : f.blocks)
                if (b != f.entry && g_blocks[b].supported)
                    resume.push_back(b);
        }
        if (!resume.empty()) {
            cur << "  if (s.pc != 0x" << std::hex << f.entry << "ull) switch (s.pc) {\n";
            for (u64 r : resume) {
                cur << "  case 0x" << r << "ull: goto b_" << r << ";\n";
                resumes.emplace_back(r, idx);
            }
            cur << std::dec << "  default: return;\n  }\n";
        }
        cur << em.Expand(body.str()) << "}\n\n";
        if (nogm)
            cur << "#undef gm\n#undef hp\n";
        if (noopt)
            cur << "#pragma optimize(\"\", on)\n";
        }
        }
        const std::string text = fo.str();
        const bool is_cold = split_cold && f.weight <= 0 && !hugeopt_funcs.count(f.entry);
        (is_cold ? cold_bytes : hot_bytes) += text.size();
        if (!g_module && !skip_funcs.count(f.entry) && !noopt_funcs.count(f.entry) && !g_intrinsics.count(f.entry) &&
            text.size() > kSplitMin && text.size() <= kSplitMax) {
            const std::string name = Emitter::fmt("recomp_%llx", cur_bucket) + Emitter::fmt("_%llx.cpp", f.entry);
            written.insert(name);
            split_funcs++;
            ChangedFile sf(out / name);
            // The builders give /d2OptimizeHugeFunctions only to the files that start with kHugeMark: the functions
            // in hugeopt.txt, the ones a profile found hot. With it one file takes minutes (about 5 GB per MB);
            // without it a cold one compiles in seconds and runs unoptimised (under 0.1% of game time in ST010).
            if (hugeopt_funcs.count(f.entry)) {
                sf << "// mua3: optimise huge\n";
                huge_marked++;
            } else if (is_cold)
                sf << kColdMark << "\n";
            sf << "#include \"core/cpu/recomp/recomp_rt.h\"\n#pragma warning(disable : 4102 4189 4100)\nnamespace recomp {\n";
            sf << "extern u64 " << ic_name(cur_bucket) << "[];\n";
            for (u64 c : fcalled)
                sf << "void f_" << std::hex << c << std::dec << "(State& s);\n";
            sf << text << "}\n";
        } else if (is_cold) {
            cold << text;
            cold_called.insert(fcalled.begin(), fcalled.end());
        } else {
            shard_out << text;
            called.insert(fcalled.begin(), fcalled.end());
        }
        // verification ranges: merged [start, end) of all blocks
        std::vector<std::pair<u64, u64>> r;
        for (u64 b : f.blocks)
            r.emplace_back(b, std::max(g_blocks[b].end, b + 4));
        std::sort(r.begin(), r.end());
        std::vector<std::pair<u64, u64>> m;
        for (auto& x : r) {
            if (!m.empty() && x.first <= m.back().second)
                m.back().second = std::max(m.back().second, x.second);
            else
                m.push_back(x);
        }
        u64 h = 0xcbf29ce484222325ull;
        for (auto& x : m)
            for (u64 a = x.first; a < x.second && InText(a); a += 4)
                h = Fnv(h, Word(a));
        table.emplace_back(f.entry, u32(all_ranges.size()), u32(m.size()), h);
        all_ranges.insert(all_ranges.end(), m.begin(), m.end());
    }
    flush();
    if (g_module) {
        // The patch module: its functions, their verification ranges and resume points (the runtime checks each
        // function against guest memory before using it, as for mua3.exe's own table), the forwarding helpers and
        // the two exports (core/cpu/recomp/recomp_module.h).
        ChangedFile t(out / (module_name + ".cpp"));
        t << "#include \"core/cpu/recomp/recomp_rt.h\"\n#define RECOMP_MODULE_SHIM\n"
             "#include \"core/cpu/recomp/recomp_module.h\"\n#pragma warning(disable : 4102 4189 4100)\nnamespace recomp {\n";
        for (u64 c : called)
            t << "void f_" << std::hex << c << std::dec << "(State& s);\n";
        t << cur.str();
        t << "static u8* const kOk[] = {\n";
        for (auto& f : funcs)
            t << "&ok_" << std::hex << f.entry << ",\n" << std::dec;
        if (funcs.empty())
            t << "nullptr,\n";
        t << "};\nstatic const FuncEntry kFuncs[] = {\n";
        for (auto& [e, rf, rc, h] : table)
            t << "{0x" << std::hex << e << "ull, " << (disabled.count(e) ? std::string("nullptr") : "f_" + Emitter::fmt("%llx", e))
              << ", " << std::dec << rf << ", " << rc << ", 0x" << std::hex << h << "ull},\n" << std::dec;
        if (table.empty())
            t << "{0, nullptr, 0, 0, 0},\n";
        t << "};\nstatic const CodeRange kRanges[] = {\n";
        for (auto& [a, b] : all_ranges)
            t << "{0x" << std::hex << a << "ull, 0x" << b << "ull},\n" << std::dec;
        if (all_ranges.empty())
            t << "{0, 0},\n";
        t << "};\nstatic const ResumeEntry kResumes[] = {\n";
        for (auto& [pc, fi] : resumes)
            t << "{0x" << std::hex << pc << "ull, " << std::dec << fi << "},\n";
        if (resumes.empty())
            t << "{0, 0},\n";
        t << "};\nstatic const Table kModuleTable{kFuncs, " << table.size() << ", kRanges, " << all_ranges.size()
          << ", kOk, kResumes, " << resumes.size() << "};\n}\n"
          << "extern \"C\" __declspec(dllexport) const recomp::Table* RecompModuleTable() { return &recomp::kModuleTable; }\n";
        std::printf("module %s: %zu functions, %zu resume points, %zu blocks failed to emit\n", module_name.c_str(),
                    funcs.size(), resumes.size(), g_emit_failures);
        return 0;
    }
    std::printf("%zu big functions in files of their own (%zu..%zu bytes of C++), %zu of them to optimise\n", split_funcs,
                kSplitMin, kSplitMax, huge_marked);
    std::printf("C++: %.1f MB of profiled functions, %.1f MB of cold ones%s\n", hot_bytes / 1e6, cold_bytes / 1e6,
                split_cold ? " (in recomp_<shard>_0.cpp files and marked big files)" : "");
    for (const auto& e : std::filesystem::directory_iterator(out)) {
        const std::string n = e.path().filename().string();
        if (n.rfind("recomp_", 0) == 0 && n.ends_with(".cpp") && n != "recomp_table.cpp" && !written.count(n))
            std::filesystem::remove(e.path());
    }
    {
        ChangedFile t(out / "recomp_table.cpp");
        t << "#include \"core/cpu/recomp/recomp_rt.h\"\nnamespace recomp {\n";
        for (auto& f : funcs)
            t << "void f_" << std::hex << f.entry << "(State& s);\nextern u8 ok_" << f.entry << ";\n" << std::dec;
        t << "static u8* const kOk[] = {\n";
        for (auto& f : funcs)
            t << "&ok_" << std::hex << f.entry << ",\n" << std::dec;
        if (funcs.empty())
            t << "nullptr,\n";
        t << "};\nstatic const FuncEntry kFuncs[] = {\n";
        for (auto& [e, rf, rc, h] : table)
            t << "{0x" << std::hex << e << "ull, " << (disabled.count(e) ? std::string("nullptr") : "f_" + Emitter::fmt("%llx", e))
              << ", " << std::dec << rf << ", " << rc << ", 0x" << std::hex
              << h << "ull},\n"
              << std::dec;
        if (table.empty())
            t << "{0, nullptr, 0, 0, 0},\n";
        t << "};\nstatic const CodeRange kRanges[] = {\n";
        for (auto& [a, b] : all_ranges)
            t << "{0x" << std::hex << a << "ull, 0x" << b << "ull},\n" << std::dec;
        if (all_ranges.empty())
            t << "{0, 0},\n";
        t << "};\nstatic const ResumeEntry kResumes[] = {\n";
        for (auto& [pc, fi] : resumes)
            t << "{0x" << std::hex << pc << "ull, " << std::dec << fi << "},\n";
        if (resumes.empty())
            t << "{0, 0},\n";
        t << "};\nstatic const Table kTable{kFuncs, " << table.size() << ", kRanges, " << all_ranges.size()
          << ", kOk, kResumes, " << resumes.size() << "};\nconst Table& GetTable() { return kTable; }\n";
        // inline cache slots of every shard (recomp_ic.cpp clears them, checks the counts at startup)
        for (auto& [ic, n] : ic_shards)
            t << "extern u64 " << ic << "[];\nextern const u32 " << ic << "_n;\n";
        t << "const IcShard kIcShards[] = {\n";
        u64 ic_total = 0;
        for (auto& [ic, n] : ic_shards) {
            t << "{" << ic << ", &" << ic << "_n, " << n << "},\n";
            ic_total += n;
        }
        if (ic_shards.empty())
            t << "{nullptr, nullptr, 0},\n";
        t << "};\nconst u32 kIcShardCount = " << ic_shards.size() << ";\n}\n";
        std::printf("%llu inline-cached call sites\n", (unsigned long long)ic_total);
    }
    std::printf("%zu blocks failed to emit\n", g_emit_failures);
    std::printf("%zu C library routines run on the host\n", g_intrinsics.size());
    std::printf("%zu resume points\n", resumes.size());
    std::sort(g_unresolved_br.begin(), g_unresolved_br.end());
    g_unresolved_br.erase(std::unique(g_unresolved_br.begin(), g_unresolved_br.end()), g_unresolved_br.end());
    std::printf("%zu jump tables resolved (%zu targets, %zu read up to the next reference), %zu PLT stubs bound to "
                "their import, %zu register branches unresolved\n",
                g_jump_tables, g_jump_targets, g_jt_unbounded, g_plt_bound, g_unresolved_br.size());
    if (FILE* uf = std::fopen((out / "unresolved_br.txt").string().c_str(), "w")) {
        for (u64 a : g_unresolved_br)
            std::fprintf(uf, "%llx\n", (unsigned long long)a);
        std::fclose(uf);
    }
    std::printf("emitted %zu functions, %zu blocks (%zu exit to the JIT) in %zu shards\n", funcs.size(),
                emitted_blocks, unsupported_blocks, shard);
    if (!unsupported_weight.empty()) {
        std::vector<std::pair<double, std::string>> v;
        for (auto& [k, w] : unsupported_weight)
            v.emplace_back(w, k);
        std::sort(v.rbegin(), v.rend());
        std::printf("unsupported opcodes by profile weight (%% of samples):\n");
        for (size_t i = 0; i < v.size() && i < 40; i++)
            std::printf("  %6.2f%% %s\n", 100.0 * v[i].first / total_samples, v[i].second.c_str());
    }
    return 0;
}
