// Android: parts of the runtime that are not ported yet, as the smallest thing that lets the rest run.
#include <span>

#include "common/common.h"
#include "core/hle/ldn_net.h"
#include "core/hle/mods_exefs.h"
#include "common/profiler.h"
#include "core/hle/service.h"

namespace common {
// (the sampling profiler walks x64 stacks: simpleperf does this on Android)
void StartSamplingProfiler(void*, const char*, int, int) {}
} // namespace common

namespace hle {

// LAN play (services/ldn.cpp, services/bsd.cpp: Winsock): the services are not registered, so the game finds no
// local network. TODO: port to BSD sockets.
void RegisterLdn(ServiceManager&) {}
void RegisterBsd(ServiceManager&) {}

namespace ldn_net {
u32 LanIp() { return 0x7F000001; }
u32 LanMask() { return 0xFF000000; }
u32 LanBroadcast() { return 0; }
bool Loopback() { return true; }
void MacFor(u32 ip, u8* mac) {
    mac[0] = 2, mac[1] = 0;
    mac[2] = u8(ip >> 24), mac[3] = u8(ip >> 16), mac[4] = u8(ip >> 8), mac[5] = u8(ip);
}
} // namespace ldn_net

namespace mods {
// Code mods (exefs IPS patches). On Windows each needs its functions recompiled; here the game's code runs as it
// is, so applying the patches to memory is all it will take. TODO: apply them (core/ips.h).
void ApplyExefs(core::Memory&, cpu::CoreFactory&, u64, u64, u64, std::span<const u8>, const fs::path&) {}
} // namespace mods

} // namespace hle
