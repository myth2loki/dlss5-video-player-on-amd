#!/usr/bin/env bash
# Stage-1/2 A/B for the resolve pass: how the 8x8 field becomes per-pixel motion.
#
#   run_resolve_edge_ab.sh <clip> <arm> [field|output|both]
#
# Arms:
#   plain-N   NEAREST, the shipped expansion
#   edge-N    joint-bilateral (DLSS5_NVOF_RESOLVE_EDGE), colour-weighted blend
#   select-N  residual-scored selection (DLSS5_NVOF_RESOLVE_SELECT)
#   sigXXX    edge arm with a different colour tolerance
#   zero-N    NEAREST + the zero-motion test on the FidelityFX arm
#   selzero-N selection + the zero-motion test
#   select-N  ... and plain/edge/zero combinations, see the case below.
#
# Every arm keeps DLSS_VIDEO_MOTION_FLOW=ffx: the estimator is held fixed and only
# PSNvofMotion's expansion changes. run_arm.sh takes the arm name as the estimator
# name, so each arm gets its own FLOWAB_RUNS root and is scored as the `ffx` arm
# there. The DLSS5_* switches are inherited by run_arm.sh and then by the player
# process; the player logs which arm it got.
set -u
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
CLIP="$1"; LABEL="$2"; MODE="${3:-field}"
EDGE=0; SELECT=0; ZERO=0; SUB=0
case "$LABEL" in
  plain|plain-0|plain-1|plain-2) ;;
  edge|edge-0|edge-1|edge-2)     EDGE=1 ;;
  sig003|sig030|sig060)          EDGE=1 ;;
  select|select-0|select-1|select-2) SELECT=1 ;;
  sub|sub-0|sub-1|sub-2)         SELECT=1; SUB=1 ;;
  zero|zero-0|zero-1)            ZERO=1 ;;
  selzero|selzero-0|selzero-1)   SELECT=1; ZERO=1 ;;
  prevlum|prevlum-0)             SELECT=2 ;;
  currlum|currlum-0)             SELECT=3 ;;
  *) echo "usage: run_resolve_edge_ab.sh <clip> <plain|edge|select|sub|zero|selzero> [-0..] [field|output|both]" >&2; exit 2 ;;
esac
# FLOWAB_ARM_ROOT keeps a second corpus apart from the first one's dumps: the
# arm label is the directory name under it, so the same arm on a different clip
# set lands in a different tree and score_runs.py never mixes the two.
ARM_ROOT="${FLOWAB_ARM_ROOT:-$HERE/runs-resolve-edge}"
FLOWAB_RUNS="$ARM_ROOT/$LABEL" \
DLSS5_NVOF_RESOLVE_EDGE="$EDGE" \
DLSS5_NVOF_RESOLVE_SELECT="$SELECT" \
DLSS5_NVOF_ZERO_MOTION="$ZERO" \
DLSS5_NVOF_SELECT_SUB="$SUB" \
  bash "$HERE/run_arm.sh" "$CLIP" ffx "$MODE"
