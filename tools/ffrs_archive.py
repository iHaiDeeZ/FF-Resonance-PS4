"""Readers for FF Resonance's cooked data (UE5, the user's own dump): the IoStore container FFRS-Switch.utoc/.ucas, the
shader libraries in it, cooked ("Zen") packages, and the material shader maps frozen into material packages.

Used by tools/ffrs_library.py. Nothing here writes to the dump.

Oodle: the container's blocks and the shader groups are Oodle streams. The game carries the decoder, so this runs that
code: OodleLZ_Decompress of the game's own `main` module, in an ARM64 emulator (python package `unicorn`). About 15 MB/s
of output per process and exact by construction.

What was found out about the formats (all of it checked against the console's records, see ffrs_library.py validate):
  .utoc  version 8, 64 KiB blocks, methods {none, Oodle}, chunk ids {u64 id, u16 index, u8 0, u8 type}: type 1 package
         data, 2 bulk data, 6 container header, 8 shader library (2: the engine's global one and the game's), 9 shader
         group (stored, but itself one Oodle stream).
  shader library header  u32 version 1, then arrays {u32 count, elements}: shader map hash[20], shader hash[20], group
         chunk id[12], map {u32 first index, u32 shaders}, shader {u64: 4 bits frequency (0 vertex, 3 pixel, 4 geometry,
         5 compute), 30 bits group, 30 bits offset in the group}, group {u32 first index, u32 shaders, u32 raw bytes,
         u32 stored bytes}, u32 index[].
  one shader  a header with the resource table and the source name ("/Engine/Private/X.usf:Main"), then u32 bytes +
         the NVN data section (code at +0x30 with its SPH for graphics), then u32 0x880 + the NVN control section, tail.
  .stinfo (in the .pak)  per shader of a library: u32 n, n shader type names as FHashedName (CityHash64 of the name in
         upper case).
"""
import collections
import hashlib
import os
import re
import struct

from make_shader_pack import lz4_block

U = struct.unpack_from
ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
TITLE = os.path.join("input", "extracted", "0100606026F12000")
CONTROL = 0x880

# ---------------------------------------------------------------- CityHash64 (v1.0.3, UE's Hash/CityHash.cpp)
M64 = (1 << 64) - 1
K0, K1, K2 = 0xc3a5c85c97cb3127, 0xb492b66fbe98f273, 0x9ae16a3b2f90404f


def _f(s, o=0):
    return U("<Q", s, o)[0]


def _rot(v, n):
    return ((v >> n) | (v << (64 - n))) & M64


def _mix(v):
    return v ^ (v >> 47)


def _swap(v):
    return int.from_bytes(v.to_bytes(8, "little"), "big")


def _h16(u, v, mul=0x9ddfea08eb382d69):
    a = _mix(((u ^ v) * mul) & M64)
    b = _mix(((v ^ a) * mul) & M64)
    return (b * mul) & M64


def _weak(s, o, a, b):
    w, x, y, z = U("<4Q", s, o)
    a = (a + w) & M64
    b = _rot((b + a + z) & M64, 21)
    c = a
    a = (a + x + y) & M64
    return (a + z) & M64, (b + _rot(a, 44) + c) & M64


def city64(s):
    n = len(s)
    mul = (K2 + n * 2) & M64
    if n <= 16:
        if n >= 8:
            a, b = (_f(s) + K2) & M64, _f(s, n - 8)
            return _h16((_rot(b, 37) * mul + a) & M64, ((_rot(a, 25) + b) * mul) & M64, mul)
        if n >= 4:
            return _h16((n + (U("<I", s)[0] << 3)) & M64, U("<I", s, n - 4)[0], mul)
        if n:
            y = s[0] + (s[n >> 1] << 8)
            return (_mix(((y * K2) & M64) ^ (((n + (s[n - 1] << 2)) * K0) & M64)) * K2) & M64
        return K2
    if n <= 32:
        a, b, c, d = (_f(s) * K1) & M64, _f(s, 8), (_f(s, n - 8) * mul) & M64, (_f(s, n - 16) * K2) & M64
        return _h16((_rot((a + b) & M64, 43) + _rot(c, 30) + d) & M64, (a + _rot((b + K2) & M64, 18) + c) & M64, mul)
    if n <= 64:
        a, b, c, d = (_f(s) * K2) & M64, _f(s, 8), _f(s, n - 24), _f(s, n - 32)
        e, f, g, h = (_f(s, 16) * K2) & M64, (_f(s, 24) * 9) & M64, _f(s, n - 8), (_f(s, n - 16) * mul) & M64
        u = (_rot((a + g) & M64, 43) + (_rot(b, 30) + c) * 9) & M64
        v = ((((a + g) & M64) ^ d) + f + 1) & M64
        w = (_swap(((u + v) * mul) & M64) + h) & M64
        x = (_rot((e + f) & M64, 42) + c) & M64
        y = ((_swap(((v + w) * mul) & M64) + g) * mul) & M64
        z = (e + f + c) & M64
        a = (_swap(((x + z) * mul + y) & M64) + b) & M64
        return ((_mix(((z + a) * mul + d + h) & M64) * mul) + x) & M64
    x, y = _f(s, n - 40), (_f(s, n - 16) + _f(s, n - 56)) & M64
    z = _h16((_f(s, n - 48) + n) & M64, _f(s, n - 24))
    v, w = _weak(s, n - 64, n, z), _weak(s, n - 32, (y + K1) & M64, x)
    x = (x * K1 + _f(s)) & M64
    for o in range(0, (n - 1) & ~63, 64):
        x = (_rot((x + y + v[0] + _f(s, o + 8)) & M64, 37) * K1) & M64
        y = (_rot((y + v[1] + _f(s, o + 48)) & M64, 42) * K1) & M64
        x ^= w[1]
        y = (y + v[0] + _f(s, o + 40)) & M64
        z = (_rot((z + w[0]) & M64, 33) * K1) & M64
        v = _weak(s, o, (v[1] * K1) & M64, (x + w[0]) & M64)
        w = _weak(s, o + 32, (z + w[1]) & M64, (y + _f(s, o + 16)) & M64)
        z, x = x, z
    return _h16((_h16(v[0], w[0]) + _mix(y) * K1 + z) & M64, (_h16(v[1], w[1]) + x) & M64)


def hashed_name(name):
    """FHashedName of a type name (without a number suffix)"""
    return _h16((city64(name.upper().encode()) - K2) & M64, 0)


def script_import(path):
    """FPackageObjectIndex of a script object, "/Script/Module.Class" """
    return (city64(path.replace(".", "/").replace(":", "/").lower().encode("utf-16le")) & ((1 << 62) - 1)) | (1 << 62)


# ---------------------------------------------------------------- the game's main module and its Oodle decoder
def load_nso(path):
    """The memory image of an NSO module (text, read-only data and data at their offsets)"""
    b = open(path, "rb").read()
    if b[:4] != b"NSO0":
        raise ValueError(f"{path} is not an NSO")
    flags = U("<I", b, 12)[0]
    img = bytearray()
    for i in range(3):
        off, mem, size = U("<3I", b, 16 + 16 * i)
        packed = U("<I", b, 0x60 + 4 * i)[0]
        d = b[off:off + packed]
        if flags >> i & 1:
            d = lz4_block(d, size)
        img += bytes(mem - len(img)) + d[:size]
    img += bytes(U("<I", b, 0x3c)[0])   # .bss
    return img


# memcpy / memmove at 0 and memset at 0x100, ARM64 (they are imports of the module; the console's libc is another one)
_STUBS = bytes.fromhex(
    "e30300aa220200b4050001ebe0010054bf0002ebc30100545f4000f1c30000542004c13c6004813c424000d15f4000f182ffff54a20000b4"
    "2414403864140038420400f1a1ffff54c0035fd6420400d12468623804682238a2ffffb5c0035fd6").ljust(256, b"\0") + bytes.fromhex(
    "e30300aa200c014e5f4000f1830000546004813c424000d1fcffff17820000b461140038420400d1fdffff17c0035fd6")
_IMPORTS = {b"memcpy": 0, b"memmove": 0, b"memset": 0x100}
OODLE_DECOMPRESS = 0x5a9e590   # main, build id 84e182f72ee1da4f477804bd05b54c15 (checked by its first instructions)
_OODLE_HEAD = bytes.fromhex("fd7bbaa9fc6f01a9")


class Oodle:
    HEAP, STACK, STOP, SCRATCH = 0x30000000, 0x20000000, 0x1ffff000, 4 << 20

    def __init__(self, image, heap=128 << 20):
        from unicorn import UC_ARCH_ARM64, UC_MODE_ARM, Uc
        from unicorn import arm64_const as r
        self.r, self.heap = r, heap
        img = bytearray(image)
        if img[OODLE_DECOMPRESS:OODLE_DECOMPRESS + 8] != _OODLE_HEAD:
            raise ValueError("another build of the game: OodleLZ_Decompress is not at its known place in main")
        mod = U("<I", img, 4)[0]
        o, tags = mod + U("<i", img, mod + 4)[0], {}
        while U("<Q", img, o)[0]:
            t, v = U("<QQ", img, o)
            tags[t] = v
            o += 16
        # At base 0 the relative relocations (DT_RELR) hold their values already; symbols are the module's own, or stubs.
        for table, size in ((tags[7], tags[8]), (tags[23], tags[2])):
            for o in range(table, table + size, 24):
                off, info, add = U("<QQq", img, o)
                if info & 0xffffffff not in (257, 1025, 1026):   # ABS64, GLOB_DAT, JUMP_SLOT
                    continue
                name, _, _, _, v, _ = U("<IBBHQQ", img, tags[6] + 24 * (info >> 32))
                at = tags[5] + name
                name = bytes(img[at:img.index(0, at)])
                struct.pack_into("<Q", img, off, self.STOP + 0x100 + _IMPORTS[name] if name in _IMPORTS else v + add if v else 0)
        u = self.u = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
        u.mem_map(0, (len(img) + 0xffff) & ~0xffff)
        u.mem_write(0, bytes(img))
        u.mem_map(self.STACK, 4 << 20)
        u.mem_map(self.STOP, 0x1000)
        u.mem_write(self.STOP + 0x100, _STUBS)
        u.mem_map(self.HEAP, heap)
        u.reg_write(r.UC_ARM64_REG_CPACR_EL1, 3 << 20)

    def __call__(self, comp, raw):
        r, u = self.r, self.u
        src = self.HEAP + self.SCRATCH
        dst = src + ((len(comp) + 0x1ffff) & ~0xffff)
        if dst + raw + 0x10000 > self.HEAP + self.heap:
            raise ValueError("a block larger than the emulator's memory")
        u.mem_write(src, bytes(comp))
        sp = self.STACK + (4 << 20) - 0x1000
        # decBufSize, callback, its argument, decoder memory (so that it allocates nothing), its size, unthreaded
        u.mem_write(sp, struct.pack("<6Q", 0, 0, 0, self.HEAP, self.SCRATCH, 3))
        for reg, v in zip(("X0", "X1", "X2", "X3", "X4", "X5", "X6", "X7", "SP", "X30"),
                          (src, len(comp), dst, raw, 1, 0, 0, 0, sp, self.STOP)):
            u.reg_write(getattr(r, "UC_ARM64_REG_" + reg), v)
        u.emu_start(OODLE_DECOMPRESS, self.STOP)
        got = u.reg_read(r.UC_ARM64_REG_X0)
        if got != raw:
            raise ValueError(f"OodleLZ_Decompress returned {got:#x} for {raw:#x} bytes")
        return bytes(u.mem_read(dst, raw))


# ---------------------------------------------------------------- the container
def _fstring(b, o):
    n = U("<i", b, o)[0]
    o += 4
    return (b[o:o + n - 1].decode() if n else "", o + n) if n >= 0 else (b[o:o - 2 * n - 2].decode("utf-16le"), o - 2 * n)


class Archive:
    """FFRS-Switch of a dump. image: the main module (load_nso), needed once something compressed is read."""

    def __init__(self, title=None, work=None):
        self.title = title or os.path.join(ROOT, TITLE)
        self.work = work or os.path.join(ROOT, "build", "library")
        self.base = os.path.join(self.title, "romfs", "FFRS", "Content", "Paks", "FFRS-Switch")
        self._oodle = None
        b = open(self.base + ".utoc", "rb").read()
        if b[:16] != b"-==--==--==--==-" or b[16] != 8:
            raise ValueError("not a version 8 .utoc")
        head, n, blocks, _, methods, mlen, self.block, dirsize, _ = U("<9I", b, 20)
        phs, = U("<I", b, 84)
        plain, = U("<I", b, 96)
        o = head
        self.ids = [b[o + 12 * i:o + 12 * i + 12] for i in range(n)]
        o += 12 * n
        self.spans = [(int.from_bytes(b[p:p + 5], "big"), int.from_bytes(b[p + 5:p + 10], "big")) for p in range(o, o + 10 * n, 10)]
        o += 10 * n + 4 * phs + 4 * plain
        self.blocks = [(int.from_bytes(b[p:p + 5], "little"), int.from_bytes(b[p + 5:p + 8], "little"),
                        int.from_bytes(b[p + 8:p + 11], "little"), b[p + 11]) for p in range(o, o + 12 * blocks, 12)]
        o += 12 * blocks + methods * mlen
        self.dir = b[o:o + dirsize]
        self.pos = {c: i for i, c in enumerate(self.ids)}
        self.f = open(self.base + ".ucas", "rb")

    def oodle_ready(self):
        if self._oodle is None:
            self.f = open(self.base + ".ucas", "rb")   # (a file of its own in each process)
            path = os.path.join(self.work, "main.img")
            if not os.path.exists(path):
                os.makedirs(self.work, exist_ok=True)
                with open(path + ".tmp", "wb") as f:
                    f.write(load_nso(os.path.join(self.title, "exefs", "main")))
                os.replace(path + ".tmp", path)
            self._oodle = Oodle(open(path, "rb").read())
        return self._oodle

    def oodle(self, comp, raw):
        return self.oodle_ready()(comp, raw)

    def file_range(self, i):
        """(offset, bytes) of a chunk's blocks in the .ucas"""
        off, n = self.spans[i]
        first, last = self.blocks[off // self.block], self.blocks[(off + max(n, 1) - 1) // self.block]
        return first[0], last[0] + last[1] - first[0]

    def chunk(self, i):
        off, n = self.spans[i]
        out, got, k = [], 0, off // self.block
        while got < n:
            at, stored, raw, method = self.blocks[k]
            self.f.seek(at)
            x = self.f.read(stored)
            out.append(self.oodle(x, raw) if method else x[:raw])
            got += raw
            k += 1
        return b"".join(out)[:n]

    def files(self):
        """{path: chunk index} from the directory index"""
        x, o = self.dir, 0
        _, o = _fstring(x, o)
        n, = U("<I", x, o)
        dirs = [U("<4I", x, o + 4 + 16 * i) for i in range(n)]
        o += 4 + 16 * n
        n, = U("<I", x, o)
        ents = [U("<3I", x, o + 4 + 12 * i) for i in range(n)]
        o += 4 + 12 * n
        n, = U("<I", x, o)
        o += 4
        names = []
        for _ in range(n):
            s, o = _fstring(x, o)
            names.append(s)
        out, none, stack = {}, 0xffffffff, [(0, "")]
        while stack:
            i, path = stack.pop()
            name, child, sibling, f = dirs[i]
            here = path + ("" if name == none else names[name] + "/")
            while f != none:
                a, f2, data = ents[f]
                out[here + names[a]] = data
                f = f2
            if child != none:
                stack.append((child, here))
            if sibling != none:
                stack.append((sibling, path))
        return out

    def packages(self):
        """From the container header: ({package id: imported package ids}, {package id: shader map hashes})"""
        h = self.chunk(next(i for i, c in enumerate(self.ids) if c[11] == 6))
        if U("<I", h)[0] != 0x496f436e:
            raise ValueError("unknown container header")
        n, = U("<I", h, 16)
        ids = U("<%dQ" % n, h, 20)
        s = h[24 + 8 * n:]
        imports, maps = {}, {}
        for i, p in enumerate(ids):
            a = 16 * i
            ni, oi, nm, om = U("<4I", s, a)
            imports[p] = U("<%dQ" % ni, s, a + oi) if ni else ()
            if nm:
                maps[p] = [s[a + 8 + om + 20 * j:a + 28 + om + 20 * j].hex() for j in range(nm)]
        return imports, maps

    def libraries(self):
        return {("global" if len(x) < 1 << 20 else "game"): Library(x) for x in
                (self.chunk(i) for i, c in enumerate(self.ids) if c[11] == 8)}

    def group(self, lib, g):
        first, n, raw, stored = lib.groups[g]
        c = self.chunk(self.pos[lib.group_ids[g]])
        if len(c) != stored:
            raise ValueError("a shader group of another size than its library says")
        return self.oodle(c, raw) if stored != raw else c

    def pak_file(self, tail):
        """A file of FFRS-Switch.pak (version 11) by the end of its path"""
        with open(self.base + ".pak", "rb") as f:
            n = f.seek(0, 2)
            f.seek(n - 300)
            t = f.read()
            i = t.rfind(bytes.fromhex("e1126f5a"))
            ver, off, size = U("<IQQ", t, i + 4)
            if ver != 11:
                raise ValueError("another .pak version")
            f.seek(off)
            x = f.read(size)
            _, o = _fstring(x, 0)
            o += 12
            for _ in range(1):
                h, = U("<I", x, o)
                o += 4 + (36 if h else 0)
            o += 4
            fo, fs = U("<QQ", x, o)
            o += 36
            k, = U("<I", x, o)
            enc = x[o + 4:o + 4 + k]
            f.seek(fo)
            d = f.read(fs)
            q, dirs = 4, U("<I", d)[0]
            for _ in range(dirs):
                folder, q = _fstring(d, q)
                k, = U("<I", d, q)
                q += 4
                for _ in range(k):
                    name, q = _fstring(d, q)
                    e, = U("<i", d, q)
                    q += 4
                    if not (folder + name).endswith(tail):
                        continue
                    v, = U("<I", enc, e)
                    a = e + (8 if v & 0x3f == 0x3f else 4)
                    fmt = "<I" if v >> 31 & 1 else "<Q"
                    at, = U(fmt, enc, a)
                    f.seek(at)
                    head = f.read(48 + 4 + 16 * 4096)
                    _, stored, raw, method = U("<QQQI", head)
                    if not method:
                        f.seek(at + 53)
                        return f.read(raw)
                    nb, = U("<I", head, 48)
                    ends = [U("<QQ", head, 52 + 16 * j) for j in range(nb)]
                    bs, = U("<I", head, 52 + 16 * nb + 1)
                    out = []
                    for j, (s, e2) in enumerate(ends):
                        f.seek(at + s)
                        c = f.read(e2 - s)
                        out.append(self.oodle(c, min(bs, raw - j * bs)))
                    return b"".join(out)
        raise KeyError(tail)


class Library:
    def __init__(self, b):
        if U("<I", b)[0] != 1:
            raise ValueError("unknown shader library version")
        o, parts = 4, []
        for size in (20, 20, 12, 8, 8, 16, 4):
            n, = U("<I", b, o)
            o += 4
            parts.append([b[p:p + size] for p in range(o, o + n * size, size)])
            o += n * size
        if o != len(b):
            raise ValueError("bytes left in a shader library header")
        maps, self.hashes, self.group_ids, me, se, ge, ind = parts
        ind = [U("<I", x)[0] for x in ind]
        self.groups = [U("<4I", x) for x in ge]
        self.maps = {}
        for h, e in zip(maps, me):
            a, n = U("<2I", e)
            self.maps[h.hex()] = ind[a:a + n]
        self.shaders = [(v & 15, v >> 4 & 0x3fffffff, v >> 34) for v in (U("<Q", x)[0] for x in se)]   # freq, group, offset
        self.members = [sorted(ind[a:a + n], key=lambda s: self.shaders[s][2]) for a, n, _, _ in self.groups]


STAGE = {0: ("vs", 0), 3: ("ps", 4), 5: ("cs", 5)}   # frequency: our name, NVNshaderStage


class Shader(collections.namedtuple("Shader", "freq control code c1_len name")):
    """code: the NVN program data up to the length of the control section (graphics: 0x30 bytes, then SPH + code + c1)"""
    @property
    def stage(self):
        return STAGE[self.freq][0]

    @property
    def skip(self):
        return 0 if self.freq == 5 else 0x30

    @property
    def c1(self):
        return self.code[len(self.code) - self.c1_len:]

    def code_hash(self):   # gfx_shader.c code_hash_of
        return hashlib.sha256(struct.pack("<I", STAGE[self.freq][1]) + self.control + struct.pack("<Q", len(self.code)) +
                              self.code + struct.pack("<I", self.c1_len) + self.c1).hexdigest()


def parse_shader(freq, d):
    """One shader of a group; None for a stage the port does not translate"""
    if freq not in STAGE:
        return None
    q = d.rfind(struct.pack("<I", CONTROL), 0, len(d) - CONTROL)
    control = d[q + 4:q + 4 + CONTROL]
    if q < 0 or len(control) != CONTROL:
        return None
    c1, length = U("<II", control, 0x700)
    at = q - 4 - length
    if at < 0 or U("<I", d, at)[0] != length:
        return None
    m = re.findall(rb"/[\w/.+\-]+\.us[fh]:\w+", d[:at])
    return Shader(freq, control, d[at + 4:at + 4 + length], length - c1, m[-1].decode() if m else "")


# ---------------------------------------------------------------- packages
class Package:
    """A cooked package's header (FZenPackageSummary): exports and imports"""

    def __init__(self, d):
        self.d = d
        v, self.head, _, _, _, _, hashes, imp, exp, bundles = U("<10I", d)
        if v:
            raise ValueError("a package with versioning info")
        self.imports = [U("<Q", d, o)[0] for o in range(imp, exp, 8)]
        self.exports = [U("<8Q", d, o) for o in range(exp, bundles - 71, 72)]   # [0] offset, [1] bytes, [4] class

    def data(self, i):
        o = self.head + self.exports[i][0]
        return self.d[o:o + self.exports[i][1]]

    def package_imports(self):
        """{import index: index into the package's imported packages}"""
        return {i: v >> 32 & 0x3fffffff for i, v in enumerate(self.imports) if v >> 62 == 2}


def _ptr(d, o):   # a frozen image's pointer: bit 0 set, 23 bits type, 40 bits offset from itself
    v, = U("<Q", d, o)
    if not v & 1:
        return None
    off = v >> 24
    return o + (off - (1 << 40) if off >> 39 else off)


def _array(d, o):
    return _ptr(d, o), U("<i", d, o + 8)[0]


RESOURCE_INDEX = 0xd4   # of a frozen FShader


def mesh_shader_maps(d, names, factories):
    """The FMeshMaterialShaderMaps frozen into a material package: [(offset, vertex factory, [(shader type, permutation,
    resource index)], [(pipeline type, [resource index or None per frequency])])]. names: {FHashedName: name}."""
    out = []
    for m in factories.finditer(d):
        o = m.start() - 0x60
        if o < 0:
            continue
        try:
            pt, n = _array(d, o + 0x18)
            pp, n2 = _array(d, o + 0x28)
            ps, n3 = _array(d, o + 0x38)
            pl, n4 = _array(d, o + 0x48)
            if not (0 <= n < 1000 and n == n2 == n3 and 0 <= n4 < 1000) or not n + n4 or n and None in (pt, pp, ps):
                continue
            rows = [(names[U("<Q", d, pt + 8 * i)[0]], U("<i", d, pp + 4 * i)[0],
                     U("<i", d, _ptr(d, ps + 8 * i) + RESOURCE_INDEX)[0]) for i in range(n)]
            pipes = []
            for i in range(n4):
                q = _ptr(d, pl + 8 * i)
                at = [_ptr(d, q + 8 + 8 * k) for k in range(5)]
                pipes.append((names[U("<Q", d, q)[0]], [U("<i", d, x + RESOURCE_INDEX)[0] if x else None for x in at]))
        except (struct.error, KeyError, TypeError):
            continue
        out.append((o, names[U("<Q", d, m.start())[0]], rows, pipes))
    return out


BLEND = ("opaque", "masked", "translucent", "additive", "modulate", "alpha composite", "alpha holdout")


def blend_override(x):
    """BlendMode of a material instance's BasePropertyOverrides (unversioned properties: a list of {skip, count}
    fragments, a mask of zero values, the values). The struct is found by its OpacityMaskClipValue, 0.3333; properties 0
    to 23 are its override flags, 24 BlendMode, 25 ShadingModel, 26 OpacityMaskClipValue. None: no such struct."""
    q = x.find(b"\x4c\xa6\xaa\x3e")
    while q >= 0:
        for s in range(q - 4, max(q - 40, -1), -1):
            o, prop, props, zeroes, last = s, 0, [], 0, 0
            while not last and o + 2 <= q and len(props) < 40:
                v, = U("<H", x, o)
                o += 2
                last = v >> 8 & 1
                prop += v & 127
                for _ in range(v >> 9):
                    props.append((prop, zeroes if v >> 7 & 1 else -1))
                    zeroes += v >> 7 & 1
                    prop += 1
            if not last or 26 not in [p for p, _ in props] or not props[0][0] < 24:
                continue
            nm = (zeroes + 7) // 8 if zeroes <= 8 else 2 if zeroes <= 16 else 4 * ((zeroes + 31) // 32)
            mask = int.from_bytes(x[o:o + nm], "little")
            o += nm
            value = {}
            for p, z in props:
                if p >= 26:
                    break
                zero = z >= 0 and mask >> z & 1
                if o > q:
                    break
                value[p] = 0 if zero else x[o]
                o += not zero
            if o == q and all(v <= 1 for p, v in value.items() if p < 24) and value.get(24, 0) < 7 and value.get(25, 0) < 16:
                return value.get(24, 0)
        q = x.find(b"\x4c\xa6\xaa\x3e", q + 1)
    return None


def program_names(image):
    """{FHashedName: name} of every string in the module that may be a type name"""
    out = {}
    for pattern, coding in ((rb"(?:[\x20-\x7e]\0){4,}", "utf-16le"), (rb"[\x20-\x7e]{4,}", "ascii")):
        for m in re.finditer(pattern, bytes(image[0x5e00000:0x6900000])):
            s = m.group().decode(coding)
            if len(s) < 250 and re.match(r"^[A-Za-z_][\w<>, :]*$", s):
                out[hashed_name(s)] = s
    return out


def shader_types(b, names):
    """A .stinfo file: the shader type names of each shader of a library"""
    n, = U("<I", b)
    o, out = 4, []
    for _ in range(n):
        k, = U("<I", b, o)
        out.append(tuple(names.get(h, "%#x" % h) for h in U("<%dQ" % k, b, o + 4)))
        o += 4 + 8 * k
    if o != len(b):
        raise ValueError("bytes left in a .stinfo")
    return out
