#!/usr/bin/env bash
# One arm of the "external motion field into FidelityFX frame generation" A/B.
#
#   run_fg_mv_arm.sh <clip-name> <control|external|display> [mv-scale]
#
# control   : shipped behaviour - NaN guides, runtime derives its own motion.
# external  : player's FFX field is bound as prepare.motionVectors, and the
#             create-time DISPLAY_RESOLUTION_MOTION_VECTORS flag is cleared.
# display   : same real field, flag KEPT. If this arm matches external, the
#             flag is not the switch src/FsrFrameGenAbi.h says it is.
#
# Unlike run_arm.sh this MUST touch the ini: FrameGenerationPlayback has no
# command-line or environment override, and the player rewrites the file on
# exit. The script backs the file up, patches only the two [Playback] keys it
# needs, and restores the original in an EXIT trap - including after taskkill.
# Everything else about the arm is an environment variable.
#
# The verdict rules are written down before the run in
# docs/FG-EXTERNAL-MV-AB-zh.md. Do not tune them after seeing the numbers.
set -u
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"
PLAYER_DIR="${PLAYER_DIR:-$REPO/build-ci/Release}"
ROOT="${FG_RUNS:-$HERE/runs-fg-mv}"
CLIPS="${FG_CLIPS:-$HERE/clips}"
TRASH="${FG_TRASH:-$HERE/trash-fg-mv}"
CLIP_WIN="$(cygpath -w "$CLIPS")"
NAME="${1:?usage: run_fg_mv_arm.sh <clip-name> <control|external|display> [mv-scale]}"
ARM="${2:-control}"
SCALE="${3:-1.0}"
# Stage-3 runs need enough warm-up for the island's history to settle. 60/12
# is the range the output-frame A/B settled on after the cold-start dirt was
# found; override with FG_DUMP_FROM / FG_DUMP_COUNT for a longer clip.
FROM="${FG_DUMP_FROM:-60}"
COUNT="${FG_DUMP_COUNT:-12}"
# How long the player is left running before taskkill. Raising FROM to reach a
# moving part of the clip needs proportionally more wall time, so 16 s is only
# the default, not a constant.
SECONDS_TO_RUN="${FG_RUN_SECONDS:-16}"
case "$ARM" in
  control|external|display) ;;
  *) echo "usage: run_fg_mv_arm.sh <clip-name> <control|external|display> [mv-scale]" >&2; exit 2 ;;
esac
OUT="$ROOT/$NAME/$ARM"
OUT_WIN="$(cygpath -w "$OUT")"
SEP='\'
CLIP_ARG="${CLIP_WIN}${SEP}${NAME}.mp4"

mkdir -p "$TRASH" "$OUT"
mv "$OUT" "$TRASH/$(basename "$(dirname "$OUT")")-$(basename "$OUT")-$(date +%s%N)" 2>/dev/null
mkdir -p "$OUT"

cd "$PLAYER_DIR" || exit 1
INI="DLSSVideoPlayer.ini"
if [ ! -f "$INI" ]; then echo "no $INI next to the player" >&2; exit 1; fi
cp "$INI" "$OUT/ini.before" || exit 1
restore_ini() { cp "$OUT/ini.before" "$INI" 2>/dev/null; }
trap restore_ini EXIT

# Binary-safe, CRLF-preserving patch of exactly two keys in [Playback].
python - "$INI" <<'PY'
import sys
p = sys.argv[1]
with open(p, 'rb') as f:
    b = f.read()
lines = b.split(b'\r\n')
in_playback = False
patched = set()
for i, line in enumerate(lines):
    if line.startswith(b'[') and line.endswith(b']'):
        in_playback = line == b'[Playback]'
        continue
    if not in_playback:
        continue
    for key in (b'FrameGenerationPlayback=', b'SuperResolution='):
        if line.startswith(key):
            lines[i] = key + b'1.000000'
            patched.add(key)
if len(patched) != 2:
    sys.exit('ini patch failed: missing keys ' + repr(set((b'FrameGenerationPlayback=', b'SuperResolution=')) - patched))
with open(p, 'wb') as f:
    f.write(b'\r\n'.join(lines))
PY
if [ $? -ne 0 ]; then echo "ini patch failed" >&2; exit 1; fi

mv DLSSVideoPlayer.log DLSSVideoPlayer.log.previous 2>/dev/null
# Assignment prefixes, not `env`: an MSYS `env` starting a Windows binary here
# produced a process that exited before its first log line. No `eval` either.
case "$ARM" in
  control)
    unset DLSS5_FG_EXTERNAL_MV
    DLSS_VIDEO_MOTION_FLOW=ffx \
    DLSS5_FG_DUMP="$OUT_WIN" \
    DLSS5_FG_DUMP_FROM="$FROM" \
    DLSS5_FG_DUMP_COUNT="$COUNT" \
        ./DLSSVideoPlayer.exe "$CLIP_ARG" >/dev/null 2>&1 & ;;
  external)
    DLSS_VIDEO_MOTION_FLOW=ffx \
    DLSS5_FG_EXTERNAL_MV=1 \
    DLSS5_FG_MV_SCALE="$SCALE" \
    DLSS5_FG_DUMP="$OUT_WIN" \
    DLSS5_FG_DUMP_FROM="$FROM" \
    DLSS5_FG_DUMP_COUNT="$COUNT" \
        ./DLSSVideoPlayer.exe "$CLIP_ARG" >/dev/null 2>&1 & ;;
  display)
    DLSS_VIDEO_MOTION_FLOW=ffx \
    DLSS5_FG_EXTERNAL_MV=display \
    DLSS5_FG_MV_SCALE="$SCALE" \
    DLSS5_FG_DUMP="$OUT_WIN" \
    DLSS5_FG_DUMP_FROM="$FROM" \
    DLSS5_FG_DUMP_COUNT="$COUNT" \
        ./DLSSVideoPlayer.exe "$CLIP_ARG" >/dev/null 2>&1 & ;;
esac
sleep "$SECONDS_TO_RUN"
taskkill //F //IM DLSSVideoPlayer.exe >/dev/null 2>&1
sleep 1
cp DLSSVideoPlayer.ini "$OUT/ini.after" 2>/dev/null
if [ -n "$(find DLSSVideoPlayer.log -newermt '-60 seconds' 2>/dev/null)" ]; then
  cp DLSSVideoPlayer.log "$OUT/player.log"
else
  echo "STALE LOG" > "$OUT/player.log"
fi

# The self-check lines. A run without "Generated frame dump: wrote" produced no
# measurement; an external arm without "external motion field is being drawn"
# never fed the field, whatever its ini said.
grep -E "Motion guide backend:|external motion field|Generated frame dump:|the island produced its first frame|cadence active" \
    "$OUT/player.log" > "$OUT/self-check.txt" 2>/dev/null
FRAMES=$(ls "$OUT"/gen_*.bgra8 2>/dev/null | wc -l)
printf '%-8s %-9s gen_frames=%-3s (want %s)\n' "$NAME" "$ARM" "$FRAMES" "$COUNT"
printf '  %s\n' "self-check: $OUT/self-check.txt"
cat "$OUT/self-check.txt"
