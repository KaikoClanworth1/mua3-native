#pragma once
// Patch modules (exefs mods, docs/mods.md): a DLL holding the recompiled versions of the guest functions a mod's
// code patches change, built on the player's PC by recomp.exe --module and the setup's compiler.
//
// The module's code is ordinary generated code (recomp_rt.h), but it lives outside mua3.exe: it calls the runtime's
// out-of-line helpers through a table of pointers mua3.exe hands it (no exports, no import library), and every call
// to a function outside the module goes through Dispatch. The DLL exports two functions:
//   extern "C" const recomp::Table* RecompModuleTable();          the module's functions, ranges and resume points
//   extern "C" int RecompModuleInit(const recomp::ModuleApi*);   0 when the API version does not match
//
// The list below is every out-of-line function recomp_rt.h declares that generated code can call. A module built
// against another list fails to link (a missing helper) or is refused at load (kModuleApiVersion).
#include "core/cpu/recomp/recomp_rt.h"

#define RECOMP_MODULE_API(X)                                                                                         \
    X(void, Svc, (State & s, u32 imm), (s, imm))                                                                      \
    X(u64, Cntpct, (State & s), (s))                                                                                  \
    X(void, Barrier, (), ())                                                                                          \
    X(u8, ExRead8, (State & s, u64 a), (s, a))                                                                        \
    X(u16, ExRead16, (State & s, u64 a), (s, a))                                                                      \
    X(u32, ExRead32, (State & s, u64 a), (s, a))                                                                      \
    X(u64, ExRead64, (State & s, u64 a), (s, a))                                                                      \
    X(V128, ExRead128, (State & s, u64 a), (s, a))                                                                    \
    X(u32, ExWrite8, (State & s, u64 a, u8 v), (s, a, v))                                                             \
    X(u32, ExWrite16, (State & s, u64 a, u16 v), (s, a, v))                                                           \
    X(u32, ExWrite32, (State & s, u64 a, u32 v), (s, a, v))                                                           \
    X(u32, ExWrite64, (State & s, u64 a, u64 v), (s, a, v))                                                           \
    X(u32, ExWrite128, (State & s, u64 a, V128 v), (s, a, v))                                                         \
    X(void, ClearExclusive, (State & s), (s))                                                                         \
    X(u32, FPRoundInt32, (State & s, u32 a, u8 r, bool e), (s, a, r, e))                                              \
    X(u64, FPRoundInt64, (State & s, u64 a, u8 r, bool e), (s, a, r, e))                                              \
    X(u32, FPRecipEstimate32, (State & s, u32 a), (s, a))                                                             \
    X(u64, FPRecipEstimate64, (State & s, u64 a), (s, a))                                                             \
    X(u32, FPRSqrtEstimate32, (State & s, u32 a), (s, a))                                                             \
    X(u64, FPRSqrtEstimate64, (State & s, u64 a), (s, a))                                                             \
    X(u32, FPRecipStepFused32, (State & s, u32 a, u32 b), (s, a, b))                                                  \
    X(u64, FPRecipStepFused64, (State & s, u64 a, u64 b), (s, a, b))                                                  \
    X(u32, FPRSqrtStepFused32, (State & s, u32 a, u32 b), (s, a, b))                                                  \
    X(u64, FPRSqrtStepFused64, (State & s, u64 a, u64 b), (s, a, b))                                                  \
    X(u32, FPRecipExponent32, (State & s, u32 a), (s, a))                                                             \
    X(u64, FPRecipExponent64, (State & s, u64 a), (s, a))                                                             \
    X(u32, FPHalfToSingle, (State & s, u16 a, u8 r), (s, a, r))                                                       \
    X(u64, FPHalfToDouble, (State & s, u16 a, u8 r), (s, a, r))                                                       \
    X(u16, FPSingleToHalf, (State & s, u32 a, u8 r), (s, a, r))                                                       \
    X(u16, FPDoubleToHalf, (State & s, u64 a, u8 r), (s, a, r))                                                       \
    X(u64, FPToFixed32, (State & s, u32 a, int i, u8 f, bool u, u8 r), (s, a, i, f, u, r))                            \
    X(u64, FPToFixed64, (State & s, u64 a, int i, u8 f, bool u, u8 r), (s, a, i, f, u, r))                            \
    X(void, Libc_memcpy, (State & s), (s))                                                                            \
    X(void, Libc_memmove, (State & s), (s))                                                                           \
    X(void, Libc_memset, (State & s), (s))                                                                            \
    X(void, Libc_memcmp, (State & s), (s))                                                                            \
    X(void, Libc_strlen, (State & s), (s))                                                                            \
    X(void, Libc_strcmp, (State & s), (s))                                                                            \
    X(void, Libc_strncmp, (State & s), (s))                                                                           \
    X(void, Libc_memchr, (State & s), (s))                                                                            \
    X(void, Libc_strchr, (State & s), (s))                                                                            \
    X(void, Dispatch, (State & s), (s))                                                                               \
    X(V128, AESEncryptSingleRound, (V128 a), (a))                                                                     \
    X(V128, AESDecryptSingleRound, (V128 a), (a))                                                                     \
    X(V128, AESMixColumns, (V128 a), (a))                                                                             \
    X(V128, AESInverseMixColumns, (V128 a), (a))                                                                     \
    X(void, Undefined, (State & s), (s))
// (Undefined: the game's own udf #0 padding after calls that never return, a few hundred spots, which a patched
// function can contain. It never runs; if it did, mua3.exe's Undefined stops and logs the game exactly as an
// undefined instruction in the main build does, not silently.)

namespace recomp {

// Bump when the list or State changes: an older module is refused (and rebuilt) instead of running with a wrong ABI.
constexpr u32 kModuleApiVersion = 2; // 2: Undefined

struct ModuleApi {
    u32 version;
    u32 size; // sizeof(ModuleApi)
#define RECOMP_API_FIELD(ret, name, params, args) ret(*name) params;
    RECOMP_MODULE_API(RECOMP_API_FIELD)
#undef RECOMP_API_FIELD
};

// mua3.exe: the table of the runtime's own functions.
inline ModuleApi MakeModuleApi() {
    ModuleApi a{};
    a.version = kModuleApiVersion;
    a.size = sizeof(ModuleApi);
#define RECOMP_API_FILL(ret, name, params, args) a.name = &recomp::name;
    RECOMP_MODULE_API(RECOMP_API_FILL)
#undef RECOMP_API_FILL
    return a;
}

using ModuleTableFn = const Table* (*)();
using ModuleInitFn = int (*)(const ModuleApi*);

} // namespace recomp

// A patch module (recomp.exe --module writes `#define RECOMP_MODULE_SHIM` before including this header in the one
// file of the module): the helpers, forwarding to mua3.exe's, and the init export.
#ifdef RECOMP_MODULE_SHIM
namespace recomp {
static const ModuleApi* g_module_api = nullptr;
#define RECOMP_API_SHIM(ret, name, params, args) \
    ret name params { return g_module_api->name args; }
RECOMP_MODULE_API(RECOMP_API_SHIM)
#undef RECOMP_API_SHIM
// Generated code never uses these in a module (no inline caches), but recomp_rt.h declares them.
const Table& GetTable();
} // namespace recomp
extern "C" __declspec(dllexport) int RecompModuleInit(const recomp::ModuleApi* api) {
    if (!api || api->version != recomp::kModuleApiVersion || api->size != sizeof(recomp::ModuleApi))
        return 0;
    recomp::g_module_api = api;
    return 1;
}
#endif
