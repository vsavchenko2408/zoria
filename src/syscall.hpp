// Обробник системних викликів (int 0x80). Номери — в abi/syscalls.h.
#pragma once
#include "cpu.hpp"

namespace syscall {

void dispatch(InterruptFrame* frame);

} // namespace syscall
