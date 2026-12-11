#!/usr/bin/env bash
# Laser-off (-dummy) probe of the write path, so a layout can be tested WITHOUT using up a CD-R.
#
#   sudo burning-gui/probe-dummy.sh image.cue [/dev/sr0]
#
# Put a BLANK disc in the drive (a CD-RW is safest).  Each variant stages the CUE the way
# pce-disc-burner does, then runs `cdrecord -dummy` with a 25 s SCSI timeout and reports
# whether the drive accepted the writes across the audio->data boundary, where the first
# real attempt hung for 202 s ("Aborted Command" on the first pregap write at LBA 375).
#
# Variants
#   sao-pregap   cdrecord -dao  + staged CUE with PREGAP        (what failed on real media)
#   sao-nopregap cdrecord -dao  + staged CUE, cdrecord's default pregap
#   raw96r       cdrecord -raw96r + staged CUE with PREGAP      (cdrecord encodes every sector
#                itself, including the pregap, so the pregap is valid data, not bare zeros)
# Raw dummy writes are unsupported by many drives and may mark the medium complete: use a CD-RW.
set -uo pipefail
HERE="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)"
CUE="${1:?usage: $0 image.cue [device]}"; DEV="${2:-/dev/sr0}"
BUILD="$HERE/../build/burning-gui"
BURNER="$BUILD/pce-disc-burner"; CDRECORD="$BUILD/backends/cdrecord"
[[ -x "$BURNER" && -x "$CDRECORD" ]] || { echo "build burning-gui first"; exit 1; }
export QT_QPA_PLATFORM=offscreen
work="$(mktemp -d)"; trap 'rm -rf "$work"' EXIT
"$BURNER" --check-cue "$CUE" --stage "$work" >"$work/layout.txt" || { cat "$work/layout.txt"; exit 1; }
sed '/^PREGAP/d;/^    PREGAP/d' "$work/burn.cue" >"$work/burn_nopregap.cue"
head -6 "$work/layout.txt"

# A laser-off probe is only meaningful on a BLANK disc: a used or half-written CD-R makes the drive
# reject the cue sheet ("invalid field in parameter list") whatever the layout is.
echo; echo "== disc state"
"$CDRECORD" -reset "dev=$DEV" >/dev/null 2>&1 || true
sleep 3
"$CDRECORD" -minfo "dev=$DEV" >"$work/minfo.log" 2>&1
grep -iE "disk status|session status|Disk type|Manufacturer|Blocks|Current:" "$work/minfo.log" | head -8
if ! grep -qiE "disk status: *empty" "$work/minfo.log"; then
    echo
    echo "The disc in the drive is NOT blank (or the drive could not report it)."
    echo "Insert a fresh blank CD-R/CD-RW and run this again.  (Set FORCE=1 to probe anyway.)"
    [[ "${FORCE:-0}" == 1 ]] || exit 3
fi

run() {   # name mode cuefile
    local name=$1 mode=$2 cue=$3 start end rc
    echo; echo "== $name"
    "$CDRECORD" -reset "dev=$DEV" >/dev/null 2>&1 || true; sleep 3
    start=$(date +%s)
    "$CDRECORD" -v "$mode" -dummy dev="$DEV" speed="${SPEED:-4}" timeout=25 -swab "cuefile=$cue" >"$work/$name.log" 2>&1; rc=$?
    end=$(date +%s)
    grep -E "pregap for track|Starting new track|Sense Key|Sense Code|cmd finished|write track|Fixating|Write operation|error" "$work/$name.log" | head -14
    if (( rc == 0 )); then echo "RESULT $name: PASS (took $((end-start))s)"; else echo "RESULT $name: FAIL rc=$rc after $((end-start))s"; fi
}
# VARIANTS="raw96r" SPEED=16 limits the probe, e.g. to find the fastest speed raw96r survives.
variants="${VARIANTS:-sao-pregap sao-nopregap raw96r}"
for v in $variants; do
    case $v in
        sao-pregap)   run sao-pregap   -dao    "$work/burn.cue" ;;
        sao-nopregap) run sao-nopregap -dao    "$work/burn_nopregap.cue" ;;
        raw96r)       run raw96r       -raw96r "$work/burn.cue" ;;
    esac
done
echo; echo "Reset the drive / eject and reinsert the disc between runs if one variant fails."
