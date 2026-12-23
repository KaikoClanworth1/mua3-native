// What other services need from the socket service (services/bsd.cpp).
#pragma once
#include "common/common.h"

namespace hle {

// The host socket behind one of the game's socket descriptors (false: no such descriptor).
bool BsdHostSocket(s32 fd, u64& host_socket);

} // namespace hle
