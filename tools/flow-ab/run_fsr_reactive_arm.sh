#!/usr/bin/env bash
# One arm of the FSR 4 reactive-mask A/B: play a clip, dump the upscaled frames,
# keep the log that proves which inputs FSR received.
#
#   bash tools/flow-ab/run_fsr_reactive_arm.sh rp01 off
#   bash tools/flow-ab/run_fsr_reactive_arm.sh rp01 on
#
# Both arms force FSR 4 and the same motion estimator. Only DLSS5_FSR4_REACTIVE
# changes, so any picture delta is attributable to the reactive input.
set -u
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"
PLAYER_DIR="${PLAYER_DIR:-$REPO/build-ci/Release}"
ROOT="${FLOWAB_RUNS:-$HERE/runs-reactive}"
CLIPS="${FLOWAB_CLIPS:-$HERE/clips}"
TRASH="${FLOWAB_TRASH:-$HERE/trash-reactive}"
NAME="$1"; ARM="$2"
case "$ARM" in
  off) REACTIVE=0 ;;
  on)  REACTIVE=1 ;;
  *) echo "usage: run_fsr_reactive_arm.sh <clip-name> <off|on>" >&2; exit 2 ;;
esac
FROM="${FLOWAB_DUMP_FROM:-12}"
COUNT="${FLOWAB_DUMP_COUNT:-12}"
THRESHOLD="${FLOWAB_REACTIVE_THRESHOLD:-0.02}"
SCALE="${FLOWAB_REACTIVE_SCALE:-0.10}"
MAX="${FLOWAB_REACTIVE_MAX:-0.80}"
# FFX runtime constants. Empty means "do not call ffxConfigure", so an arm can
# force reactiveness without changing the shipped defaults.
FVELOCITY="${FLOWAB_FSR4_FVELOCITY:-}"
REACTIVENESS="${FLOWAB_FSR4_REACTIVENESS_SCALE:-}"
FSHADINGCHANGE="${FLOWAB_FSR4_FSHADINGCHANGE_SCALE:-}"
ACCUM_ADDED="${FLOWAB_FSR4_ACCUMULATION_ADDED:-}"
MIN_DISOCC="${FLOWAB_FSR4_MIN_DISOCCLUSION_ACCUMULATION:-}"
CLIP_WIN="$(cygpath -w "$CLIPS")"
OUT="$ROOT/$NAME/$ARM"
OUT_WIN="$(cygpath -w "$OUT")"
SEP='\'
CLIP_ARG="${CLIP_WIN}${SEP}${NAME}.mp4"

mkdir -p "$TRASH"
mv "$OUT" "$TRASH/$(basename "$(dirname "$OUT")")-$(basename "$OUT")-$(date +%s%N)" 2>/dev/null
mkdir -p "$OUT"

cd "$PLAYER_DIR" || exit 1
mv DLSSVideoPlayer.log DLSSVideoPlayer.log.previous 2>/dev/null
DLSS5_UPSCALE_ENGINE=1 \
DLSS_VIDEO_MOTION_FLOW=ffx \
DLSS5_FSR4_REACTIVE="$REACTIVE" \
DLSS5_FSR4_REACTIVE_THRESHOLD="$THRESHOLD" \
DLSS5_FSR4_REACTIVE_SCALE="$SCALE" \
DLSS5_FSR4_REACTIVE_MAX="$MAX" \
DLSS5_FSR4_FVELOCITY="$FVELOCITY" \
DLSS5_FSR4_REACTIVENESS_SCALE="$REACTIVENESS" \
DLSS5_FSR4_FSHADINGCHANGE_SCALE="$FSHADINGCHANGE" \
DLSS5_FSR4_ACCUMULATION_ADDED="$ACCUM_ADDED" \
DLSS5_FSR4_MIN_DISOCCLUSION_ACCUMULATION="$MIN_DISOCC" \
DLSS5_OUTPUT_DUMP="$OUT_WIN" \
DLSS5_OUTPUT_DUMP_FROM="$FROM" \
DLSS5_OUTPUT_DUMP_COUNT="$COUNT" \
    ./DLSSVideoPlayer.exe "$CLIP_ARG" >/dev/null 2>&1 &
sleep "${FLOWAB_RUN_SECONDS:-14}"
taskkill //F //IM DLSSVideoPlayer.exe >/dev/null 2>&1
sleep 1

if [ -n "$(find DLSSVideoPlayer.log -newermt '-90 seconds' 2>/dev/null)" ]; then
    cp DLSSVideoPlayer.log "$OUT/player.log"
else
    echo "STALE LOG" > "$OUT/player.log"
fi
FRAMES=$(ls "$OUT"/out_*.rgba16f 2>/dev/null | wc -l)
FLAG=$(grep -c 'DLSS5_FSR4_REACTIVE=1 - FSR 4 also receives' "$OUT/player.log" 2>/dev/null || true)
FSR=$(grep -c 'FSR Upscaling 4.1.1 is serving' "$OUT/player.log" 2>/dev/null || true)
DUMPED=$(grep -c 'Output frame dump: wrote' "$OUT/player.log" 2>/dev/null || true)
printf '%-8s %-4s frames=%-3s reactive_flag=%-2s fsr_serving=%-2s dump_done=%s map=%s/%s/%s\n' \
    "$NAME" "$ARM" "$FRAMES" "${FLAG:-0}" "${FSR:-0}" "${DUMPED:-0}" \
    "$THRESHOLD" "$SCALE" "$MAX"
grep -E 'FSR 4 reactive mask:' "$OUT/player.log" 2>/dev/null | tail -2
