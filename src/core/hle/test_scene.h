// Test aid: plays a chosen scripted scene in place of the next one (test_scene.cpp).
#pragma once
#include "common/common.h"

namespace core {
class Memory;
}
namespace kernel {
class Kernel;
}

namespace hle::test_scene {
void Install(core::Memory& mem, kernel::Kernel& kernel, u64 main_base);
}
