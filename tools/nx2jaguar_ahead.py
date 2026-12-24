#!/usr/bin/env python3
"""Which pipelines the shader code a game loads is for: the table of port/live/rt/gfx/pipe_ahead.c (/app0/pipelines.nxa).

  python tools/nx2jaguar_ahead.py OUT.nxa PREDICTED.nxj [more] --index build/ffrl_shader_index.tsv --pack build/ffrs_shaders.pack
      --misses build/shader-miss-ps4 [more] --known build/ffrl_pipelines.nxj

UE reads the code of a material's shaders from FFRS-Switch.ucas when the material is loaded, 5 s and more before the
first draw (measured: 95% of 271 programs of a run). The live runtime looks at which bytes of the container the game
reads; the table says which shaders those are, and which pipelines they make up. The console makes those then, in the
background, instead of at the first draw.

PREDICTED.nxj (and the known ones, --known): pipeline recipes, as tools/nx2jaguar_pipelines.py writes them. Those in
--known are left out: the console makes them at the boot. A pipeline both shaders of which are in the pack and in the
game's shader library gets a record, the rest are counted.
--pairs: vertex and fragment programs that are drawn together though no session has drawn them yet: "vertex code hash,
fragment code hash, vertex factory", tab separated (the materials the game's particle systems use). Their states come
from the recorded pipelines (--known, and the recipes) of the same family, that is the vertex factory and the number of
colour outputs: the family's most frequent state, and the others seen at least three times as less likely ones.
--index: every shader of the library: "library, number, stage (NVN: 0 vertex, 4 fragment, 5 compute), code hash, shared
memory bytes", tab separated (the code hash is gfx_shader.c code_hash_of's). It changes only with the game's files.
--misses: directories with .miss records: the answers of the shaders in the pack that were not made with the default ones.

The file (little endian): "FFAHEAD1", u32 version 1, groups, shaders, links, states, records, state size, 0; groups
{u64 offset, u32 bytes, u32 first link} by offset; links u32 (padded to 8); shaders {pack key[32], code hash[32]} by code
hash; records {u32 vertex or compute shader, u32 fragment shader or ~0, u32 state or ~0, u32 class}; states.
Class, the order in which announced pipelines are made: 1 opaque and depth (a draw waits for them), 2 effects (a draw
goes without them for a moment), 3 compute and the less likely ones.
"""
import argparse
import collections
import glob
import hashlib
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import make_shader_pack as sp  # noqa: E402

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
UCAS = os.path.join(ROOT, "input/extracted/0100606026F12000/romfs/FFRS/Content/Paks/FFRS-Switch.ucas")
SIZE, MAGIC, NONE = 1136, 0x314A584E, 0xffffffff


class Container:
    """The table of contents of a UE5 IoStore container: chunk ids and where their bytes are."""

    def __init__(self, ucas):
        self.data = open(ucas, "rb")
        toc = sp.read(ucas[:-5] + ".utoc")
        head, n, blocks, block_size, _, _, self.unit, _, _ = struct.unpack_from("<9I", toc, 20)
        seeds, = struct.unpack_from("<I", toc, 84)
        loose, = struct.unpack_from("<I", toc, 96)
        assert block_size == 12, "a table of contents of another version"
        self.at = {toc[head + 12 * i:head + 12 * i + 12]: i for i in range(n)}
        o = head + 12 * n
        self.span = [(int.from_bytes(toc[o + 10 * i:o + 10 * i + 5], "big"),
                      int.from_bytes(toc[o + 10 * i + 5:o + 10 * i + 10], "big")) for i in range(n)]
        o += 10 * n + 4 * seeds + 4 * loose
        self.blocks = [(int.from_bytes(toc[o + 12 * i:o + 12 * i + 5], "little"),
                        int.from_bytes(toc[o + 12 * i + 5:o + 12 * i + 8], "little"), toc[o + 12 * i + 11]) for i in range(blocks)]

    def where(self, chunk):
        """The file range a chunk is read from."""
        off, n = self.span[self.at[chunk]]
        a, b = self.blocks[off // self.unit], self.blocks[(off + n - 1) // self.unit]
        return a[0], b[0] + b[1]

    def bytes(self, chunk):
        off, n = self.span[self.at[chunk]]
        out = b""
        for i in range(off // self.unit, (off + n - 1) // self.unit + 1):
            assert self.blocks[i][2] == 0, "a compressed shader library header"
            self.data.seek(self.blocks[i][0])
            out += self.data.read(self.blocks[i][1])
        return out[:n]

    def libraries(self):
        """The shader libraries (chunk type 8): (chunk ids of the groups, group of each shader)."""
        out = []
        for chunk in self.at:
            if chunk[11] != 8:
                continue
            b, o, parts = self.bytes(chunk), 4, []
            for size in (20, 20, 12, 8, 8, 16, 4):   # maps, shaders, group chunks, map / shader / group entries, indices
                n, = struct.unpack_from("<I", b, o)
                parts.append([b[o + 4 + size * i:o + 4 + size * i + size] for i in range(n)])
                o += 4 + n * size
            out.append((parts[2], [struct.unpack("<Q", e)[0] >> 4 & 0x3fffffff for e in parts[4]]))
        return out


def recipes(path):
    data = sp.read(path)
    step = SIZE + 8 if path.endswith(".history") else SIZE
    for at in range(0, len(data) - step + 1, step):
        row = data[at:at + SIZE]
        magic, size, compute, has_fs = struct.unpack_from("<4I", row)
        if magic == MAGIC and size == SIZE:
            yield row[16:48], None if compute or not has_fs else row[48:80], None if compute else row[80:]


def pack_codes(pack, index, misses):
    """Pack key -> code hash. The keys are hashes: those of every code of the index under the default answers and
    under the answers of the miss records are worked out and looked up."""
    xid, host, uses, keys = sp.load_pack(pack)
    out = {}

    def add(code, answers):
        mask = uses.get(hashlib.sha256(b"FFSU" + xid + bytes.fromhex(code)).digest())
        if mask is None:
            return
        key = hashlib.sha256(b"FFSK" + struct.pack("<I", 1) + xid + host.encode() + bytes.fromhex(code) +
                             sp.masked_answers(answers, mask)).hexdigest()
        if key in keys:
            out[key] = code

    for code, shared in index:
        for kind in (4, 3):   # every texture 2D, or a buffer (GfxShaderAnswers tex_type codes)
            add(code, bytes([kind] * 32) + bytes(32 + 32 + 32 + 8) + struct.pack("<I", shared))
    for d in misses:
        for path in glob.glob(os.path.join(d, "**", "*.miss"), recursive=True):
            rec = sp.read_miss(path)
            add(rec["code_hash"], bytes.fromhex(rec["answers"]))
    return out, len(keys)


def outputs(uses, xid, code):
    """How many colour targets a fragment program writes."""
    mask = uses.get(hashlib.sha256(b"FFSU" + xid + bytes.fromhex(code)).digest())
    return bin(mask[3]).count("1") if mask else 0


def predict(pairs, seen, codes, pack):
    """Recipes of pairs no session has drawn: [(vertex key, fragment key, state)], the likely ones and the others."""
    xid, _, uses, _ = sp.load_pack(pack)
    of = collections.defaultdict(list)
    for key, code in codes.items():
        of[code].append(bytes.fromhex(key))
    rows = [r.split("\t") for r in open(pairs, encoding="ascii").read().splitlines() if r and r[0] != "#"]
    states, had, own = collections.defaultdict(collections.Counter), set(), collections.defaultdict(collections.Counter)
    family = {(v, f): (kind, outputs(uses, xid, f)) for v, f, kind in rows}
    for v, f, state in seen:
        if state is None or f is None or v.hex() not in codes or f.hex() not in codes:
            continue
        pair = codes[v.hex()], codes[f.hex()]
        if pair in family:
            states[family[pair]][state] += 1
            had.add(pair)
            own[pair[1]][state] += 1
    likely, less, count = [], [], collections.Counter()
    for (v, f), kind in sorted(family.items()):
        if (v, f) in had:
            count["recorded"] += 1
        elif not (of[v] and of[f]):
            count["not in the pack"] += 1
        elif not states[kind]:
            count["of a family without a record"] += 1
        else:
            count["predicted"] += 1
            attributes = states[kind].most_common(1)[0][0][80:]   # (those are the vertex program's)
            order = [s for s, _ in own[f].most_common() if s[80:80 + 716] == attributes[:716]]   # the material with another mesh
            order += [s for s, n in states[kind].most_common() if s not in order and (n >= 3 or not order)]
            for a in of[v]:
                for b in of[f]:
                    likely.append((a, b, order[0]))
                    less += [(a, b, s) for s in order[:0:-1]]   # (the runtime takes the last announced first)
    print("%s: %d pairs: %s" % (pairs, len(family), ", ".join("%d %s" % (n, w) for w, n in count.items())))
    return likely, less


def klass(state):
    if state is None:
        return 1   # (a dispatch always waits for its pipeline; an effect's draw can be left out for a moment)
    ncolor, = struct.unpack_from("<I", state, 40)
    depth, = struct.unpack_from("<I", state, 32)
    blend = struct.unpack_from("<8I", state, 80 + 32 * 16 + 17 * 12)   # enable, src, dst, op, src alpha, dst alpha, ...
    return 2 if ncolor == 1 and depth and blend[0] and blend[4:6] == (0, 7) else 1


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("out")
    ap.add_argument("recipes", nargs="*")
    ap.add_argument("--pairs")
    ap.add_argument("--known", nargs="*", default=[])
    ap.add_argument("--index", required=True)
    ap.add_argument("--pack", required=True)
    ap.add_argument("--misses", nargs="*", default=[])
    ap.add_argument("--ucas", default=UCAS)
    a = ap.parse_args()

    box = Container(a.ucas)
    libs = {}
    for groups, of in box.libraries():
        libs[len(of)] = (groups, of)
    rows = [r.split("\t") for r in open(a.index, encoding="ascii").read().splitlines() if r and r[0] != "#"]
    count = collections.Counter(r[0] for r in rows)
    names = {}
    for name, n in count.items():
        fits = [k for k in libs if k >= n and k > max(int(r[1]) for r in rows if r[0] == name)]
        names[name] = libs[min(fits)]
    places = collections.defaultdict(set)   # code hash -> the ranges its shader is read from
    for name, number, _, code, _ in rows:
        groups, of = names[name]
        places[code].add(box.where(groups[of[int(number)]]))
    codes, npack = pack_codes(a.pack, sorted({(r[3], int(r[4])) for r in rows}), a.misses)

    known = {r for p in a.known for r in recipes(p)}
    want, lost, late = {}, collections.Counter(), set()
    lists = [list(recipes(p)) for p in a.recipes]
    if a.pairs:
        likely, less = predict(a.pairs, dict.fromkeys(list(sorted(known, key=repr)) + [r for x in lists for r in x]), codes, a.pack)
        late = set(less)
        lists += [likely, less]
    for rows in lists:
        for r in rows:
            if r in known:
                lost["known"] += 1
            elif any(k is not None and k.hex() not in codes for k in r[:2]):
                lost["not in the pack"] += 1
            elif any(k is not None and codes[k.hex()] not in places for k in r[:2]):
                lost["not in the library"] += 1
            else:
                want.setdefault(r)
    keys = sorted({k for r in want for k in r[:2] if k is not None}, key=lambda k: (codes[k.hex()], k))
    at = {k: i for i, k in enumerate(keys)}
    states = {s: i for i, s in enumerate(dict.fromkeys(r[2] for r in want if r[2] is not None))}
    groups = collections.defaultdict(list)
    for k in keys:
        for place in places[codes[k.hex()]]:
            groups[place].append(at[k])
    order, links, table = sorted(groups), [], b""
    for lo, hi in order:
        table += struct.pack("<QII", lo, hi - lo, len(links))
        links += groups[(lo, hi)]
    body = table + struct.pack("<%dI" % len(links), *links)
    body += bytes(-len(body) % 8)
    body += b"".join(k + bytes.fromhex(codes[k.hex()]) for k in keys)
    body += b"".join(struct.pack("<4I", at[v], NONE if f is None else at[f], NONE if s is None else states[s],
                                 3 if (v, f, s) in late else klass(s))
                     for v, f, s in want)
    body += b"".join(states)
    sp.write(a.out, b"FFAHEAD1" + struct.pack("<8I", 1, len(order), len(keys), len(links), len(states), len(want), SIZE - 80, 0) + body)
    print("%s: %d pipelines (%s) of %d shaders in %d groups, %d states, %.0f KiB; %d of %d pack shaders traced to the library; "
          "left out: %s" % (a.out, len(want), ", ".join("class %d: %d" % c for c in sorted(collections.Counter(3 if r in late else klass(r[2]) for r in want).items())),
                            len(keys), len(order), len(states), (len(body) + 40) / 1024, len(codes), npack,
                            ", ".join("%d %s" % (n, w) for w, n in lost.items()) or "none"))


if __name__ == "__main__":
    main()
