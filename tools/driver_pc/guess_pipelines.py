#!/usr/bin/env python3
"""Pipelines the game may yet ask for, for the packaged driver cache only (make_driver_cache.sh): the console never makes
them in advance, but finds them compiled if a guess was right.

  guess_pipelines.py <shader pack> <recipes.nxj> <out.nxj> [--vs 20] [--states 4]

A fragment shader of the pack that no recipe uses gets the vertex shaders whose outputs cover its inputs (fewest unused
outputs first, then the ones used most) and the render states most used with the same set of colour outputs. The vertex
layout is the one other vertex shaders with the same inputs have. Recipe layout: PipelineRecipe / GKey in vk_backend.c."""
import argparse
import collections
import os
import struct
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
from make_shader_pack import pack_entries  # noqa: E402

SIZE, MAGIC, STATE = 1136, 0x314A584E, 80
COUNTS = STATE + 40            # ncolor, samples, topo_class, nattr, nbind, poly_mode, depth_clamp, a2c, layered, batched
ATTR, BIND, BLEND = STATE + 80, STATE + 592, STATE + 796


def shaders(path):
    with open(path, "rb") as f:
        return {key: interface(spv) for key, spv, _ in pack_entries(f.read())}


def interface(spv):
    """execution model, input locations, output locations"""
    w = struct.unpack("<%dI" % (len(spv) // 4), spv)
    model, loc, var, i = None, {}, {}, 5
    while i < len(w):
        n, op = w[i] >> 16, w[i] & 0xFFFF
        if op == 15:
            model = w[i + 1]
        elif op == 71 and w[i + 2] == 30:
            loc[w[i + 1]] = w[i + 3]
        elif op == 59:
            var[w[i + 2]] = w[i + 3]
        elif op == 54:
            break
        i += n
    return (model,) + tuple(frozenset(loc[v] for v, c in var.items() if c == k and v in loc) for k in (1, 3))


def recipes(path, step=SIZE):
    with open(path, "rb") as f:
        d = f.read()
    r = [d[i:i + SIZE] for i in range(0, len(d) - SIZE + 1, step)]
    return [x for x in r if struct.unpack_from("<2I", x) == (MAGIC, SIZE) and not struct.unpack_from("<I", x, 8)[0]]


def guesses(sh, known, nvs, nstates):
    counts = lambda r: struct.unpack_from("<10I", r, COUNTS)
    vs, fs = (lambda r: r[16:48]), (lambda r: r[48:80])
    used, layouts, own = collections.Counter(), collections.defaultdict(collections.Counter), {}
    states, seen = collections.defaultdict(collections.Counter), set()
    for r in known:
        c, v = counts(r), sh.get(vs(r))
        if not v or c[8] or c[9]:      # (layered, batched: vertex shaders rewritten by the runtime)
            continue
        layout = (r[COUNTS + 12:COUNTS + 20], r[ATTR:BLEND])
        used[vs(r)] += 1
        layouts[v[1]][layout] += 1
        own[vs(r)] = layout
        if struct.unpack_from("<I", r, 12)[0] and fs(r) in sh:
            seen.add(fs(r))
            states[sh[fs(r)][2]][(r[STATE:COUNTS + 12], r[COUNTS + 20:ATTR], r[BLEND:])] += 1
    for f in sorted(k for k, v in sh.items() if v[0] == 4 and k not in seen):
        cover = [v for v, i in sh.items() if i[0] == 0 and i[2] >= sh[f][1] and layouts[i[1]]]
        cover.sort(key=lambda v: (len(sh[v][2] - sh[f][1]), -used[v], v))
        for v in cover[:nvs]:
            n, streams = own.get(v) or layouts[sh[v][1]].most_common(1)[0][0]
            for (a, b, blend), _ in states[sh[f][2]].most_common(nstates):
                yield struct.pack("<4I", MAGIC, SIZE, 0, 1) + v + f + a + n + b + streams + blend


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("pack"), p.add_argument("recipes"), p.add_argument("out")
    p.add_argument("--vs", type=int, default=20), p.add_argument("--states", type=int, default=4)
    a = p.parse_args()
    g = list(guesses(shaders(a.pack), recipes(a.recipes), a.vs, a.states))
    with open(a.out, "wb") as f:
        f.write(b"".join(g))
    print("%d guesses for %d fragment shaders without a recipe" % (len(g), len({r[48:80] for r in g})))


if __name__ == "__main__":
    main()
