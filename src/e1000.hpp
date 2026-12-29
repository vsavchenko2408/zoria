// Драйвер Intel 82540EM (e1000) — мережева карта, яку емулює QEMU.
// На SL500 її немає; вона потрібна, щоб перевіряти мережевий стек у віртуальній машині.
#pragma once
#include "netdev.hpp"

namespace e1000 {

net::Device* probe();   // знайти і запустити карту; nullptr, якщо її немає

} // namespace e1000
