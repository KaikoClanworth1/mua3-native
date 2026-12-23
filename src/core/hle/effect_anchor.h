// Effects attached to a character or object: no crash when their anchor has no position (effect_anchor.cpp).
#pragma once
#include "common/common.h"

namespace core {
class Memory;
}
namespace kernel {
class Kernel;
}

namespace hle::effects {
void Install(core::Memory& mem, kernel::Kernel& kernel, u64 main_base);
}
