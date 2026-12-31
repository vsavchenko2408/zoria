// Запис PNG (для знімків екрана). Стиснення deflate: LZ77 (вікно 32 КБ, хеш-ланцюжки) і
// фіксовані коди Хаффмана (RFC 1951, 3.2.6); фільтри рядків PNG None/Sub/Up — який дає менше.
#include "png.hpp"
#include "heap.hpp"
#include "vfs.hpp"

extern "C" void* memset(void*, int, size_t);

namespace png {
namespace {

struct Bits {
    uint8_t* out; uint64_t pos = 0, cap; uint32_t acc = 0; int n = 0;
    void put(uint32_t v, int bits) {                       // молодшими бітами вперед
        acc |= v << n; n += bits;
        while (n >= 8) { if (pos < cap) out[pos] = uint8_t(acc); ++pos; acc >>= 8; n -= 8; }
    }
    void put_rev(uint32_t code, int bits) {                // коди Хаффмана — старшим бітом вперед
        uint32_t r = 0;
        for (int i = 0; i < bits; ++i) r |= ((code >> i) & 1) << (bits - 1 - i);
        put(r, bits);
    }
    void flush() { if (n) put(0, 8 - n); }
};

void lit(Bits& b, int v) {
    if (v < 144) b.put_rev(0x30 + v, 8);
    else if (v < 256) b.put_rev(0x190 + v - 144, 9);
    else if (v < 280) b.put_rev(v - 256, 7);
    else b.put_rev(0xC0 + v - 280, 8);
}

const uint16_t kLenBase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
const uint8_t kLenExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
const uint16_t kDistBase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073,
                                4097, 6145, 8193, 12289, 16385, 24577};
const uint8_t kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

void match(Bits& b, int len, int dist) {
    int i = 28;
    while (kLenBase[i] > len) --i;
    lit(b, 257 + i);
    if (kLenExtra[i]) b.put(uint32_t(len - kLenBase[i]), kLenExtra[i]);
    int d = 29;
    while (kDistBase[d] > dist) --d;
    b.put_rev(uint32_t(d), 5);
    if (kDistExtra[d]) b.put(uint32_t(dist - kDistBase[d]), kDistExtra[d]);
}

void deflate(Bits& b, const uint8_t* in, uint64_t n) {
    constexpr int kHash = 1 << 15, kWin = 1 << 15;
    auto* head = static_cast<int32_t*>(heap::alloc(kHash * 4));
    auto* prev = static_cast<int32_t*>(heap::alloc(kWin * 4));
    for (int i = 0; i < kHash; ++i) head[i] = -1;
    b.put(1, 1); b.put(1, 2);                              // останній блок, фіксовані коди
    auto hash = [&](uint64_t p) { return int(((in[p] << 10) ^ (in[p + 1] << 5) ^ in[p + 2]) & (kHash - 1)); };
    auto insert = [&](uint64_t p) { const int h = hash(p); prev[p & (kWin - 1)] = head[h]; head[h] = int32_t(p); };
    uint64_t p = 0;
    while (p < n) {
        int best = 0, dist = 0;
        if (p + 3 <= n) {
            int32_t c = head[hash(p)];
            const uint64_t maxlen = n - p < 258 ? n - p : 258;
            for (int chain = 0; chain < 12 && c >= 0 && p - uint64_t(c) <= uint64_t(kWin - 1); ++chain) {
                const uint8_t* a = in + c; const uint8_t* q = in + p;
                if (a[best] == q[best]) {
                    int l = 0;
                    while (uint64_t(l) < maxlen && a[l] == q[l]) ++l;
                    if (l > best) { best = l; dist = int(p - uint64_t(c)); if (uint64_t(l) == maxlen) break; }
                }
                const int32_t nx = prev[c & (kWin - 1)];
                if (nx >= c) break;
                c = nx;
            }
        }
        if (best >= 3) {
            match(b, best, dist);
            for (int k = 0; k < best; ++k) { if (p + 3 <= n) insert(p); ++p; }
        } else {
            lit(b, in[p]);
            if (p + 3 <= n) insert(p);
            ++p;
        }
    }
    lit(b, 256);
    b.flush();
    heap::free(head); heap::free(prev);
}

uint32_t g_crc_table[256];
void crc_init() {
    if (g_crc_table[1]) return;
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
        g_crc_table[i] = c;
    }
}
uint32_t crc(const uint8_t* p, uint64_t n) {
    uint32_t c = 0xFFFFFFFF;
    for (uint64_t i = 0; i < n; ++i) c = g_crc_table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return ~c;
}
void be32(uint8_t* p, uint32_t v) { p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v); }

} // namespace

bool save(const char* path, const uint32_t* px, int w, int h) {
    if (w <= 0 || h <= 0) return false;
    crc_init();
    const uint64_t row = uint64_t(w) * 3 + 1, raw_n = row * uint64_t(h);
    auto* raw = static_cast<uint8_t*>(heap::alloc(raw_n));
    auto* line = static_cast<uint8_t*>(heap::alloc(uint64_t(w) * 3 * 2));
    if (!raw || !line) return false;
    uint8_t* cur = line;
    uint8_t* up = line + w * 3;
    memset(up, 0, size_t(w) * 3);
    for (int y = 0; y < h; ++y) {
        const uint32_t* s = px + uint64_t(y) * uint64_t(w);
        for (int x = 0; x < w; ++x) { cur[x * 3] = uint8_t(s[x] >> 16); cur[x * 3 + 1] = uint8_t(s[x] >> 8); cur[x * 3 + 2] = uint8_t(s[x]); }
        // Фільтр: найменша сума |значень| (евристика з libpng).
        uint64_t sum[3] = {0, 0, 0};
        for (int i = 0; i < w * 3; ++i) {
            const int a = i >= 3 ? cur[i - 3] : 0;
            sum[0] += cur[i] < 128 ? cur[i] : 256 - cur[i];
            const uint8_t s1 = uint8_t(cur[i] - a), s2 = uint8_t(cur[i] - up[i]);
            sum[1] += s1 < 128 ? s1 : 256 - s1;
            sum[2] += s2 < 128 ? s2 : 256 - s2;
        }
        const int f = sum[1] < sum[0] ? (sum[2] < sum[1] ? 2 : 1) : (sum[2] < sum[0] ? 2 : 0);
        uint8_t* o = raw + uint64_t(y) * row;
        o[0] = uint8_t(f);
        for (int i = 0; i < w * 3; ++i) {
            const int a = i >= 3 ? cur[i - 3] : 0;
            o[1 + i] = f == 0 ? cur[i] : f == 1 ? uint8_t(cur[i] - a) : uint8_t(cur[i] - up[i]);
        }
        uint8_t* t = up; up = cur; cur = t;
    }
    heap::free(line);

    const uint64_t cap = raw_n + raw_n / 4 + 1024;
    auto* out = static_cast<uint8_t*>(heap::alloc(cap));
    if (!out) { heap::free(raw); return false; }
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    for (int i = 0; i < 8; ++i) out[i] = sig[i];
    uint64_t pos = 8;
    // IHDR
    be32(out + pos, 13); pos += 4;
    uint8_t* ih = out + pos;
    ih[0] = 'I'; ih[1] = 'H'; ih[2] = 'D'; ih[3] = 'R';
    be32(ih + 4, uint32_t(w)); be32(ih + 8, uint32_t(h));
    ih[12] = 8; ih[13] = 2; ih[14] = 0; ih[15] = 0; ih[16] = 0;
    be32(ih + 17, crc(ih, 17)); pos += 21;
    // IDAT: zlib = заголовок + deflate + Adler-32
    const uint64_t len_at = pos; pos += 4;
    uint8_t* id = out + pos;
    id[0] = 'I'; id[1] = 'D'; id[2] = 'A'; id[3] = 'T';
    id[4] = 0x78; id[5] = 0x01;
    Bits b{out + pos + 6, 0, cap - pos - 16};
    deflate(b, raw, raw_n);
    uint32_t s1 = 1, s2 = 0;
    for (uint64_t i = 0; i < raw_n; ++i) { s1 += raw[i]; if (s1 >= 65521) s1 -= 65521; s2 += s1; if (s2 >= 65521) s2 -= 65521; }
    heap::free(raw);
    if (b.pos > b.cap) { heap::free(out); return false; }
    const uint64_t zlen = 2 + b.pos + 4;
    be32(id + 6 + b.pos, (s2 << 16) | s1);
    be32(out + len_at, uint32_t(zlen));
    be32(id + 4 + zlen, crc(id, 4 + zlen));
    pos += 4 + zlen + 4;
    // IEND
    be32(out + pos, 0); out[pos + 4] = 'I'; out[pos + 5] = 'E'; out[pos + 6] = 'N'; out[pos + 7] = 'D';
    be32(out + pos + 8, crc(out + pos + 4, 4)); pos += 12;

    bool ok = false;
    vfs::Entry e;
    if (vfs::stat(path, e) ? vfs::truncate(path) : vfs::create(path))
        ok = vfs::write(path, 0, out, pos) == int64_t(pos);
    heap::free(out);
    return ok;
}

} // namespace png
