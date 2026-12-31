// Запис картинки у файл PNG (24 біти, зі стисненням deflate).
#pragma once
#include <stdint.h>

namespace png {

// Пікселі 0x00RRGGBB рядок за рядком (w*h). Повертає true, якщо файл записано.
bool save(const char* path, const uint32_t* px, int w, int h);

} // namespace png
