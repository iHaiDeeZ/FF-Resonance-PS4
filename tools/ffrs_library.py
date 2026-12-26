#!/usr/bin/env python3
"""The game's own list of shaders and pipelines, read offline from the user's dump (tools/ffrs_archive.py: the formats).

A console run records only what was drawn. The dump holds every shader (74,244), which material and vertex factory each
belongs to, and which material every renderer of every Niagara system uses. From these this tool derives the shader
records and pipeline recipes of effects nobody has cast yet, in the forms the port already uses:

  python tools/ffrs_library.py index                       build/library/index.pkl (about a minute, 5 processes)
  python tools/ffrs_library.py validate                    the derivation against what the console recorded
  python tools/ffrs_library.py report                      counts, and what the pack covers
  python tools/ffrs_library.py list OUT.tsv [--types]      every shader: library, number, stage, code hash, shared memory
                                                           bytes (nx2jaguar_ahead.py --index)
  python tools/ffrs_library.py records OUT [--set battle]  miss records (make_shader_pack.py misses OUT --jobs 5, then prune, pack)
                                                           (--set world: ground, buildings, props, light and screen materials
                                                           of every map; without --set: the effects and the world)
  python tools/ffrs_library.py prune CACHE                 takes out what was translated under answers nobody can know
  python tools/ffrs_library.py --pack PACK recipes OUT.nxj [--set battle]    recipes for those shaders (in the pack only)

Needs python-unicorn (the game's Oodle decoder runs in it); python-lz4 makes the first run faster.

How a pipeline is derived. A Niagara system's sprite, mesh or ribbon renderer names a material: with the renderer's vertex
factory that gives one FMeshMaterialShaderMap, and in it the vertex and pixel shader of each pass. All state left is
fixed per vertex factory (vertex layout) and per pass and blend mode (targets, blending); both parts are taken from
pipelines the console recorded, never invented: a vertex factory or a pass without a recorded pipeline is left out.
How a key is derived. Of the answers in a shader's key, the console's records show only fixed ones for these shaders:
queried texture slots are buffers, vertex attributes are floats but for the bone indices, colour outputs are floats, a
Niagara simulation's three images are its Int, Float and count buffers; a landscape's vertex numbers are integers. `validate`
recomputes every recorded key.
The world (--set world). A map draws its static, instanced, spline, skinned and landscape meshes with the materials its
packages name, in the passes below; the console records nothing of a material before its vertex shader is there, so a pack
made from records alone leaves whole areas empty (01.20: the overworld).
"""
import argparse
import collections
import hashlib
import json
import os
import pickle
import re
import struct
import sys
import time
from multiprocessing import Pool

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ffrs_archive as fa
import make_shader_pack as sp

ROOT = fa.ROOT
HOST = sp.PS4_HOST
AR = None   # each process its own


# ---------------------------------------------------------------- the index
def _init(title, work):
    global AR, NAMES, FACTORIES
    AR = fa.Archive(title, work)
    AR.oodle_ready()
    NAMES = pickle.load(open(os.path.join(work, "names.pkl"), "rb"))
    f = [struct.pack("<Q", h) for h, s in NAMES.items() if "VertexFactory" in s]
    FACTORIES = re.compile(b"|".join(re.escape(x) for x in f))


def _group(job):
    lib, g, first, n = job
    L = _group.libs.setdefault("libs", None) or _group.libs.update(libs=AR.libraries()) or _group.libs["libs"]
    L = L[lib]
    d = AR.group(L, g)
    ms, out = L.members[g], []
    for k, s in enumerate(ms):
        freq, _, at = L.shaders[s]
        end = L.shaders[ms[k + 1]][2] if k + 1 < len(ms) else len(d)
        x = fa.parse_shader(freq, d[at:end])
        out.append((lib, s, freq, x.code_hash() if x else None, x.name if x else "", len(x.code) if x else 0,
                    struct.unpack_from("<I", x.control, 0x754)[0] if x and freq == 5 else 0))
    return out


_group.libs = {}
RENDERERS = {fa.script_import(f"/Script/Niagara.Niagara{k}RendererProperties"): k for k in
             ("Sprite", "Ribbon", "Mesh", "Light", "Decal", "Component", "Volume")}


def _package(job):
    """A package: its frozen shader maps, its material's blend mode, its Niagara renderers"""
    pid, chunk, maps, imported = job
    d = AR.chunk(chunk)
    at = sorted((d.find(bytes.fromhex(h)), h) for h in maps)
    mesh = []
    if maps:
        for o, vf, rows, pipes in fa.mesh_shader_maps(d, NAMES, FACTORIES):
            h = next((h for q, h in at if q > o), None)   # the hash follows the frozen image it belongs to
            if h:
                mesh.append((h, vf, rows, pipes))
    p = fa.Package(d)
    blend, render, imps = None, [], p.package_imports()
    for i, e in enumerate(p.exports):
        kind = RENDERERS.get(e[4])
        if kind:
            x, refs = p.data(i), []
            for o in range(len(x) - 3):   # object references: negative import indices
                v, = struct.unpack_from("<i", x, o)
                if v < 0 and -v - 1 in imps and imps[-v - 1] < len(imported):
                    refs.append(imported[imps[-v - 1]])
            render.append((kind, refs))
        elif blend is None and maps:
            blend = fa.blend_override(p.data(i))
    return pid, mesh, blend, render


def leaf(path):
    return path.rsplit("/", 1)[-1].split(".")[0]


def build_index(title, work, jobs):
    os.makedirs(work, exist_ok=True)
    t0 = time.time()
    ar = fa.Archive(title, work)
    ar.oodle_ready()
    names = fa.program_names(open(os.path.join(work, "main.img"), "rb").read())
    pickle.dump(names, open(os.path.join(work, "names.pkl"), "wb"))
    files, (imports, maps) = ar.files(), ar.packages()
    path = {struct.unpack("<Q", ar.ids[i][:8])[0]: f for f, i in files.items() if ar.ids[i][11] == 1}
    chunk = {struct.unpack("<Q", ar.ids[i][:8])[0]: i for i in files.values() if ar.ids[i][11] == 1}
    libs = ar.libraries()
    types = {"game": fa.shader_types(ar.pak_file("ShaderTypeInfo-FFRS-SF_GLSL_SWITCH-SP_GLSL_SWITCH.stinfo"), names),
             "global": fa.shader_types(ar.pak_file("ShaderTypeInfo-Global-SF_GLSL_SWITCH-SP_GLSL_SWITCH.stinfo"), names)}
    with Pool(jobs, _init, (title, work)) as pool:
        work1 = [(l, g, 0, 0) for l, L in libs.items() for g in range(len(L.groups))]
        code, shaders, bad = {l: [None] * len(L.shaders) for l, L in libs.items()}, {}, 0
        for rows in pool.imap_unordered(_group, work1, chunksize=16):
            for l, s, freq, h, name, n, shared in rows:
                code[l][s] = h
                if h:
                    shaders.setdefault(h, (l, s, freq, types[l][s], name, n, shared))
                bad += h is None
        print(f"{sum(map(len, code.values()))} shaders, {len(shaders)} distinct, {bad} without a program (or geometry shaders) "
              f"({time.time() - t0:.0f} s)")
        niagara = [p for p, f in path.items() if leaf(f).startswith(("NS_", "NE_")) or "/Niagara/" in f]
        # one package for each shader map (many share one), every Niagara system, and every material for its blend mode
        want = {p: maps.get(p, []) for p in set(niagara) | set(maps)}
        work2 = [(p, chunk[p], m, imports.get(p, ())) for p, m in want.items() if p in chunk]
        mesh, blend, render = {}, {}, {}
        for p, ms, b, r in pool.imap_unordered(_package, work2, chunksize=16):
            for h, vf, rows, pipes in ms:
                sh = libs["game"].maps[h]
                if any(i >= len(sh) for _, _, i in rows):
                    continue
                e = mesh.setdefault((h, vf), {})
                for t, perm, i in rows:
                    e[t, perm] = code["game"][sh[i]]
                for t, st in pipes:
                    e[t] = tuple(code["game"][sh[i]] if i is not None and i < len(sh) else None for i in st)
            if b is not None:
                blend[p] = b
            if r:
                render[p] = r
    index = dict(code=code, shaders=shaders, maps={p: m for p, m in maps.items()}, path=path, chunk=chunk, imports=imports,
                 mesh=mesh, blend=blend, render=render, library={h: s for h, s in libs["game"].maps.items()},
                 group={l: [s[1] for s in L.shaders] for l, L in libs.items()})
    pickle.dump(index, open(os.path.join(work, "index.pkl"), "wb"))
    print(f"{len(maps)} packages with shader maps, {len(libs['game'].maps)} maps, {len(mesh)} (map, vertex factory) pairs, "
          f"{len(render)} Niagara systems with {sum(map(len, render.values()))} renderers ({time.time() - t0:.0f} s)")


# ---------------------------------------------------------------- what the effects use
FACTORY = {"Sprite": "FNiagaraSpriteVertexFactory", "Ribbon": "FNiagaraRibbonVertexFactory",
           "Mesh": "FNiagaraMeshVertexFactory"}
SETS = {   # by the folder of the Niagara system
    "battle": ("Effect/03_SKL/", "Effect/04_BTL/", "Effect/01_CMN/", "Effect/02_CHR/", "Sequencer/Battle/"),
    "field": ("Effect/05_BG/", "UI/", "BP/", "Env/"),
    "event": ("Effect/07_EV/", "Sequencer/Event/")}


WORLD = "world"
WORLD_FACTORIES = ("FLocalVertexFactory", "FInstancedStaticMeshVertexFactory", "FLandscapeVertexFactory", "FLandscapeTileVertexFactory",
                   "FSplineMeshVertexFactory", "TGPUSkinVertexFactoryDefault", "TGPUSkinVertexFactoryUnlimited",
                   "FGeometryCollectionVertexFactory", "FGeometryCacheVertexVertexFactory")
ENGINE_MATERIALS = ("WorldGridMaterial", "DefaultMaterial")   # stand in for solid materials in the depth and shadow passes
# material shaders without a vertex factory, and what a landscape needs
SCREEN_TYPES = ("FLightFunctionPS", "FTranslucentLightingInjectPS", "FPostProcessMaterialPS", "FDeferredDecalPS", "FDeferredDecalEmissivePS",
                "FVolumetricFogLightFunctionPS", "FBuildLandscapeTileDataCS", "TSlateMaterialShaderPSDefault",
                "TSlateMaterialShaderPSBorder", "TSlateMaterialShaderPSGrayscaleFont", "TSlateMaterialShaderPSRoundedBox")


class Index:
    def __init__(self, work):
        p = os.path.join(work, "index.pkl")
        if not os.path.exists(p):
            sys.exit(f"no {p}: run `ffrs_library.py index` first")
        self.__dict__.update(pickle.load(open(p, "rb")))
        self.where = collections.defaultdict(set)   # code hash: {(map, vertex factory, pass type, permutation or stage)}
        for (h, vf), e in self.mesh.items():
            for k, v in e.items():
                if isinstance(v, tuple):
                    for i, c in enumerate(v):
                        if c:
                            self.where[c].add((h, vf, k, i))
                elif v:
                    self.where[v].add((h, vf) + k)
        self.owners = collections.defaultdict(list)
        for p, ms in self.maps.items():
            for h in ms:
                self.owners[h].append(p)

    def name(self, p):
        return leaf(self.path.get(p, "?"))

    def material(self, p):
        return self.name(p).upper().startswith(("MI_", "M_", "MM_"))

    def parents(self, p):
        return [q for q in self.imports.get(p, ()) if q != p and self.material(q)]

    def chain(self, p):
        """a material instance, its parent, ..."""
        out = [p]
        while not self.name(out[-1]).upper().startswith("M_"):
            q = [q for q in self.parents(out[-1]) if q not in out]
            if not q:
                break
            out.append(q[0])
        return out

    def map_of(self, p):
        """the package whose shader maps a material draws with: its own, else its nearest parent's"""
        return next((q for q in self.chain(p) if q in self.maps), None)

    def blend_of(self, p):
        return next((self.blend[q] for q in self.chain(p) if q in self.blend), None)

    def systems(self, which):
        """Niagara systems of a set (None: all)"""
        if which is None:
            return list(self.render)
        out = []
        for p in self.render:
            f = self.path[p].split("/Content/", 1)[-1]
            if any(f.startswith(x) for w in which for x in SETS[w]):
                out.append(p)
        return out

    def niagara_uses(self, systems):
        """{(material package, map, vertex factory): Niagara systems}"""
        out = collections.defaultdict(set)
        for ns in systems:
            for kind, refs in self.render[ns]:
                if kind not in FACTORY:
                    continue
                mats = {q for q in refs if self.material(q)}
                if not mats:   # a mesh renderer without overrides: the mesh's own materials
                    mats = {m for q in refs for m in self.imports.get(q, ()) if self.material(m)}
                for m in mats:
                    q = self.map_of(m)
                    for h in self.maps.get(q, ()):
                        if (h, FACTORY[kind]) in self.mesh:
                            out[m, h, FACTORY[kind]].add(ns)
        return out

    def world_materials(self):
        """The materials of every map: what the levels reach through their packages, and what any other package outside
        the effects names (meshes and blueprints the game loads by name). Landscapes are their level's own."""
        rel = lambda p: self.path.get(p, "?").split("/Content/")[-1]
        levels = [p for p, f in self.path.items() if f.endswith(".umap")]
        out, seen, todo = {p for p in levels if p in self.maps}, set(levels), list(levels)
        while todo:
            for q in self.imports.get(todo.pop(), ()):
                if q not in seen and q not in self.render:
                    seen.add(q)
                    if self.material(q):
                        out.add(q)
                    else:
                        todo.append(q)
        for p, imported in self.imports.items():
            if p not in self.render and not self.material(p) and not rel(p).startswith("Effect/"):
                out |= {q for q in imported if self.material(q)}
        return out | {p for p in self.path if self.name(p) in ENGINE_MATERIALS}

    def world_uses(self):
        """{(map, vertex factory): material packages}"""
        out = collections.defaultdict(set)
        for m in self.world_materials():
            for h in self.maps.get(m if m in self.maps else self.map_of(m), ()):
                for vf in WORLD_FACTORIES:
                    if (h, vf) in self.mesh:
                        out[h, vf].add(m)
        return out

    def simulations(self, systems):
        """{code hash of a Niagara GPU simulation: systems}"""
        out = collections.defaultdict(set)
        for ns in systems:
            for h in self.maps.get(ns, ()):
                for s in self.library.get(h, ()):
                    c = self.code["game"][s]
                    if c and self.shaders[c][3][0] == "FNiagaraShader":
                        out[c].add(ns)
        return out


NOLM, VOLUME = "FNoLightMapPolicy", "FPrecomputedVolumetricLightmapLightingPolicy"


def passes(e):
    """The passes a Niagara (map, vertex factory) draws in: [(pass, vertex shader, pixel shader or None)]"""
    policy = VOLUME if ("TBasePassPS" + VOLUME, 0) in e else NOLM   # lit materials have every policy, unlit ones one
    solid = "DepthPipeline" in e or "DepthNoPixelPipeline" in e
    out = []
    vs, ps = e.get(("TBasePassVS" + policy, 0)), e.get(("TBasePassPS" + policy, 0))
    if vs and ps:
        out.append(("base solid" if solid else "base blend", vs, ps))
    if solid:
        for name, pipe in (("velocity", "VelocityPipeline"), ("depth", "DepthPipeline"), ("depth", "DepthNoPixelPipeline")):
            st = e.get(pipe)
            if st and st[0]:
                out.append((name, st[0], st[3]))
    return out


POLICIES = (NOLM, VOLUME, "TDistanceFieldShadowsAndLightMapPolicyHQ", "TLightMapPolicyHQ")   # of the light: all the console used


def world_passes(e, vf):
    """The passes a mesh of a map draws in: [(pass, vertex shader, pixel shader or None)]"""
    solid = "DepthPipeline" in e or "DepthNoPixelPipeline" in e or "Landscape" in vf   # (landscapes: the engine's depth shaders)
    out = []
    for policy in POLICIES:
        vs, ps = e.get(("TBasePassVS" + policy, 0)), e.get(("TBasePassPS" + policy, 0))
        if vs and ps:
            out.append(("base solid" if solid else "base blend", vs, ps))
    if solid:
        for name, pipe in (("velocity", "VelocityPipeline"), ("depth", "DepthPipeline"), ("depth", "DepthNoPixelPipeline"),
                           ("depth", "DepthPosOnlyNoPixelPipeline")):
            st = e.get(pipe)
            if st and st[0]:
                out.append((name, st[0], st[3]))
        for a, b in (("OutputDepth", "NonPerspectiveCorrect"), ("PerspectiveCorrect", "PerspectiveCorrect")):
            ps = e.get(("TShadowDepthPSPixelShadowDepth_" + b, 0))
            for only in ("", "PositionOnly"):   # (positions only: solid materials, without a pixel shader)
                vs = e.get(("TShadowDepthVSVertexShadowDepth_" + a + only, 0))
                if vs and (ps or only):
                    out.append(("shadow", vs, None if only else ps))
    return out


def world_shaders(ix):
    """{code hash: vertex factories} of everything the maps draw with"""
    out = collections.defaultdict(set)
    for h, vf in ix.world_uses():
        for _, vs, ps in world_passes(ix.mesh[h, vf], vf):
            out[vs].add(vf)
            if ps:
                out[ps].add(vf)
    for h, s in ix.shaders.items():
        if s[3][0] in SCREEN_TYPES:
            out[h]
    return out


# ---------------------------------------------------------------- answers, keys, records
BUFFER, UINT = 3, 2
R32F, R32U, R32I = 10, 11, 12


def answers(shader, factories=()):
    """GfxShaderAnswers as key bytes: tex[32], img_type[32], img_format[32], attr[32], fout[8], shared bytes.
    shader: its row of Index.shaders; factories: the vertex factories a vertex shader is for"""
    _, _, freq, types, _, _, shared = shader
    a = bytearray(140)
    a[0:32] = bytes([BUFFER]) * 32
    if types[0] == "FNiagaraShader":
        for i, f in enumerate((R32I, R32F, R32U)):
            a[32 + i], a[64 + i] = BUFFER, f
    if freq == 0 and any("GPUSkin" in v for v in factories):
        a[96 + 3] = a[96 + 14] = UINT   # bone indices, and those of the extra influences
    if freq == 0 and any(v in ("FLandscapeVertexFactory", "FLandscapeTileVertexFactory") for v in factories):
        a[96] = UINT                    # the vertex's place in its section
        if "FLandscapeTileVertexFactory" in factories:
            a[97] = UINT                # the tile
    if types[0] == "FBuildLandscapeTileDataCS":
        a[32], a[64] = BUFFER, R32U
    a[136:140] = struct.pack("<I", shared)
    return bytes(a)


def shader_key(magic, xid, code_hash, ans):
    return hashlib.sha256(magic + struct.pack("<I", sp.KEY_VERSION) + xid + HOST.encode() + bytes.fromhex(code_hash) + ans).hexdigest()


TEX = (None, "1d", "1darray", "buffer", "2d", "2darray", "2dms", "2dmsarray", "3d", "cube", "cubearray")
FMT = (None, "R8Unorm", "R8Snorm", "R8Uint", "R8Sint", "R16Float", "R16Unorm", "R16Snorm", "R16Uint", "R16Sint", "R32Float",
       "R32Uint", "R32Sint", "R8G8Unorm", "R8G8Snorm", "R8G8Uint", "R8G8Sint", "R16G16Float", "R16G16Unorm", "R16G16Snorm",
       "R16G16Uint", "R16G16Sint", "R32G32Float", "R32G32Uint", "R32G32Sint", "R8G8B8A8Unorm", "R8G8B8A8Snorm",
       "R8G8B8A8Uint", "R8G8B8A8Sint", "R16G16B16A16Float", "R16G16B16A16Unorm", "R16G16B16A16Snorm", "R16G16B16A16Uint",
       "R16G16B16A16Sint", "R32G32B32A32Float", "R32G32B32A32Uint", "R32G32B32A32Sint", "R10G10B10A2Unorm",
       "R10G10B10A2Uint", "R11G11B10Float")   # gfx_shader.c fmt_names


def record(sh, code_hash, ans, xid, name, magic):
    """The text of a .miss file, as gfx_shader.c miss_write makes it"""
    t = {str(i): TEX[ans[i]] for i in range(32) if ans[i]}
    img = {str(i): {"type": TEX[ans[32 + i]], "fmt": FMT[ans[64 + i]] if 0 < ans[64 + i] < len(FMT) else "R8G8B8A8Unorm"} for i in range(32) if ans[32 + i]}
    kind = lambda v: "sint" if v == 1 else "uint" if v == 2 else "float"
    job = {"key": name, "stage": sh.stage, "debug": False, "code": f"code/{code_hash}.bin", "c1": sh.c1.hex(), "tex": t, "img": img,
           "attr": {str(i): kind(ans[96 + i]) for i in range(32) if ans[96 + i]},
           "fout": {str(i): kind(ans[128 + i]) for i in range(8) if ans[128 + i]}, "shared": struct.unpack("<I", ans[136:140])[0]}
    if sh.stage == "cs":
        job["local"] = list(struct.unpack_from("<3I", sh.control, 0x748))
    if sh.stage == "ps" and sh.control[0x718] & 1:
        job["early_fragment_tests"] = True
    job["subgroup"] = 64
    req = json.dumps({"job": job, "out": ""}, separators=(",", ":"))
    return (f"request {req}\ncode_hash {code_hash}\nanswers {ans.hex()}\nhost {HOST}\nxlate_id {xid.hex()}\n"
            f"magic {magic}\nstage {sh.stage}\n")


def read_shaders(ar, ix, hashes):
    """{code hash: Shader} read from the archive again, a group at a time"""
    libs, by = ar.libraries(), collections.defaultdict(list)
    for h in hashes:
        lib, s = ix.shaders[h][:2]
        by[lib, libs[lib].shaders[s][1]].append((s, h))
    out = {}
    for (lib, g), ss in sorted(by.items()):
        L = libs[lib]
        d, ms = ar.group(L, g), L.members[g]
        for s, h in ss:
            k = ms.index(s)
            end = L.shaders[ms[k + 1]][2] if k + 1 < len(ms) else len(d)
            out[h] = fa.parse_shader(L.shaders[s][0], d[L.shaders[s][2]:end])
    return out


# ---------------------------------------------------------------- recipes
SIZE, MAGIC = 1136, 0x314A584E   # vk_backend.c PipelineRecipe: magic, bytes, compute, has_fs, first[32], second[32], state
STATE = 80
# state = GKey from cfmt on: colour formats 0..32, depth and stencil 32..40, u32 ncolor samples topology nattr nbind
# polygon clamp a2c layered batched 40..80, attributes 80..592, bindings 592..796, blending 796..1052, padding
FIELDS = {"colour formats": (0, 32), "depth format": (32, 40), "target count": (40, 44), "samples": (44, 48), "topology": (48, 52),
          "vertex attributes": (80, 592), "vertex bindings": (592, 796), "raster": (60, 80), "blending": (796, 1052)}
VERTEX = [(52, 60), (80, 796)]   # nattr, nbind, attributes, bindings


def split(state):
    v = b"".join(state[a:b] for a, b in VERTEX)
    t = bytearray(state)
    for a, b in VERTEX:
        t[a:b] = bytes(b - a)
    return v, bytes(t)


def join(vertex, target):
    t, o = bytearray(target), 0
    for a, b in VERTEX:
        t[a:b] = vertex[o:o + b - a]
        o += b - a
    return bytes(t)


def read_recipes(paths):
    out = {}
    for p in paths:
        d = open(p, "rb").read()
        step = SIZE + (8 if p.endswith(".history") else 0)
        for o in range(0, len(d) - step + 1, step):
            x = d[o:o + SIZE]
            if struct.unpack_from("<2I", x) != (MAGIC, SIZE):
                raise SystemExit(f"{p}: not a recipe at {o}")
            out[x] = None
    return list(out)


def key_table(ix, uses, keys, xid, records):
    """{pack key: code hash}: from the recorded answers, else from the derived ones"""
    out = {}
    use = lambda ch: uses.get(hashlib.sha256(b"FFSU" + xid + bytes.fromhex(ch)).digest())
    for d in records:
        for n in os.listdir(d) if os.path.isdir(d) else ():
            if n.endswith(".miss"):
                f = sp.read_miss(os.path.join(d, n))
                m = use(f["code_hash"])
                if m and f["xlate_id"] == xid.hex() and f["host"] == HOST:
                    out[shader_key(b"FFSK", xid, f["code_hash"], sp.masked_answers(bytes.fromhex(f["answers"]), m))] = f["code_hash"]
    for ch in ix.shaders:
        m = use(ch)
        if not m:
            continue
        for tex in (3, 4):   # (4: the harvest's 2D default)
            a = bytearray(140)   # (what is neither recorded nor for a material: plain answers)
            a[:32] = bytes([tex]) * 32
            k = shader_key(b"FFSK", xid, ch, sp.masked_answers(bytes(a), m))
            if k in keys:
                out.setdefault(k, ch)
    return out


def pass_of(ix, vh, ph):
    """{(map, vertex factory)}, pass of a recorded pipeline by its code hashes"""
    V, F = ix.where.get(vh, set()), ix.where.get(ph, set()) if ph else set()
    both = {x[:2] for x in V} & ({x[:2] for x in F} if ph else {x[:2] for x in V})
    t = {x[2] for x in (F if ph else V) if x[:2] in both}
    name = ("velocity" if "VelocityPipeline" in t else "depth" if any(x.startswith("Depth") for x in t) else
            "shadow" if any("ShadowDepth" in x for x in t) else "base" if any("BasePass" in x for x in t) else None)
    return both, name


class Templates:
    """The two parts of a pipeline's state, from recorded pipelines. more than one candidate: the most frequent.
    The vertex layout follows from the vertex factory and the attributes the vertex shader reads (its use mask)."""

    def __init__(self, ix, recipes, table, attributes):
        self.attributes = attributes                                 # function: code hash of a vertex shader -> mask
        self.vertex = collections.defaultdict(collections.Counter)   # (vertex factory, attributes)
        self.target = collections.defaultdict(collections.Counter)   # (pass, blend mode, first colour format)
        self.known = []                                              # (recipe, (map, vf) candidates, pass, vs hash, ps hash)
        for r in recipes:
            _, _, compute, fs = struct.unpack_from("<4I", r)
            if compute:
                continue
            vh, ph = table.get(r[16:48].hex()), table.get(r[48:80].hex()) if fs else None
            if not vh or fs and not ph:
                continue
            both, name = pass_of(ix, vh, ph)
            if not both or not name:
                continue
            self.known.append((r, both, name, vh, ph))
            self.count(self.known[-1], 1)

    def count(self, known, n):
        """Adds (n 1) or takes back (n -1) what a recorded pipeline teaches"""
        r, both, name, vh, _ = known
        v, t = split(r[STATE:])
        fmt, = struct.unpack_from("<i", t)
        ncolor, = struct.unpack_from("<I", t, 40)
        batched, = struct.unpack_from("<I", t, 76)
        if name == "base":
            name = "base solid" if ncolor > 1 else "base blend"
        at = self.attributes(vh)
        rows = [(self.vertex, (vf, at), v) for vf in {b[1] for b in both}]
        if not batched and (name != "depth" or not ncolor):
            rows.append((self.target, (name, struct.unpack_from("<3I", t, 796) if name == "base blend" else None, fmt), t))
        for table, key, x in rows:
            table[key][x] += n
            if not table[key][x]:
                del table[key][x]
            if not table[key]:
                del table[key]

    BLENDS = {2: (1, 6, 7), 3: (1, 1, 1), 4: (1, 4, 0)}   # EBlendMode: {on, source, destination factor} of the colour
    FORMATS = (97, 122)   # RGBA16F (after depth of field, the material's default), B10G11R11 (the scene's)

    # positions from a stream, all else fetched by the shader: one layout for all of these
    FETCHING = ("FSplineMeshVertexFactory", "FGeometryCollectionVertexFactory", "FGeometryCacheVertexVertexFactory",
                "FInstancedStaticMeshVertexFactory", "FLocalVertexFactory")

    def states(self, vf, vs, name, blend, before_dof):
        """[state]: the likeliest first"""
        at = self.attributes(vs)
        k = next((f for f in (vf,) + (self.FETCHING[-1:] if vf in self.FETCHING else ()) if (f, at) in self.vertex), None)
        if not k:
            return []
        v = self.vertex[k, at].most_common(1)[0][0]
        if name == "base blend":
            b = self.BLENDS.get(blend)
            fmts = self.FORMATS[::-1] if before_dof else self.FORMATS
            ts = [self.target.get((name, b, f)) for f in fmts]
            if not ts[0] or not ts[1]:   # recorded with one format only: the other with the same blending
                k = next((t for t in ts if t), None)
                if not k:
                    return []
                base = k.most_common(1)[0][0]
                ts = [t or collections.Counter([struct.pack("<i", f) + base[4:]]) for t, f in zip(ts, fmts)]
        else:
            ts = [t for (n, _, _), t in sorted(self.target.items(), key=lambda x: -sum(x[1].values())) if n == name][:1 if name != "base solid" else 2]
        return [join(v, t.most_common(1)[0][0]) for t in ts]


def recipe(vs, ps, state):
    return struct.pack("<4I", MAGIC, SIZE, 0, ps is not None) + bytes.fromhex(vs) + (bytes.fromhex(ps) if ps else bytes(32)) + state


def effect_sets(chosen):
    """(sets of effects or None: all, whether the world is wanted)"""
    if chosen is None:
        return None, True
    return [s for s in chosen if s != WORLD], WORLD in chosen


def world_pipelines(ix):
    """as effect_pipelines, for the maps' meshes: those of the most materials first"""
    out = {}
    for (h, vf), ms in ix.world_uses().items():
        blend = next((b for b in map(ix.blend_of, sorted(ms)) if b is not None), None)
        for name, vs, ps in world_passes(ix.mesh[h, vf], vf):
            out.setdefault((name, vs, ps, vf, 2 if blend is None and name == "base blend" else blend if name == "base blend" else None,
                            False), set()).update(ms)
    return [k + (v,) for k, v in sorted(out.items(), key=lambda x: (-len(x[1]), str(x[0])))]


def effect_pipelines(ix, systems):
    """[(pass, vs code hash, ps code hash or None, vertex factory, blend mode, before depth of field, systems)], those
    of the most systems first"""
    out = {}
    for (m, h, vf), ns in ix.niagara_uses(systems).items():
        blend = ix.blend_of(m)
        root = ix.name(ix.chain(m)[-1])
        before = "BeforeDOF" in root or "Decal" in root
        for name, vs, ps in passes(ix.mesh[h, vf]):
            out.setdefault((name, vs, ps, vf, 2 if blend is None and name == "base blend" else blend if name == "base blend" else None,
                            before), set()).update(ns)
    return [k + (v,) for k, v in sorted(out.items(), key=lambda x: (-len(x[1]), str(x[0])))]


# ---------------------------------------------------------------- commands
def inputs(a):
    """The translator identity, the pack's tables, {key: code hash}, recorded recipes"""
    xid, host, uses, keys = sp.load_pack(a.pack)
    if host != HOST:
        sys.exit(f"{a.pack} is for {host}")
    return xid, uses, keys


# fields of Index.shaders: library, index in it, frequency, type names, source name, bytes, shared memory bytes


def cmd_index(a):
    build_index(a.title, a.work, a.jobs)


def cmd_list(a):
    ix, n = Index(a.work), 0
    with open(a.out, "w", encoding="ascii", newline="\n") as f:
        f.write("# library, number, stage (NVN: 0 vertex, 4 fragment, 5 compute), code hash, shared memory bytes" +
                (", code bytes, types\n" if a.types else "\n"))
        for lib in sorted(ix.code):
            for s, h in enumerate(ix.code[lib]):
                if h:
                    _, _, freq, types, _, size, shared = ix.shaders[h]
                    f.write("\t".join((lib, str(s), str(fa.STAGE[freq][1]), h, str(shared)) + ((str(size), " ".join(types)) if a.types else ())) + "\n")
                    n += 1
    print(f"{a.out}: {n} shaders")


def cmd_records(a):
    ix = Index(a.work)
    xid = bytes.fromhex(sp.read(os.path.join(a.cache, "xlate.id"), "r").strip())
    sets, world = effect_sets(a.set)
    systems = ix.systems(sets)
    want = {h: set(v) for h, v in world_shaders(ix).items()} if world else {}
    for name, vs, ps, vf, *_ in effect_pipelines(ix, systems):
        want.setdefault(vs, set()).add(vf)
        if ps:
            want.setdefault(ps, set())
    for c in ix.simulations(systems):
        want.setdefault(c, set())
    todo = {h: v for h, v in want.items() if not os.path.exists(
        os.path.join(a.cache, "use", hashlib.sha256(b"FFSU" + xid + bytes.fromhex(h)).hexdigest() + ".use"))}
    n = collections.Counter(ix.shaders[h][2] for h in todo)
    print(f"{len(systems)} Niagara systems{' and the maps' if world else ''} use {len(want)} shaders; {len(todo)} are not in {a.cache} "
          f"({n[0]} vertex, {n[3]} pixel, {n[5]} compute)")
    os.makedirs(os.path.join(a.out, "code"), exist_ok=True)
    for h, sh in read_shaders(fa.Archive(a.title, a.work), ix, todo).items():
        ans = answers(ix.shaders[h], todo[h])
        name = shader_key(b"FFSP", xid, h, ans)
        sp.write(os.path.join(a.out, "code", h + ".bin"), sh.code[sh.skip:])
        sp.write(os.path.join(a.out, name + ".miss"), record(sh, h, ans, xid, name, "FFSP").encode())


def known_answers(shader, mask):
    """Whether everything the translator asked about a shader (its use mask) is covered by what the records show: a
    Niagara simulation that writes more images than its three (grids, render targets) is not"""
    return shader[3][0] != "FNiagaraShader" or not mask[1] & ~7


def cmd_prune(a):
    ix, n = Index(a.work), 0
    xid = bytes.fromhex(sp.read(os.path.join(a.cache, "xlate.id"), "r").strip())
    for h, shader in ix.shaders.items():
        m = sp.use_mask(xid, bytes.fromhex(h), a.cache)
        if not m or known_answers(shader, m):
            continue
        k = shader_key(b"FFSK", xid, h, sp.masked_answers(answers(shader), m))
        for p in [k + e for e in (".spv", ".res.json", ".host")] + [os.path.join("use", hashlib.sha256(b"FFSU" + xid + bytes.fromhex(h)).hexdigest() + ".use")]:
            if os.path.exists(os.path.join(a.cache, p)):
                os.remove(os.path.join(a.cache, p))
        n += 1
    print(f"{a.cache}: {n} shaders taken out")


def attribute_mask(uses, xid):
    def mask(h):
        m = uses.get(hashlib.sha256(b"FFSU" + xid + bytes.fromhex(h)).digest())
        return m[2] if m else None
    return mask


def final(ix, xid, uses, keys, h, factories):
    """The key of a shader under the derived answers, None when the pack lacks it"""
    m = uses.get(hashlib.sha256(b"FFSU" + xid + bytes.fromhex(h)).digest())
    if not m or not known_answers(ix.shaders[h], m):
        return None
    k = shader_key(b"FFSK", xid, h, sp.masked_answers(answers(ix.shaders[h], factories), m))
    return k if k in keys else None


def derive(ix, a, xid, uses, keys, pipelines, templates):
    """{recipe: (rank, pass)}; rank 0 the likeliest state of its shaders"""
    out, lost = {}, collections.Counter()
    for name, vs, ps, vf, blend, before, ns in pipelines:
        kv, kp = final(ix, xid, uses, keys, vs, {vf}), final(ix, xid, uses, keys, ps, ()) if ps else None
        if not kv or ps and not kp:
            lost["shader not in the pack"] += 1
            continue
        st = templates.states(vf, vs, name, blend, before)
        if not st:
            lost[f"no recorded state: {name}, {vf}, {fa.BLEND[blend] if blend is not None else ''}"] += 1
        for i, s in enumerate(st):
            out.setdefault(recipe(kv, kp, s), (i, name))
    return out, lost


def compute_recipes(ix, xid, uses, keys, systems):
    """The systems' simulations (a compute pipeline is its shader and nothing else), marked as nobody's yet
    (nx2jaguar_pipelines.py GUESS: the boot does not wait for them)"""
    out = {}
    for h, ns in sorted(ix.simulations(systems).items(), key=lambda x: (-len(x[1]), x[0])):
        k = final(ix, xid, uses, keys, h, ())
        if k:
            out[struct.pack("<4I", MAGIC, SIZE, 1, 0) + bytes.fromhex(k) + b"\1" + bytes(SIZE - 49)] = (0, "simulation")
    return out


def cmd_recipes(a):
    ix = Index(a.work)
    xid, uses, keys = inputs(a)
    table = key_table(ix, uses, keys, xid, a.records)
    known = read_recipes(a.known)
    t = Templates(ix, known, table, attribute_mask(uses, xid))
    sets, world = effect_sets(a.set)
    systems = ix.systems(sets)
    made, lost = derive(ix, a, xid, uses, keys, (world_pipelines(ix) if world else []) + effect_pipelines(ix, systems), t)
    if a.simulations:
        made.update(compute_recipes(ix, xid, uses, keys, systems))
    have = set(known) | {r[:48] + b"\1" + r[49:] for r in known if r[8]}
    rows = [r for r, (i, _) in sorted(made.items(), key=lambda x: x[1][0]) if i < a.states and r not in have]
    n = collections.Counter((made[r][1], made[r][0]) for r in rows)
    print(f"{len(made)} recipes derived, {len(have & set(made))} of them recorded already; {len(rows)} written: " +
          ", ".join(f"{p} state {i}: {c}" for (p, i), c in sorted(n.items())))
    for k, v in lost.most_common():
        print(f"  left out: {v} {k}")
    sp.write(a.out, b"".join(rows))


def cmd_validate(a):
    ix = Index(a.work)
    xid, uses, keys = inputs(a)
    # 1. codes: every use mask of the pack belongs to a shader of the archive
    name = {hashlib.sha256(b"FFSU" + xid + bytes.fromhex(h)).digest(): h for h in ix.shaders}
    print(f"code hashes: {sum(u in name for u in uses)} of the pack's {len(uses)} codes found in the archive")
    # 2. records: the derived answers give the recorded key
    ar, recs = fa.Archive(a.title, a.work), []
    for d in a.records[:1]:
        for n in sorted(os.listdir(d)):
            if n.endswith(".miss"):
                f = sp.read_miss(os.path.join(d, n))
                if f["xlate_id"] == xid.hex() and f["host"] == HOST and f["code_hash"] in ix.shaders:
                    recs.append((n, f, open(os.path.join(d, n), "rb").read()))
    sh = read_shaders(ar, ix, {f["code_hash"] for _, f, _ in recs})
    ok, bad, text, group = collections.Counter(), [], [0, 0], lambda h: ix.shaders[h][3][0]
    mine = lambda h: group(h).startswith(("TBasePass", "FNiagaraShader", "FVelocity", "TDepthOnly", "FDepthOnly", "TShadowDepth"))
    for n, f, raw in recs:
        h = f["code_hash"]
        m = sp.use_mask(xid, bytes.fromhex(h), None, uses)
        rec = bytes.fromhex(f["answers"])
        text[0] += record(sh[h], h, rec, xid, json.loads(f["request"])["job"]["key"], f["magic"]).encode() == raw
        text[1] += 1
        if m is None:
            continue
        vfs = {x[1] for x in ix.where.get(h, ())}
        want = shader_key(b"FFSK", xid, h, sp.masked_answers(rec, m))
        got = shader_key(b"FFSK", xid, h, sp.masked_answers(answers(ix.shaders[h], vfs), m))
        k = ("material and Niagara" if mine(h) else "other") + " " + sh[h].stage
        ok[k, got == want] += 1
        if got != want and mine(h):
            bad.append((n[:12], group(h), sorted(vfs)[:2]))
    print(f"record texts: {text[0]} of {text[1]} equal the console's byte for byte when made from the archive")
    for k in sorted({k for k, _ in ok}):
        print(f"keys, {k}: {ok[k, True]} of {ok[k, True] + ok[k, False]} derived keys equal the recorded ones")
    for b in bad[:10]:
        print("  ", *b)
    # 3. pipelines
    table = key_table(ix, uses, keys, xid, a.records)
    known = read_recipes(a.known)
    t = Templates(ix, known, table, attribute_mask(uses, xid))
    mesh = [k for k in t.known]
    print(f"recorded pipelines: {len(known)}; {len(mesh)} draw with a material: in every one the vertex and the pixel shader "
          "are of the same shader map and vertex factory (the others are full-screen, light, UI and compute shaders)")
    for (vf, at), v in sorted(t.vertex.items()):
        print(f"  vertex layouts recorded with {vf}, attributes {at:#x}: {', '.join(str(n) for _, n in v.most_common())}")
    # a recorded pipeline must not teach its own state: each is derived from the templates of all the others
    plan, rank = collections.defaultdict(list), collections.Counter()
    for name, vs, ps, vf, blend, before, _ in effect_pipelines(ix, ix.systems(None)):
        plan[vs, ps].append((vf, name, blend, before))
    fields = collections.Counter()
    nia = [k for k in mesh if any("Niagara" in b[1] for b in k[1])]
    for k in nia:
        r, both, pname, vh, ph = k
        t.count(k, -1)
        states = [t.states(p[0], vh, *p[1:]) for p in plan.get((vh, ph), ())]
        t.count(k, 1)
        at = min((s.index(r[STATE:]) for s in states if r[STATE:] in s), default=None)
        rank["pair"] += bool(states)
        rank[at] += 1
        if at is None:
            where = sorted({(ix.name(p), b[1][1:15]) for b in both for p in ix.owners[b[0]]})[:2]
            print(f"  not derived{' (its shaders are)' if states else ''}: {pname}, format {struct.unpack_from('<i', r, STATE)[0]}, "
                  f"blend {struct.unpack_from('<3I', r, STATE + 796)}, {where}")
        if states:   # field by field against the likeliest state
            s = states[0][0] if states[0] else bytes(len(r) - STATE)
            for f, (x, y) in FIELDS.items():
                fields[f] += s[x:y] == r[STATE + x:STATE + y]
    print(f"Niagara pipelines recorded: {len(nia)}; {rank['pair']} have their shader pair derived; with the others' states, "
          f"{rank[0] + rank[1]} are derived with every field equal ({rank[0]} as the first state, {rank[1]} as the second)")
    print("fields of the first state equal: " + ", ".join(f"{f} {fields[f]}/{rank['pair']}" for f in FIELDS))
    # 4. the same for the maps' meshes: is every recorded pair among those derived, and with that state?
    plan, n, lost = collections.defaultdict(list), collections.Counter(), collections.Counter()
    for name, vs, ps, vf, blend, before, _ in world_pipelines(ix):
        plan[vs, ps].append((vf, name, blend, before))
    for k in mesh:
        r, both, pname, vh, ph = k
        if any("Niagara" in b[1] for b in both):
            continue
        n["recorded"] += 1
        ps = plan.get((vh, ph))
        n["pair derived"] += bool(ps)
        t.count(k, -1)
        n["state derived"] += any(r[STATE:] in t.states(p[0], vh, *p[1:]) for p in ps or ())
        t.count(k, 1)
        if not ps:
            lost[pname, ix.shaders[ph][3][0] if ph else "no pixel shader", sorted(b[1] for b in both)[0]] += 1
    print(f"the maps' pipelines recorded: {n['recorded']}; {n['pair derived']} have their shader pair derived, {n['state derived']} "
          "every field of their state")
    for k, v in lost.most_common():
        print(f"  pair not derived: {v}", *k)


def cmd_report(a):
    ix = Index(a.work)
    xid, uses, keys = inputs(a)
    inpack = {h for h in ix.shaders if hashlib.sha256(b"FFSU" + xid + bytes.fromhex(h)).digest() in uses}
    f = collections.Counter(s[2] for s in ix.shaders.values())
    print(f"the game: {sum(len(c) for c in ix.code.values())} shaders ({len(ix.shaders)} distinct: {f[0]} vertex, {f[3]} pixel, {f[5]} "
          f"compute) in {len(ix.library)} material and Niagara shader maps and the engine's global ones; the pack has {len(inpack)}")
    for which in [[w] for w in SETS] + [list(SETS)]:
        ns = ix.systems(which)
        p, s = effect_pipelines(ix, ns), ix.simulations(ns)
        vs, ps = {x[1] for x in p}, {x[2] for x in p if x[2]}
        pair = {(x[1], x[2]) for x in p}
        print(f"{' + '.join(which)}: {len(ns)} Niagara systems, {len(pair)} vertex and pixel shader pairs "
              f"({sum(v in inpack and (not q or q in inpack) for v, q in pair)} with both in the pack); {len(ps)} pixel shaders "
              f"({len(ps & inpack)} in the pack), {len(vs)} vertex ({len(vs & inpack)}), {len(s)} simulations ({len(set(s) & inpack)})")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--title", default=os.path.join(ROOT, fa.TITLE), help="the extracted title (exefs, romfs)")
    ap.add_argument("--work", default=os.path.join(ROOT, "build", "library"))
    ap.add_argument("--pack", default=os.path.join(ROOT, "build", "ffrs_shaders.pack"))
    ap.add_argument("--records", action="append", help="folder of recorded misses (default: build/shader-miss-ps4; may be given again)")
    ap.add_argument("--known", action="append", help="recorded pipelines, .nxj or .history (default: build/ffrl_pipelines.nxj; may be given again)")
    ap.add_argument("--jobs", type=int, default=5)
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("index")
    sub.add_parser("validate")
    sub.add_parser("report")
    p = sub.add_parser("list")
    p.add_argument("out")
    p.add_argument("--types", action="store_true", help="also the code's size and the shader types")
    sub.add_parser("prune").add_argument("cache")
    for c in ("records", "recipes"):
        p = sub.add_parser(c)
        p.add_argument("out")
        p.add_argument("--set", action="append", choices=sorted(SETS) + [WORLD], help="which effects, or the maps (default: all; may be given again)")
        if c == "records":
            p.add_argument("--cache", default=os.path.join(ROOT, "build", "shader-cache"))
        else:
            p.add_argument("--simulations", action="store_true", help="also the compute pipelines of the systems' GPU simulations")
            p.add_argument("--states", type=int, default=2, help="states per shader pair (1: the likeliest only)")
    a = ap.parse_args()
    a.records = a.records or [os.path.join(ROOT, "build", "shader-miss-ps4")]
    a.known = a.known or [os.path.join(ROOT, "build", "ffrl_pipelines.nxj")]
    {"index": cmd_index, "validate": cmd_validate, "report": cmd_report, "list": cmd_list, "records": cmd_records,
     "prune": cmd_prune, "recipes": cmd_recipes}[a.cmd](a)


if __name__ == "__main__":
    main()
