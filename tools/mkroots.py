#!/usr/bin/env python3
"""Зібрати сховище кореневих сертифікатів Zoria з файлу PEM (наприклад, cacert.pem
з пакета certifi — це список Mozilla).

    python3 tools/mkroots.py cacert.pem initrd/etc/roots.bin

Формат roots.bin (усе big-endian):
    "ZROOTS1\\n"
    повторюється: u16 довжина назви, назва (DER Name суб'єкта),
                  u16 довжина ключа, ключ (DER SubjectPublicKeyInfo),
                  u16 довжина підпису людською мовою, мітка (UTF-8)
Потрібен лише стандартний Python, без додаткових пакетів.
"""
import base64, re, struct, sys


def tlv(buf, pos):
    """Повертає (тег, початок значення, кінець значення, кінець цілого елемента)."""
    tag = buf[pos]
    n = buf[pos + 1]
    p = pos + 2
    if n & 0x80:
        k = n & 0x7F
        n = int.from_bytes(buf[p:p + k], "big")
        p += k
    return tag, p, p + n, p + n


def children(buf, start, end):
    out, p = [], start
    while p < end:
        t, vs, ve, nxt = tlv(buf, p)
        out.append((t, p, vs, ve, nxt))
        p = nxt
    return out


def subject_and_key(der):
    _, cs, ce, _ = tlv(der, 0)                 # Certificate
    tbs = children(der, cs, ce)[0]             # tbsCertificate
    items = children(der, tbs[2], tbs[3])
    i = 1 if items[0][0] == 0xA0 else 0        # [0] version — необов'язкова
    # serial, signature, issuer, validity, subject, subjectPublicKeyInfo
    subject = items[i + 4]
    spki = items[i + 5]
    return der[subject[1]:subject[4]], der[spki[1]:spki[4]]


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    text = open(sys.argv[1], encoding="utf-8").read()
    out = bytearray(b"ZROOTS1\n")
    count = 0
    for m in re.finditer(r'(?:# Label: "([^"]*)"\s*\n(?:#[^\n]*\n)*)?-----BEGIN CERTIFICATE-----(.*?)-----END CERTIFICATE-----',
                         text, re.S):
        label = (m.group(1) or "").encode("utf-8")[:200]
        der = base64.b64decode("".join(m.group(2).split()))
        name, key = subject_and_key(der)
        out += struct.pack(">H", len(name)) + name + struct.pack(">H", len(key)) + key
        out += struct.pack(">H", len(label)) + label
        count += 1
    open(sys.argv[2], "wb").write(out)
    print(f"{count} roots, {len(out)} bytes -> {sys.argv[2]}")


if __name__ == "__main__":
    main()
