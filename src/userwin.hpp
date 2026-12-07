// Вікна програм користувача: програма малює у свій буфер, а ядро показує
// його у вікні і передає їй події миші та клавіатури.
#pragma once
#include <stdint.h>

namespace proc { struct Process; }

namespace userwin {

int64_t create(proc::Process* p, uint64_t title, uint64_t w, uint64_t h);
int64_t present(proc::Process* p, uint64_t pixels, uint64_t x, uint64_t y, uint64_t w, uint64_t h);
int64_t next_event(proc::Process* p, uint64_t out, int64_t timeout_ms);
void destroy(proc::Process* p);   // також під час прибирання завершеної програми

} // namespace userwin
