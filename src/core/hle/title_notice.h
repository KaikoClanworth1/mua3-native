// Title screen with a mod that adds heroes: its "new hero" notice waits for the game's text window (title_notice.cpp).
#pragma once
#include "common/common.h"

namespace core {
class Memory;
}
namespace kernel {
class Kernel;
}

namespace hle::title_notice {
void Install(core::Memory& mem, kernel::Kernel& kernel, u64 main_base);
}
