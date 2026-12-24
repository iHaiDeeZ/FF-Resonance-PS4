"""Merge captured x86-64 Vulkan pipeline descriptions into one NX2Jaguar profile.

  python tools/nx2jaguar_pipelines.py OUT.nxj build/ffrl_pipelines.nxj LOGS/pipeline-v1.history
      [--missed LOGS/pipeline-missed-v1.history --misses build/shader-miss-ps4] [--pack build/ffrs_shaders.pack]

Inputs: .nxj files and the console's pipeline-v1.history. --missed: the console's pipelines whose fragment shader the
pack lacked; --misses is the miss directory those shaders were translated from (make_shader_pack.py misses, then pack,
first), and each becomes a recipe when the pack holds the translation. --pack also adds a recipe for every compute
shader of the pack (a compute pipeline is its shader and nothing else).
"""
import argparse
import sys
from pathlib import Path
from struct import pack, unpack_from

SIZE = 1136
MAGIC = 0x314A584E


def history_checksum(data):
    # Same little-endian word mix as vk_backend.c hash64 on PipelineRecipe.
    h = 0x9E3779B97F4A7C15 ^ len(data)
    for word in unpack_from("<142Q", data):
        h = ((h ^ word) * 0xff51afd7ed558ccd) & ((1 << 64) - 1)
        h ^= h >> 32
    return h ^ (h >> 29)


def is_compute(spv):
    """Whether a SPIR-V module's entry point is a compute shader (OpEntryPoint GLCompute)."""
    at = 20
    while at + 8 <= len(spv):
        word, model = unpack_from("<2I", spv, at)
        if word & 0xffff == 15:
            return model == 5
        at += 4 * max(word >> 16, 1)
    return False


def pack_compute(path):
    """One recipe per compute shader of a shader pack (merge marks them)."""
    import make_shader_pack as sp
    return [pack("<4I", MAGIC, SIZE, 1, 0) + key + bytes(SIZE - 48) for key, spv, _ in sp.pack_entries(path.read_bytes()) if is_compute(spv)]


def missed(path, misses, pack_path):
    """Recipes of the rows whose shader has been translated since; the rows name its miss record."""
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    import make_shader_pack as sp
    _, _, uses, keys = sp.load_pack(str(pack_path))
    data, out, waiting = path.read_bytes(), [], 0
    for at in range(0, len(data) - SIZE - 7, SIZE + 8):
        row = data[at:at + SIZE]
        if unpack_from("<Q", data, at + SIZE)[0] != history_checksum(row):
            break   # a torn tail
        name = row[48:80].hex()
        record = misses / (name + ".miss")
        key = name if name in keys else sp.final_key(sp.read_miss(str(record)), None, uses) if record.exists() else None
        if key in keys:
            out.append(row[:48] + bytes.fromhex(key) + row[80:])
        else:
            waiting += 1
    print(f"{path}: {len(out)} pipelines of shaders translated since, {waiting} still without their shader")
    return out


GUESS = 48   # byte of `second`, unused by compute recipes: 1 for a pipeline no session has asked for (made after boot)


def merge(paths, more=(), guesses=()):
    unique = {}
    for path in paths:
        data = path.read_bytes()
        offset = 0
        while offset < len(data):
            magic, size, cs, fs = unpack_from("<4I", data, offset)
            if magic != 0x314A584E or size != 1136 or cs > 1 or fs > 1 or offset + size > len(data):
                raise ValueError(f"Bad recipe at {path} + {offset}")
            unique[data[offset:offset+size]] = cs
            offset += size
            if path.suffix == ".history":
                if offset + 8 > len(data) or unpack_from("<Q", data, offset)[0] != history_checksum(data[offset-size:offset]):
                    raise ValueError(f"Damaged pipeline history at {path} + {offset-size}")
                offset += 8
    for recipe in more:
        unique[recipe] = unpack_from("<4I", recipe)[2]
    # A guess of an earlier merge that a session has used since is in the inputs without its mark
    for recipe in [r for r in unique if unpack_from("<4I", r)[2] and r[GUESS]]:
        del unique[recipe]
    known = len(unique)
    for recipe in guesses:
        if recipe not in unique:
            unique[recipe[:GUESS] + b"\1" + recipe[GUESS + 1:]] = 1
    print(len(unique) - known, "of them compute shaders no session has used yet")
    if not 0 < len(unique) <= 2048:
        raise ValueError("Recipe count outside the runtime limit")
    print(len(unique)-sum(unique.values()), "graphics and", sum(unique.values()), "compute pipelines")
    return b"".join(unique)


if __name__ == "__main__":
    args = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    args.add_argument("output", type=Path)
    args.add_argument("inputs", type=Path, nargs="+")
    args.add_argument("--missed", type=Path, action="append", default=[])
    args.add_argument("--misses", type=Path, default=Path("build/shader-miss-ps4"))
    args.add_argument("--pack", type=Path)
    args.add_argument("--no-compute-guesses", action="store_true",
                      help="only --missed reads the pack (a pack of the whole library has 700 compute shaders no session used)")
    opt = args.parse_args()
    if opt.missed and not opt.pack:
        args.error("--missed needs --pack")
    extra, guesses = [], pack_compute(opt.pack) if opt.pack and not opt.no_compute_guesses else []
    for path in opt.missed:
        extra += missed(path, opt.misses, opt.pack)
    opt.output.write_bytes(merge(opt.inputs, extra, guesses))
