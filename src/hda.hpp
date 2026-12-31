// Звук: Intel High Definition Audio (на SL500 — контролер ICH9 і кодек Conexant).
// Драйвер сам знаходить у кодеку шлях від перетворювача (DAC) до динаміків і навушників.
// Звук завжди 48 кГц, 16 біт, стерео; програми пишуть у спільну чергу, потік "sound" подає її карті.
#pragma once
#include <stdint.h>

namespace hda {

void start();                         // знайти контролер і запустити потік "sound" (у фоні)
void resume();                        // після сну: контролер і кодек — знову
bool ready();                         // звук працює

// Додати звук (пари 16-бітних семплів: лівий, правий) у чергу. Повертає, скільки байтів узято;
// чекає, поки звільниться місце. owner — хто пише (номер потоку): дві програми одночасно не грають.
int64_t write(const void* data, uint64_t len, uint32_t owner);

int  volume();                        // 0..100
void set_volume(int v);
void beep(int hz, int ms);            // тон (синус) — для перевірки

// Мікрофон: записане (48 кГц, 16 біт, стерео). Перший виклик вмикає запис; чекає до секунди.
// Якщо 2 с ніхто не читає — мікрофон вимикається сам.
int64_t read(void* data, uint64_t len, uint32_t owner, bool wait = true);   // wait=false — лише що вже є
void stop_recording(uint32_t owner);
bool can_record();
bool muted();
void set_muted(bool m);

// Для команди sound: що знайдено.
struct Info {
    bool controller;                  // контролер HDA є
    bool ready;                       // кодек налаштовано, звук іде
    uint32_t pci_id;                  // vendor | device << 16
    uint32_t codec_id;                // vendor << 16 | device (0x14F1.... — Conexant)
    int outputs;                      // скільки виходів (динамік, навушники...) підключено
    char out_desc[96];                // "speaker(nid 0x1f) headphones(nid 0x19)"
    char in_desc[48];                 // "built-in mic"
    bool can_record;
    const char* problem;              // чому не вийшло
};
Info info();

} // namespace hda
