// Командна оболонка ядра: читає рядок з клавіатури і виконує команди.
#pragma once

namespace shell {

void start();            // привітання і перше запрошення
void on_key(int key);    // обробити одну натиснуту клавішу

} // namespace shell
