#!/usr/bin/env bash
# Replays a frame capture (port/live/rt/diag/vk_diag.inc, capture_NNN/ from the PS4 or Linux) on Linux:
#   bash tools/ffrl_capture_replay.sh <capture folder> [extra VAR=value ...]
# It runs build/live-linux/ffrs_live_gfx (or $FF_REPLAY_BIN) in replay mode (FF_DIAG_REPLAY: no game, no guest code):
# the frame's NVN command records go through the same Vulkan back end, with the guest memory, registrations, state and
# images the capture holds. Outputs into <capture>/replay/ (or $FF_DIAG_REPLAY_OUT):
#   replay.png         the replayed final image;  replay.txt  PSNR and pixel differences against the captured final image
#   ops.txt            every record the replay ran;  passes/   every render pass of the replay at full size (FF_GFX_PASS_DUMP)
#   replay.log         the runtime's log
# The draw inspector works here too: FF_DIAG_HIDE_PASS=<n>, FF_DIAG_HIDE_FS=<n>, FF_DIAG_HIDE_SHADER=<key prefix>,
# FF_DIAG_SKIP_MARKERS=on (pink debug geometry where draws were skipped), FF_DIAG_ASTC=cpu|off.
# Shaders: the shader pack (build/ffrs_shaders.pack) as on the PS4; FF_SHADER_PACK= to use the translator instead.
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CAP="${1:?usage: ffrl_capture_replay.sh <capture folder> [VAR=value ...]}"
shift
CAP="$(cd "$CAP" && pwd)"
[[ -f "$CAP/capture.ffcap" ]] || { echo "no capture.ffcap in $CAP" >&2; exit 1; }
BIN="${FF_REPLAY_BIN:-$ROOT/build/live-linux/ffrs_live_gfx}"
[[ -x "$BIN" ]] || { echo "no $BIN (bash port/live/rt/build_rt.sh && bash port/live/rt/build_gfx.sh)" >&2; exit 1; }
OUT="${FF_DIAG_REPLAY_OUT:-$CAP/replay}"
rm -rf "$OUT/passes" && rm -f "$OUT/replay.png" "$OUT/replay.txt" "$OUT/ops.txt" "$OUT/replay.log"   # (files are not truncated)
mkdir -p "$OUT/passes"
cd "$ROOT"
export FF_NVN=vulkan FF_DIAG_REPLAY="$CAP" FF_DIAG_REPLAY_OUT="$OUT" FF_LOG="$OUT/replay.log" \
    FF_SHADER_PACK="${FF_SHADER_PACK-build/ffrs_shaders.pack}" FF_XLATE_SUBGROUP="${FF_XLATE_SUBGROUP:-64}" \
    FF_GFX_PLACED=0 FF_GFX_PASS_DUMP="${FF_GFX_PASS_DUMP:-1}" FF_GFX_DUMP_DIR="$OUT/passes"
for kv in "$@"; do export "$kv"; done
timeout 900 "$BIN" > "$OUT/replay.out" 2>&1
rc=$?
echo "exit $rc ($([[ $rc == 0 ]] && echo "replay matches" || ([[ $rc == 1 ]] && echo "replay differs: see replay.txt") || echo "replay failed: see replay.log"))"
[[ -f "$OUT/replay.txt" ]] && cat "$OUT/replay.txt"
grep -a "diag:" "$OUT/replay.log" 2>/dev/null | tail -15
exit $rc
