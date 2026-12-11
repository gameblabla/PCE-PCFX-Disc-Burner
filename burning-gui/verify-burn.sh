#!/usr/bin/env bash
# Verify a burned PC-FX / PC Engine disc against the CUE it was burned from.
#
#   sudo burning-gui/verify-burn.sh image.cue [/dev/sr0]
#
# 1. prints the track layout the CUE requires (INDEX 01 of every track = TOC entry)
# 2. reads the disc's real TOC and compares track starts, lead-out and data/audio type
# 3. reads the disc back as raw 2352-byte sectors and compares every track-data sector
#    (INDEX 01 onward) with the image, then dumps the boot-critical sectors
#
# Why: a PC-FX BIOS only boots a disc whose boot track starts exactly where the BIOS
# expects it, and a burner can silently move a track start (cdrecord moved Track 2 of
# the RAINBOW disc from LBA 600 to 375).  `cd-info` shows the same TOC:
#   cd-info /dev/sr0   ->  "2: 00:10:00  000600 data"   is right,
#                          "2: 00:07:00  000375 data"   is a bad burn.
set -Eeuo pipefail

HERE="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)"
CUE="${1:?usage: $0 image.cue [device]}"
DEV="${2:-/dev/sr0}"
BUILD="$HERE/../build/burning-gui"
BURNER="$BUILD/pce-disc-burner";            [[ -x "$BURNER" ]]   || BURNER="$(command -v pce-disc-burner || true)"
CDRECORD="$BUILD/backends/cdrecord";        [[ -x "$CDRECORD" ]] || CDRECORD="$(command -v cdrecord || true)"
CDRDAO="$BUILD/backends/cdrdao";            [[ -x "$CDRDAO" ]]   || CDRDAO="$(command -v cdrdao || true)"
[[ -n "$BURNER" && -n "$CDRECORD" ]] || { echo "need pce-disc-burner and cdrecord (build burning-gui first)"; exit 1; }
export QT_QPA_PLATFORM=offscreen

work="$(mktemp -d)"; trap 'rm -rf "$work"' EXIT

echo "== 1. what the CUE requires"
"$BURNER" --check-cue "$CUE" | tee "$work/layout.txt"
read -r -a want < <(grep '^TOC ' "$work/layout.txt" | cut -d' ' -f2-)

echo; echo "== 2. what the disc's TOC says ($DEV)"
"$CDRECORD" -toc "dev=$DEV" 2>/dev/null | tee "$work/toc.txt" | grep -E '^(first|last) track|^track:' || true
mapfile -t got < <(grep -oE '^track:\s*(lout|[0-9]+)\s+lba:\s*-?[0-9]+' "$work/toc.txt" | sed -E 's/.*lba:\s*//')
ok=1
echo; printf '%-8s %-14s %-10s\n' track expected disc
for i in "${!want[@]}"; do
    label=$((i + 1)); [[ $i -eq $((${#want[@]} - 1)) ]] && label=lout
    flag=""; [[ "${want[$i]}" == "${got[$i]:-missing}" ]] || { flag="  <-- MISMATCH"; ok=0; }
    printf '%-8s %-14s %-10s%s\n' "$label" "${want[$i]}" "${got[$i]:-missing}" "$flag"
done
if (( ! ok )); then
    echo; echo "TOC MISMATCH: a PC-FX will not boot this disc (the BIOS reads the boot sector at the"
    echo "start of the first data track).  Re-burn with the current pce-disc-burner."
    exit 1
fi
echo "TOC matches the CUE."

echo; echo "== 3. raw sector readback (this reads the whole disc)"
"$CDRDAO" read-cd --device "$DEV" --driver generic-mmc-raw --read-raw \
    --datafile "$work/readback.raw" "$work/readback.toc" >"$work/cdrdao.log" 2>&1 || {
    tail -5 "$work/cdrdao.log"; echo "raw readback failed (some drives cannot return raw sectors)"; exit 2; }
"$BURNER" --check-cue "$CUE" --readback "$work/readback.raw" | tail -1

# The sectors the BIOS reads first: Read Header at the first data track, then the boot header.
first_data="${want[1]}"
echo; echo "== boot-critical sectors on the disc (first data track at LBA $first_data)"
for off in 0 1; do
    lba=$((first_data + off))
    python3 - "$work/readback.raw" "$lba" <<'EOF'
import sys
f, lba = sys.argv[1], int(sys.argv[2])
with open(f, 'rb') as fh:
    fh.seek(lba * 2352); s = fh.read(2352)
sync = s[:12] == bytes([0]) + bytes([255]) * 10 + bytes([0])
print(f"LBA {lba}: sync={'ok' if sync else 'MISSING'} header={s[12]:02x}:{s[13]:02x}:{s[14]:02x} mode={s[15]:02x} "
      f"payload={s[16:32].hex()}  {s[16:32]!r}")
EOF
done
echo "(the first data sector of a PC-FX disc starts with the text 'PC-FX:Hu_CD-ROM ')"
