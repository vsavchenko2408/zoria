// Об'єктна оболонка: конвеєри таблиць ("ls /home | where size > 1MB | sort -size | first 5").
#pragma once

namespace oshell {

bool handles(const char* line);              // це конвеєр об'єктів (або nets / mounts)?
void run(const char* line, const char* cwd);

} // namespace oshell
