#!/usr/bin/env bash
# Batch runner for the pre-registered multi-clip external-MV A/B.
#
#   MOVIE_PHASE=main|repeat|display  bash tools/flow-ab/run_movie_batch.sh
#
# Segment table and FG_DUMP_FROM come from docs/FG-EXTERNAL-MV-AB-zh.md §10.1.
# Do NOT edit them after seeing any control/external comparison numbers.
# main    -> runs-movie/<clip>/{control,external}        (groups A, B)
# repeat  -> runs-movie-repeat/<clip>/{control,external} (groups C, D, noise floor)
# display -> runs-movie/<clip>/display on rp03/rp06 only (group E, flag control)
set -u
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"
CLIPS="${FG_CLIPS:-$HERE/clips}"
PHASE="${MOVIE_PHASE:-main}"
case "$PHASE" in
  main)    ROOT="${FG_RUNS:-$HERE/runs-movie}";         ARMS="control external" ;;
  repeat)  ROOT="${FG_RUNS:-$HERE/runs-movie-repeat}";  ARMS="control external" ;;
  display) ROOT="${FG_RUNS:-$HERE/runs-movie}";         ARMS="display" ;;
  *) echo "unknown MOVIE_PHASE '$PHASE'" >&2; exit 2 ;;
esac
TRASH="${FG_TRASH:-$HERE/trash-movie}"
COUNT=12

# name  FG_DUMP_FROM  FG_RUN_SECONDS   (RUN = FROM/fps + 7~8 s of headroom)
SEGMENTS=(
  "rp01 156 14"
  "rp02 132 13"
  "rp03 120 13"
  "rp04 144 14"
  "rp05 156 14"
  "rp06 240 18"
)
mkdir -p "$ROOT" "$TRASH"
SUMMARY="$ROOT/batch-summary.txt"
: > "$SUMMARY"

verify_arm() {
  local out="$1" arm="$2" name="$3" phase="$4"
  local frames wrote drawn island cadence backend status=OK detail
  frames=$(ls "$out"/gen_*.bgra8 2>/dev/null | wc -l)
  wrote=$(grep -c "Generated frame dump: wrote ${COUNT} raw midpoints" "$out/player.log" 2>/dev/null || true)
  drawn=$(grep -c "external motion field is being drawn" "$out/player.log" 2>/dev/null || true)
  island=$(grep -c "the island produced its first frame" "$out/player.log" 2>/dev/null || true)
  cadence=$(grep -c "cadence active" "$out/player.log" 2>/dev/null || true)
  backend=$(grep -c "Motion guide backend: FidelityFX optical flow" "$out/player.log" 2>/dev/null || true)
  [ "$frames" -eq "$COUNT" ] || status=FAIL
  [ "${wrote:-0}" -ge 1 ] || status=FAIL
  [ "${island:-0}" -ge 1 ] || status=FAIL
  [ "${cadence:-0}" -ge 1 ] || status=FAIL
  [ "${backend:-0}" -ge 1 ] || status=FAIL
  if [ "$arm" = control ]; then
    [ "${drawn:-0}" -eq 0 ] || status=FAIL
  else
    [ "${drawn:-0}" -ge 1 ] || status=FAIL
  fi
  # manifest: 13 columns, no reset, hasPrev=1, arm constant, one historyGeneration
  local want=0
  [ "$arm" = external ] && want=1
  [ "$arm" = display ] && want=2
  detail=$(awk -v want="$want" '
    NF < 13 { bad++; next }
    { n++; if ($7 != 0 || $13 != 0) bad++; if ($8 != 1) bad++;
      if ($9 != want) bad++; hg[$12] = 1 }
    END { h = 0; for (k in hg) h++;
          printf "rows=%d bad=%d hg=%d", n, bad, h;
          if (n != '"$COUNT"' || bad > 0 || h != 1) printf " MANIFEST_FAIL" }
  ' "$out/manifest.txt" 2>/dev/null || echo "manifest=MISSING MANIFEST_FAIL")
  case "$detail" in *MANIFEST_FAIL*|*MISSING*) status=FAIL ;; esac
  printf '%-6s %-6s %-8s frames=%-3s wrote=%-2s drawn=%-2s island=%-2s cadence=%-2s backend=%-2s %-28s %s\n' \
    "$phase" "$name" "$arm" "$frames" "${wrote:-0}" "${drawn:-0}" "${island:-0}" \
    "${cadence:-0}" "${backend:-0}" "$detail" "$status" | tee -a "$SUMMARY"
}

for seg in "${SEGMENTS[@]}"; do
  read -r NAME FROM RUN <<<"$seg"
  if [ "$PHASE" = display ] && [ "$NAME" != rp03 ] && [ "$NAME" != rp06 ]; then
    continue
  fi
  for ARM in $ARMS; do
    echo "===== phase=$PHASE clip=$NAME arm=$ARM FROM=$FROM RUN=${RUN}s ====="
    FG_CLIPS="$CLIPS" FG_RUNS="$ROOT" FG_TRASH="$TRASH" \
    FG_DUMP_FROM="$FROM" FG_DUMP_COUNT="$COUNT" FG_RUN_SECONDS="$RUN" \
      bash "$HERE/run_fg_mv_arm.sh" "$NAME" "$ARM" > "$ROOT/$NAME-$ARM.runlog" 2>&1
    grep -E "^${NAME} |external motion field is being drawn|Generated frame dump: wrote|was refused|could not be created|island unavailable|DEVICE_REMOVED" \
      "$ROOT/$NAME-$ARM.runlog" | tail -5 || true
    verify_arm "$ROOT/$NAME/$ARM" "$ARM" "$NAME" "$PHASE"
  done
done
echo "=== BATCH SUMMARY ($PHASE) ==="
cat "$SUMMARY"
