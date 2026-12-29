#!/usr/bin/env python3
"""Зібрати додаткові літери шрифту (tools/font_ext.txt) у заголовки C для програм і ядра.

    python3 tools/mkfont.py            -> user/lib/font_ext.h і src/font_ext.hpp
    python3 tools/mkfont.py --preview  -> показати всі літери в терміналі

Кодова сторінка Zoria: байт 0x80 + N — це N-та літера з font_ext.txt.
"""
import os, re, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def load_basic():
    s = open(os.path.join(ROOT, "user/lib/font8x8.h"), encoding="utf-8").read()
    rows = re.findall(r"\{\s*(0x[^}]*)\},\s*// U\+00([0-9A-F]{2})", s)
    return {int(c, 16): [int(x, 16) for x in r.split(",")] for r, c in rows}


def load_ext(basic):
    lines = [l.rstrip("\n") for l in open(os.path.join(ROOT, "tools/font_ext.txt"), encoding="utf-8")]
    glyphs, i = [], 0
    while i < len(lines):
        l = lines[i].strip()
        i += 1
        if not l or l.startswith("#") and not set(l) <= set("#."):
            continue
        m = re.match(r"U\+([0-9A-Fa-f]{4})(?:\s+=(.))?$", l)
        if not m:
            sys.exit(f"font_ext.txt: незрозумілий рядок {i}: {l!r}")
        cp = int(m.group(1), 16)
        if m.group(2):
            glyphs.append((cp, basic[ord(m.group(2))]))
            continue
        rows = []
        for _ in range(8):
            r = lines[i]
            i += 1
            if len(r) != 8 or set(r) - set("#."):
                sys.exit(f"font_ext.txt: рядок {i} має бути 8 символів з '#' і '.': {r!r}")
            rows.append(sum(1 << b for b, ch in enumerate(r) if ch == "#"))
        glyphs.append((cp, rows))
    if len(glyphs) > 128:
        sys.exit("забагато літер: кодова сторінка має лише 128 місць")
    if len({cp for cp, _ in glyphs}) != len(glyphs):
        sys.exit("одна літера описана двічі")
    return glyphs


def emit(glyphs, path, guard):
    out = [f"// Створено tools/mkfont.py з tools/font_ext.txt — не редагуйте вручну.",
           f"// Додаткові літери 8x8 (кирилиця, латиниця з діакритикою, знаки), намальовані для Zoria.",
           f"#ifndef {guard}", f"#define {guard}",
           f"#define ZFONT_EXT_COUNT {len(glyphs)}",
           "static const unsigned short zfont_ext_cp[ZFONT_EXT_COUNT] = {"]
    for k in range(0, len(glyphs), 12):
        out.append("    " + ", ".join(f"0x{cp:04X}" for cp, _ in glyphs[k:k + 12]) + ",")
    out.append("};")
    out.append("static const unsigned char zfont_ext[ZFONT_EXT_COUNT][8] = {")
    for cp, rows in glyphs:
        out.append("    {" + ", ".join(f"0x{r:02X}" for r in rows) + f"}},   // U+{cp:04X} {chr(cp)}")
    out += ["};", "#endif", ""]
    open(os.path.join(ROOT, path), "w", encoding="utf-8").write("\n".join(out))


def main():
    basic = load_basic()
    glyphs = load_ext(basic)
    if "--preview" in sys.argv:
        for k in range(0, len(glyphs), 10):
            part = glyphs[k:k + 10]
            print("  ".join(f"{chr(cp)}       " for cp, _ in part))
            for r in range(8):
                print("  ".join("".join("#" if rows[r] >> b & 1 else "." for b in range(8)) for _, rows in part))
            print()
        return
    emit(glyphs, "user/lib/font_ext.h", "ZORIA_FONT_EXT_H")
    emit(glyphs, "src/font_ext.hpp", "ZORIA_KFONT_EXT_HPP")
    print(f"{len(glyphs)} glyphs")


if __name__ == "__main__":
    main()
