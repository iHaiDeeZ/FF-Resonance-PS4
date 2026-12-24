#!/usr/bin/env python3
"""Offline shader pack for the PS4 build of the FF Resonance live runtime (port/live/rt/gfx/gfx_shader.c).

The PS4 runs no shader translator. It reads one file, the shader pack, made here from a shader cache that a Linux run
filled with the PS4's translator answers:

  1. Collect: run the Linux build with the PS4 GPU's answers, so the translator emits wave64 code and the cache keys
     hold "f64=1 sg=64" (the PS4's RADV GFX7: subgroup 64, shaderFloat64 on):
         FF_XLATE_SUBGROUP=64 FF_NVN=vulkan build/live-linux/ffrs_live_gfx --seconds 600   (play what should be covered)
     Every entry the run translates or loads gets <key>.host ("f64=1 sg=64") beside it.
  2. Pack:   python tools/make_shader_pack.py pack [--cache build/shader-cache] [--host "f64=1 sg=64"]
                                                   [--out build/ffrs_shaders.pack] [--compress] [--first RECIPES.nxj]
     The pack holds the entries whose .host matches (--host any: every entry) and every use mask of the cache.
     The PS4 package carries it as /app0/ffrs_shaders.pack (gfx_platform_ps4.c; FF_SHADER_PACK overrides). --cache may
     be given again: the first cache that has an entry gives it. The runtime reads entries from the file as it needs
     them: --compress stores them as LZ4 blocks (python-lz4; a third of the size), --first puts the shaders of the
     recipes the boot builds first and in their order, so that it reads them in one go.
  3. Misses: shaders the PS4 asked for and the pack lacked are logged ("gfx_shader: miss: ...") and written to its miss
     directory (/data/FFRL00001/shader-miss: <key>.miss and code/<code hash>.bin). Copy that directory here and
         python tools/make_shader_pack.py misses <dir> [--cache build/shader-cache] [--xlate build/xlate/publish/totk_xlate.exe]
     translates each into the cache under the key the PS4 will look for (computing the use mask and final key of
     shaders whose mask was unknown); then pack again. The PS4's miss directory is never emptied, so a pull holds the
     misses of every run since: records whose entry the cache already has are skipped and counted ("already there").
     Several records of one code can end in one entry (provisional records differ in answers outside the use mask).
  4. Harvest: FF_SHADER_HARVEST=<dir> on Linux (gfx_shader.c gfx_shader_harvest) writes a miss record with default
     answers for every program the game sets (nvnProgramSetShaders), drawn yet or not, that the pack / cache lacks:
         FF_SHADER_HARVEST=build/live-linux/harvest FF_XLATE_SUBGROUP=64 FF_NVN=vulkan build/live-linux/ffrs_live_gfx ...
         python tools/make_shader_pack.py misses build/live-linux/harvest
  5. Check: python tools/make_shader_pack.py check <miss or harvest dir> [--pack build/ffrs_shaders.pack]
     counts the records a pack covers and lists the rest.

Pack layout (little endian, gfx_shader.c): "FFSPACK1", u32 version 1, u32 uses, u32 shaders, u32 0, translator
identity[32], host[16] (NUL padded); uses sorted by name {name[32], u32 tex, img, attrs, fouts}; shaders sorted by key
{key[32], u64 spv offset, u64 res.json offset, u32 spv bytes, u32 res.json bytes}; then the blobs. Version 2 (--compress):
{key[32], u64 offset, u32 stored bytes, u32 spv bytes, u32 res.json start, u32 res.json bytes}; the entry is the SPIR-V
with the res.json behind it, one LZ4 block when fewer bytes are stored than both have.
"""
import argparse
import hashlib
import json
import os
import struct
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
KEY_VERSION = 1
PS4_HOST = "f64=1 sg=64"


def read(p, mode="rb"):
    with open(p, mode) as f:
        return f.read()


def write(p, data):
    tmp = p + ".tmp"
    with open(tmp, "wb") as f:
        f.write(data)
    os.replace(tmp, p)


# ---------------------------------------------------------------- pack
# Particle vertex programs observed in the velocity, opaque and translucent passes.
# Additional paired six-index motion and material passes from captures 021-030.
PARTICLE_VS = {"c579cc79029d380b", "3ce74f7abebc6af4", "25a61b137ddc2b60",
               "53de65db23b1655e", "079cc9331bf2ff46", '7024a9b76fa4a8a3',
               "368263ba063d70fe", "2c5deae63e4abb94", "8c9ab5abdda30857",
               "95c24a6f82832821", "cac9ac4f4aec0a4f", "332ace2843d80c6b"}


def particle_bounds(spv, res):
    """Bound scalar texel-buffer indices. Never sample adjacent particle storage."""
    w = struct.unpack("<%dI" % (len(spv) // 4), spv)
    ops = []
    buffers, images = set(), set()
    int32 = boolean = bool4 = float4 = scalar = 0
    i = 5
    while i < len(w):
        size, op = w[i] >> 16, w[i] & 65535
        if not size or size > len(w) - i:
            raise ValueError("Invalid particle module")
        a = w[i+1:i+size]
        ops.append((op, a))
        if op == 20:
            boolean = a[0]
        if op == 21 and a[1:] == (32, 1):
            int32 = a[0]
        if op == 22 and a[1] == 32:
            scalar = a[0]
        if op == 23 and a[2] == 4:
            if a[1] == boolean:
                bool4 = a[0]
            if a[1] == scalar:
                float4 = a[0]
        if op == 25 and a[2] == 5:
            buffers.add(a[0])
        if op == 100 and a[0] in buffers:
            images.add(a[1])
        i += size
    assert boolean and int32 and float4 and images
    # The translator builds an OpSampledImage just to strip the sampler
    # immediately with OpImage. A buffer fetch has no filtering or address
    # modes. Reuse its loaded image and avoid a 32-sampler array per draw.
    meta = json.loads(res)
    sampler_slots = {t["binding"] for t in meta["textures"]
                     if t["type"] == 0 and t["array"] == 32}
    removed = {a[0] for op, a in ops if op == 71 and a[1] == 33 and a[2] in sampler_slots}
    if sampler_slots:
        assert len(removed) == len(sampler_slots)
        sampled = {}
        cleaned = []
        for op, a in ops:
            if op in (5, 71) and a[0] in removed:
                continue
            if op == 59 and a[1] in removed:
                continue
            if op in (65, 61) and a[2] in removed:
                removed.add(a[1])
                continue
            if op == 86 and a[3] in removed:
                sampled[a[1]] = a[2]
                continue
            if op == 100 and a[2] in sampled:
                assert a[0] in buffers
                op, a = 83, (a[0], a[1], sampled.pop(a[2]))  # OpCopyObject
            cleaned.append((op, a))
        assert not sampled
        ops = cleaned
        meta["textures"] = [t for t in meta["textures"] if t["binding"] not in sampler_slots]
        res = json.dumps(meta).encode()
    out = list(w[:5])

    def emit(op, *args):
        out.append(((len(args)+1) << 16) | op)
        out.extend(args)

    def fresh():
        out[3] += 1
        return out[3]-1

    declared = False
    for op, a in ops:
        if op == 54 and not declared:
            if not bool4:
                bool4 = fresh()
                emit(23, bool4, boolean, 4)
            zero, blank = fresh(), fresh()
            emit(46, int32, zero)
            emit(46, float4, blank)
            declared = True
        if op != 95 or a[2] not in images:
            emit(op, *a)
            continue
        typ, dest, image, coord, *rest = a
        assert typ == float4
        limit, valid, safe, result, mask = (fresh() for _ in range(5))
        emit(104, int32, limit, image)  # OpImageQuerySize in texels
        emit(176, boolean, valid, coord, limit)  # unsigned also rejects negative
        emit(169, int32, safe, valid, coord, zero)
        emit(95, typ, result, image, safe, *rest)
        emit(80, bool4, mask, valid, valid, valid, valid)
        emit(169, typ, dest, mask, result, blank)
    return struct.pack("<%dI" % len(out), *out), res


def repair_compute(spv, res):
    """Repairs for two exact translator outputs. Never mutate the source cache."""
    digest = hashlib.sha256(spv).hexdigest()
    if digest in ("dd52ff6d17c20b1fb267381c76ca6331b95c21fd6dae391e24c3197592338094",
                  "78481e36d1d87172bb984821211601327828fc5a8a3eb9ba010aadc440ae30cd"):   # (before / after FF patch 0001)
        # Rg32ui storage requires OpCapability StorageImageExtendedFormats (49).
        return spv[:20] + struct.pack("<II", 2 << 16 | 17, 49) + spv[20:], res
    if digest != "d9f4cf066acf925f2e5cfd7405bc501bc077f9642637d6230acd84729e815172":
        return spv, res
    # A missing type hint made the 4x4x4 volume kernel query a 2D extent
    # and then read its nonexistent Z. Binding 1 is used only for size.
    # Reuse the module's existing 3D sampler, pointer and ivec3 types.
    meta = json.loads(res)
    tex = meta["textures"][0]
    assert (tex["binding"], tex["handle"], tex["type"]) == (1, 72, 3)
    tex["type"] = 4
    words = struct.unpack("<%dI" % (len(spv)//4), spv)
    out = list(words[:5])
    i = 5
    while i < len(words):
        size = words[i] >> 16
        inst = list(words[i:i+size])
        i += size
        op = inst[0] & 65535
        if op == 59 and inst[2] == 24:
            inst[1] = 27
            variable = inst
            continue
        if op in (61, 100, 103):
            inst[1] = {21: 26, 20: 25, 90: 131}.get(inst[1], inst[1])
        out.extend(inst)
        if op == 32 and inst[1] == 27:
            out.extend(variable)
    return struct.pack("<%dI" % len(out), *out), json.dumps(meta).encode()


def cache_entries(cache, host, uses, shaders, left):
    """Adds a cache's use masks {name: masks} and entries {key: (spv, res)}, those that are not there yet"""
    use_dir = os.path.join(cache, "use")
    for n in sorted(os.listdir(use_dir)) if os.path.isdir(use_dir) else []:
        if not n.endswith(".use") or len(n) != 68:
            continue
        try:
            m = [int(x, 16) for x in read(os.path.join(use_dir, n), "r").split()]
        except ValueError:
            continue
        if len(m) == 4:
            uses.setdefault(bytes.fromhex(n[:64]), m)
    for n in sorted(os.listdir(cache)):
        k = n[:64]
        if not n.endswith(".spv") or len(n) != 68 or bytes.fromhex(k) in shaders:
            continue
        res_p, host_p = os.path.join(cache, k + ".res.json"), os.path.join(cache, k + ".host")
        if not os.path.exists(res_p):
            continue
        if host != "any":
            if not os.path.exists(host_p):
                left["without a .host note"] += 1
                continue
            if read(host_p, "r").strip() != host:
                left["for other hosts"] += 1
                continue
        spv, res = read(os.path.join(cache, n)), read(res_p)
        if len(spv) < 20 or len(spv) % 4 or struct.unpack_from("<I", spv)[0] != 0x07230203:
            print(f"skipped {k}: not SPIR-V")
            continue
        if k[:16] in PARTICLE_VS and not os.getenv("FF_KEEP_PARTICLE_SPV"):
            spv, res = particle_bounds(spv, res)
        shaders[bytes.fromhex(k)] = repair_compute(spv, res)


def cmd_pack(a):
    caches, xid = a.cache or [os.path.join(ROOT, "build", "shader-cache")], None
    for cache in caches:
        xid_path = os.path.join(cache, "xlate.id")
        if not os.path.exists(xid_path):
            sys.exit(f"no {xid_path}: the cache has no translator identity (run the Linux build with the translator once)")
        x = bytes.fromhex(read(xid_path, "r").strip())
        if len(x) != 32:
            sys.exit("xlate.id is not 64 hex digits")
        if x != (xid or x):
            sys.exit(f"{cache} was filled by another translator than {caches[0]}")
        xid = x
    host, uses, shaders, left = a.host, {}, {}, {"for other hosts": 0, "without a .host note": 0}
    for cache in caches:
        cache_entries(cache, host, uses, shaders, left)
    order = {}   # the entries' places in the file: the recipes' shaders in the recipes' order, then the rest
    for p in a.first or []:
        d = read(p)
        for o in range(0, len(d) - 1135, 1136):   # (vk_backend.c PipelineRecipe)
            for k in (d[o + 16:o + 48], d[o + 48:o + 80]):
                if k in shaders:
                    order.setdefault(k, len(order))
    hdr = b"FFSPACK1" + struct.pack("<IIII", 2 if a.compress else 1, len(uses), len(shaders), 0) + xid + host.encode()[:16].ljust(16, b"\0")
    assert len(hdr) == 72
    table_end = 72 + 48 * len(uses) + 56 * len(shaders)
    out = bytearray(hdr)
    for name, m in sorted(uses.items()):
        out += name + struct.pack("<4I", *m)
    if a.compress:
        try:
            from lz4.block import compress
        except ImportError:
            sys.exit("--compress needs python-lz4")
    blobs, rows, same = bytearray(), {}, {}
    for key in sorted(shaders, key=lambda k: (order.get(k, len(order)), k)):
        spv, res = shaders[key]
        at = table_end + len(blobs)
        if a.compress:
            if (spv, res) in same:
                rows[key] = same[spv, res]
                continue
            b = compress(spv + res, mode="high_compression", compression=12, store_size=False)
            if len(b) >= len(spv) + len(res):
                b = spv + res
            blobs += b
            rows[key] = same[spv, res] = struct.pack("<QIIII", at, len(b), len(spv), len(spv), len(res))
            continue
        blobs += spv
        blobs += b"\0" * (-len(blobs) % 8)
        ro = table_end + len(blobs)
        blobs += res
        blobs += b"\0" * (-len(blobs) % 8)
        rows[key] = struct.pack("<QQII", at, ro, len(spv), len(res))
    for key in sorted(shaders):
        out += key + rows[key]
    assert len(out) == table_end
    out += blobs
    os.makedirs(os.path.dirname(os.path.abspath(a.out)), exist_ok=True)
    write(a.out, bytes(out))
    print(f"{a.out}: {len(shaders)} shaders for \"{host}\", {len(uses)} use masks, {len(out) / 1048576:.1f} MiB "
          f"({sum(len(s) + len(r) for s, r in shaders.values()) / 1048576:.1f} MiB of shaders, translator {xid.hex()[:16]}; "
          f"left out: {', '.join(f'{n} {k}' for k, n in left.items())})")
    if not shaders:
        print("no shaders: collect with FF_XLATE_SUBGROUP=64 on Linux first (or --host any)")


def lz4_block(src, raw):
    """Decodes an LZ4 block of `raw` bytes, without python-lz4 too"""
    try:
        import lz4.block
        return lz4.block.decompress(src, uncompressed_size=raw)
    except ImportError:
        pass
    out, i, n = bytearray(), 0, len(src)
    while i < n:
        t = src[i]
        i += 1
        k = t >> 4
        if k == 15:
            b = 255
            while b == 255:
                b = src[i]
                i += 1
                k += b
        out += src[i:i + k]
        i += k
        if i >= n:
            break
        d = src[i] | src[i + 1] << 8
        i += 2
        k = (t & 15) + 4
        if k == 19:
            b = 255
            while b == 255:
                b = src[i]
                i += 1
                k += b
        p = bytes(out[-d:]) if d <= k else bytes(out[-d:len(out) - d + k])
        out += (p * (k // len(p) + 1))[:k]
    if len(out) != raw:
        raise ValueError("damaged LZ4 block")
    return bytes(out)


def pack_entries(b):
    """(key, spv, res.json) of every entry of a pack's bytes"""
    ver, nu, ns = struct.unpack_from("<III", b, 8)
    if b[:8] != b"FFSPACK1" or ver not in (1, 2):
        raise SystemExit("not a shader pack this version reads")
    for o in range(72 + 48 * nu, 72 + 48 * nu + 56 * ns, 56):
        if ver == 1:
            so, ro, sn, rn = struct.unpack_from("<QQII", b, o + 32)
            yield b[o:o + 32], b[so:so + sn], b[ro:ro + rn]
            continue
        at, stored, sn, ra, rn = struct.unpack_from("<QIIII", b, o + 32)
        d = b[at:at + stored]
        d = lz4_block(d, ra + rn) if stored < ra + rn else d
        yield b[o:o + 32], d[:sn], d[ra:]


# ---------------------------------------------------------------- misses
OP_DECORATE, OP_VARIABLE, DEC_LOCATION, SC_INPUT, SC_OUTPUT = 71, 59, 30, 1, 3


def io_masks(spv):
    """Input and Output Location masks, as gfx_shader.c reflect_spirv sets in_mask / out_mask."""
    w = struct.unpack("<%dI" % (len(spv) // 4), spv)
    loc, ins, outs, i = {}, 0, 0, 5
    while i < len(w):
        op, n = w[i] & 0xffff, w[i] >> 16
        if not n:
            break
        if op == OP_DECORATE and n >= 4 and w[i + 2] == DEC_LOCATION:
            loc[w[i + 1]] = w[i + 3]
        elif op == OP_VARIABLE and n >= 4:
            var, sc = w[i + 2], w[i + 3]
            if var in loc and loc[var] < 32:
                if sc == SC_INPUT:
                    ins |= 1 << loc[var]
                elif sc == SC_OUTPUT:
                    outs |= 1 << loc[var]
        i += n
    return ins, outs


def masked_answers(ans, m):
    """gfx_shader.c pack_answers with a use mask: tex[32], img_type[32], img_format[32], attr[32], fout[8], shared u32."""
    tex, img, attrs, fouts = m
    o = bytearray(ans)
    for i in range(32):
        if not tex >> i & 1:
            o[i] = 0
        if not img >> i & 1:
            o[32 + i] = 0
            o[64 + i] = 0
        if not attrs >> i & 1:
            o[96 + i] = 0
    for i in range(8):
        if not fouts >> i & 1:
            o[128 + i] = 0
    return bytes(o)


def host_path(p, windows):
    p = os.path.abspath(p)
    if windows and p.startswith("/mnt/") and len(p) > 6 and p[6] == "/":
        return p[5].upper() + ":\\" + p[7:].replace("/", "\\")
    return p


def cmd_misses(a):
    cache = os.path.abspath(a.cache)
    os.makedirs(os.path.join(cache, "code"), exist_ok=True)
    os.makedirs(os.path.join(cache, "use"), exist_ok=True)
    jobs = [[] for _ in range(max(1, a.jobs))]   # each its own translator; the records of one code go to one of them
    have, finals = 0, set()
    for n in sorted(os.listdir(a.dir)):
        if not n.endswith(".miss"):
            continue
        f = read_miss(os.path.join(a.dir, n))
        known = final_key(f, cache)   # a miss directory outlives runs: records the cache already has are skipped
        if known and not a.force and all(os.path.exists(os.path.join(cache, known + e)) for e in (".spv", ".res.json")):
            if not os.path.exists(os.path.join(cache, known + ".host")):
                write(os.path.join(cache, known + ".host"), (f["host"] + "\n").encode())
            finals.add(known)
            have += 1
            continue
        jobs[int(f["code_hash"][:8], 16) % len(jobs)].append((n[:-5], f))
    done = failed = 0
    with ThreadPoolExecutor(len(jobs)) as pool:
        for keys, bad in pool.map(lambda job: translate(a, cache, job), jobs):
            done += len(keys)
            finals.update(keys)
            failed += bad
    print(f"{done} translated into {cache}, {failed} failed, {have} already there (records of earlier runs); "
          f"{len(finals)} distinct entries; pack again to ship them")


def translate(a, cache, records):
    """Translates [(name, record)] with one translator process: (final keys, number of failures)"""
    if not records:
        return [], 0
    windows = a.xlate.lower().endswith(".exe")
    serve = subprocess.Popen([a.xlate, "--serve"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, bufsize=1)
    keys, failed = [], 0
    for name, f in records:
        req = json.loads(f["request"])
        code_src = os.path.join(a.dir, req["job"]["code"])
        code_dst = os.path.join(cache, "code", f["code_hash"] + ".bin")
        if not os.path.exists(code_dst):
            write(code_dst, read(code_src))
        req["job"]["code"] = host_path(code_dst, windows)
        req["out"] = host_path(cache, windows)
        serve.stdin.write(json.dumps(req, separators=(",", ":")) + "\n")
        serve.stdin.flush()
        reply = serve.stdout.readline().strip()
        if not reply.startswith("ok "):
            print(f"{name}: {reply}")
            failed += 1
            continue
        key = name
        if f["magic"] == "FFSP":   # the use mask is new: store it, then the entry under its final key
            res = json.loads(read(os.path.join(cache, name + ".res.json")))
            ins, outs = io_masks(read(os.path.join(cache, name + ".spv")))
            tex = sum(1 << i for i in res.get("tex_queried", []) if 0 <= i < 32)
            img = sum(1 << i for i in res.get("img_queried", []) if 0 <= i < 32)
            m = (tex, img, ins if f["stage"] == "vs" else 0, outs & 0xff if f["stage"] == "ps" else 0)
            xid, ch = bytes.fromhex(f["xlate_id"]), bytes.fromhex(f["code_hash"])
            uname = hashlib.sha256(b"FFSU" + xid + ch).hexdigest()
            write(os.path.join(cache, "use", uname + ".use"), ("%08x %08x %08x %08x\n" % m).encode())
            key = hashlib.sha256(b"FFSK" + struct.pack("<I", KEY_VERSION) + xid + f["host"].encode() + ch +
                                 masked_answers(bytes.fromhex(f["answers"]), m)).hexdigest()
            for ext in (".spv", ".res.json"):
                src, dst = os.path.join(cache, name + ext), os.path.join(cache, key + ext)
                if os.path.exists(dst):
                    os.remove(src)
                else:
                    os.replace(src, dst)
        write(os.path.join(cache, key + ".host"), (f["host"] + "\n").encode())
        keys.append(key)
        if not a.quiet:
            print(f"{name} -> {key} ({f['stage']})")
    serve.stdin.close()
    serve.wait(timeout=30)
    return keys, failed


def read_miss(path):
    f = {}
    for line in read(path, "r").splitlines():
        k, _, v = line.partition(" ")
        f[k] = v
    return f


def use_mask(xid, code_hash, cache=None, pack_uses=None):
    name = hashlib.sha256(b"FFSU" + xid + code_hash).digest()
    if pack_uses is not None and name in pack_uses:
        return pack_uses[name]
    if cache:
        p = os.path.join(cache, "use", name.hex() + ".use")
        if os.path.exists(p):
            try:
                m = tuple(int(x, 16) for x in read(p, "r").split())
                return m if len(m) == 4 else None
            except ValueError:
                return None
    return None


def final_key(f, cache=None, pack_uses=None):
    """The key gfx_shader.c looks for once the code's use mask is known: the record's name for an FFSK record, else
    computed from the use mask (cache use/ file or pack); None while the mask is unknown."""
    xid, ch = bytes.fromhex(f["xlate_id"]), bytes.fromhex(f["code_hash"])
    m = use_mask(xid, ch, cache, pack_uses)
    if m is None:
        return None
    return hashlib.sha256(b"FFSK" + struct.pack("<I", KEY_VERSION) + xid + f["host"].encode() + ch +
                          masked_answers(bytes.fromhex(f["answers"]), m)).hexdigest()


def load_pack(path):
    b = read(path)
    if b[:8] != b"FFSPACK1":
        sys.exit(f"{path}: not a shader pack")
    nu, ns = struct.unpack_from("<II", b, 12)
    uses, keys, o = {}, set(), 72
    for _ in range(nu):
        uses[b[o:o + 32]] = struct.unpack_from("<4I", b, o + 32)
        o += 48
    for _ in range(ns):
        keys.add(b[o:o + 32].hex())
        o += 56
    return b[24:56], b[56:72].rstrip(b"\0").decode(), uses, keys


# ---------------------------------------------------------------- check
def cmd_check(a):
    """Which records of a miss (or harvest) directory a pack would find: a record is covered when the pack has the
    code's use mask and the entry under the resulting key."""
    xid, host, uses, keys = load_pack(a.pack)
    cov = nomask = missing = other = 0
    finals, miss_names = set(), []
    for n in sorted(os.listdir(a.dir)):
        if not n.endswith(".miss"):
            continue
        f = read_miss(os.path.join(a.dir, n))
        if bytes.fromhex(f["xlate_id"]) != xid or f["host"] != host:
            other += 1
            continue
        k = final_key(f, None, uses)
        if k is None:
            nomask += 1
            miss_names.append(n[:-5] + " (use mask unknown)")
        elif k in keys:
            cov += 1
            finals.add(k)
        else:
            missing += 1
            miss_names.append(n[:-5])
    print(f"{a.pack}: {len(keys)} shaders; of the records in {a.dir}: {cov} covered ({len(finals)} distinct entries), "
          f"{missing} not packed under a known use mask, {nomask} with an unknown use mask, {other} for another "
          f"translator or host")
    for m in miss_names[:a.list]:
        print("  missing", m)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("pack", help="pack a shader cache")
    p.add_argument("--cache", action="append", help="shader cache (default: build/shader-cache; may be given again)")
    p.add_argument("--compress", action="store_true", help="LZ4 entries (01.19 and later read them)")
    p.add_argument("--first", action="append", metavar="NXJ", help="recipes whose shaders come first in the file")
    p.add_argument("--host", default=PS4_HOST, help='host answers of the entries to pack (default "%s"; any: all)' % PS4_HOST)
    p.add_argument("--out", default=os.path.join(ROOT, "build", "ffrs_shaders.pack"))
    m = sub.add_parser("misses", help="translate a PS4 miss directory into the cache")
    m.add_argument("dir")
    m.add_argument("--cache", default=os.path.join(ROOT, "build", "shader-cache"))
    publish = os.path.join(ROOT, "build", "xlate", "publish")
    m.add_argument("--xlate", default=os.path.join(publish, "totk_xlate" if os.path.exists(os.path.join(publish, "totk_xlate")) else "totk_xlate.exe"))
    m.add_argument("--force", action="store_true", help="translate records the cache already has, too")
    m.add_argument("--jobs", type=int, default=1, help="translators side by side")
    m.add_argument("--quiet", action="store_true", help="no line per translation")
    c = sub.add_parser("check", help="how many records of a miss / harvest directory a pack covers")
    c.add_argument("dir")
    c.add_argument("--pack", default=os.path.join(ROOT, "build", "ffrs_shaders.pack"))
    c.add_argument("--list", type=int, default=20, help="records to list that the pack lacks")
    a = ap.parse_args()
    {"pack": cmd_pack, "misses": cmd_misses, "check": cmd_check}[a.cmd](a)


if __name__ == "__main__":
    main()
