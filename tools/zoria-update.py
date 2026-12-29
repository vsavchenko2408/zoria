#!/usr/bin/env python3
"""Підписані оновлення Zoria. Потрібен лише звичайний Python 3 (на Mac він уже є).

Один раз — створити свій ключ:
    python3 tools/zoria-update.py keygen /Volumes/ZORIAUPD
  Секретний ключ ляже в ~/.zoria/update-key (нікому не давати, не класти в git).
  На флешку ляже відкритий ключ zoria-update.pub. У Zoria: вставити флешку, у терміналі: update key

Кожне оновлення — підписати й одразу скопіювати на флешку:
    python3 tools/zoria-update.py sign ~/Downloads/zoria-v0.33-update.zip /Volumes/ZORIAUPD
  На флешці будуть kernel, initrd.tar і update.sig. У Zoria: вставити флешку, у терміналі: update

Перевірити підпис на флешці (необов'язково):
    python3 tools/zoria-update.py verify /Volumes/ZORIAUPD

Підпис — Ed25519 (RFC 8032) над рядком "ZORIA-UPDATE-1" + SHA-256(kernel) + SHA-256(initrd.tar).
"""
import hashlib, os, shutil, sys, zipfile

# ---------------- Ed25519 (RFC 8032), чистий Python ----------------
P = 2 ** 255 - 19
L = 2 ** 252 + 27742317777372353535851937790883648493
D = -121665 * pow(121666, P - 2, P) % P
I = pow(2, (P - 1) // 4, P)


def _xrecover(y):
    xx = (y * y - 1) * pow(D * y * y + 1, P - 2, P) % P
    x = pow(xx, (P + 3) // 8, P)
    if (x * x - xx) % P:
        x = x * I % P
    if x % 2:
        x = P - x
    return x


_BY = 4 * pow(5, P - 2, P) % P
B = (_xrecover(_BY), _BY, 1, _xrecover(_BY) * _BY % P)   # розширені координати (X, Y, Z, T)


def _add(p, q):
    x1, y1, z1, t1 = p
    x2, y2, z2, t2 = q
    a = (y1 - x1) * (y2 - x2) % P
    b = (y1 + x1) * (y2 + x2) % P
    c = t1 * 2 * D * t2 % P
    d = z1 * 2 * z2 % P
    e, f, g, h = b - a, d - c, d + c, b + a
    return (e * f % P, g * h % P, f * g % P, e * h % P)


def _mul(s, p):
    q = (0, 1, 1, 0)
    while s:
        if s & 1:
            q = _add(q, p)
        p = _add(p, p)
        s >>= 1
    return q


def _encode(p):
    x, y, z, _ = p
    zi = pow(z, P - 2, P)
    x, y = x * zi % P, y * zi % P
    return (y | ((x & 1) << 255)).to_bytes(32, "little")


def _h(m):
    return int.from_bytes(hashlib.sha512(m).digest(), "little")


def _secret(seed):
    h = hashlib.sha512(seed).digest()
    a = int.from_bytes(h[:32], "little")
    a &= (1 << 254) - 8
    a |= 1 << 254
    return a, h[32:]


def public_key(seed):
    a, _ = _secret(seed)
    return _encode(_mul(a, B))


def sign(seed, msg):
    a, prefix = _secret(seed)
    pk = _encode(_mul(a, B))
    r = _h(prefix + msg) % L
    R = _encode(_mul(r, B))
    s = (r + _h(R + pk + msg) * a) % L
    return R + s.to_bytes(32, "little")


def _decode(b):
    y = int.from_bytes(b, "little") & ((1 << 255) - 1)
    x = _xrecover(y)
    if (x & 1) != (b[31] >> 7):
        x = P - x
    return (x, y, 1, x * y % P)


def verify(pk, msg, sig):
    if len(sig) != 64 or int.from_bytes(sig[32:], "little") >= L:
        return False
    try:
        A = _decode(pk)
        R = sig[:32]
        s = int.from_bytes(sig[32:], "little")
        return _encode(_mul(s, B)) == _encode(_add(_decode(R), _mul(_h(R + pk + msg) % L, A)))
    except Exception:
        return False


# ---------------- оновлення ----------------
KEY = os.path.expanduser("~/.zoria/update-key")


def update_message(kernel, initrd):
    return b"ZORIA-UPDATE-1" + hashlib.sha256(kernel).digest() + hashlib.sha256(initrd).digest()


def load_seed():
    if not os.path.exists(KEY):
        sys.exit("Немає ключа. Спершу: python3 tools/zoria-update.py keygen /шлях/до/флешки")
    return bytes.fromhex(open(KEY).read().split()[0])


def read_update(src):
    if os.path.isdir(src):
        return open(os.path.join(src, "kernel"), "rb").read(), open(os.path.join(src, "initrd.tar"), "rb").read()
    with zipfile.ZipFile(src) as z:
        names = {os.path.basename(n): n for n in z.namelist()}
        return z.read(names["kernel"]), z.read(names["initrd.tar"])


def cmd_keygen(dest):
    if os.path.exists(KEY):
        seed = load_seed()
        print("Ключ уже є:", KEY, "(новий не створюю)")
    else:
        os.makedirs(os.path.dirname(KEY), exist_ok=True)
        seed = os.urandom(32)
        fd = os.open(KEY, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        os.write(fd, (seed.hex() + "\n").encode())
        os.close(fd)
        print("Створено секретний ключ:", KEY, "— нікому не давайте й не кладіть у git.")
    pub = public_key(seed).hex()
    path = os.path.join(dest, "zoria-update.pub")
    open(path, "w").write(pub + "\n")
    print("Відкритий ключ записано:", path)
    print("У Zoria вставте флешку і наберіть у терміналі: update key")


def cmd_sign(src, dest):
    seed = load_seed()
    kernel, initrd = read_update(src)
    sig = sign(seed, update_message(kernel, initrd))
    assert verify(public_key(seed), update_message(kernel, initrd), sig)
    os.makedirs(dest, exist_ok=True)
    open(os.path.join(dest, "kernel"), "wb").write(kernel)
    open(os.path.join(dest, "initrd.tar"), "wb").write(initrd)
    open(os.path.join(dest, "update.sig"), "w").write(sig.hex() + "\n")
    print(f"Підписано й скопійовано в {dest}: kernel ({len(kernel)} байт), initrd.tar ({len(initrd)} байт), update.sig")
    print("У Zoria вставте флешку і наберіть у терміналі: update")


def cmd_verify(dest):
    kernel, initrd = read_update(dest)
    sig = bytes.fromhex(open(os.path.join(dest, "update.sig")).read().split()[0])
    pubpath = os.path.join(dest, "zoria-update.pub")
    pub = bytes.fromhex(open(pubpath).read().split()[0]) if os.path.exists(pubpath) else public_key(load_seed())
    print("Підпис правильний." if verify(pub, update_message(kernel, initrd), sig) else "ПІДПИС НЕПРАВИЛЬНИЙ!")


def main():
    a = sys.argv[1:]
    if len(a) == 2 and a[0] == "keygen":
        cmd_keygen(a[1])
    elif len(a) == 3 and a[0] == "sign":
        cmd_sign(a[1], a[2])
    elif len(a) == 2 and a[0] == "verify":
        cmd_verify(a[1])
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    main()
