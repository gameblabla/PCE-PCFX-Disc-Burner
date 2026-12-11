#!/usr/bin/env bash
set -Eeuo pipefail

if (( $# != 5 )); then
    printf 'Usage: %s VENDOR_DIR BUILD_DIR BACKEND_DIR MAKE_PATH JOBS\n' "$0" >&2
    exit 2
fi

VENDOR_DIR="$1"
BUILD_DIR="$2"
BACKEND_DIR="$3"
MAKE_PATH="$4"
JOBS="$5"
SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)"

CDRDAO_ARCHIVE="$VENDOR_DIR/cdrdao-1.2.6.tar.bz2"
CDRTOOLS_ARCHIVE="$VENDOR_DIR/cdrtools-3.02a09.tar.bz2"
CDRDAO_SOURCE="$BUILD_DIR/cdrdao-1.2.6"
CDRTOOLS_SOURCE="$BUILD_DIR/cdrtools-3.02"
EMPTY_PKG_CONFIG="$BUILD_DIR/empty-pkg-config"

mkdir -p "$BUILD_DIR" "$BACKEND_DIR" "$EMPTY_PKG_CONFIG"

(
    cd "$VENDOR_DIR"
    sha256sum -c SHA256SUMS
)

if [[ ! -d "$CDRDAO_SOURCE" ]]; then
    tar -xjf "$CDRDAO_ARCHIVE" -C "$BUILD_DIR"
fi
if [[ ! -d "$CDRTOOLS_SOURCE" ]]; then
    tar -xjf "$CDRTOOLS_ARCHIVE" -C "$BUILD_DIR"
fi

# CDRtools 3.02a09 parses MODE1/2352 in a CUE file but rejects it instead of
# accepting the raw sectors, unlike its MODE2/2352 path. Apply the small parser
# fix so the bundled cdrecord can write mixed-mode PC-FX CUE sheets.
if ! grep -q 'Preserve those sectors instead of treating them as' \
    "$CDRTOOLS_SOURCE/cdrecord/cue.c"; then
    patch --silent -p1 -d "$CDRTOOLS_SOURCE" \
        < "$SCRIPT_DIR/patches/cdrtools-mode1-2352.patch"
fi
if ! grep -q 'Carry -shorttrack into the CUE-generated track flags' \
    "$CDRTOOLS_SOURCE/cdrecord/cdrecord.c"; then
    patch --silent -p1 -d "$CDRTOOLS_SOURCE" \
        < "$SCRIPT_DIR/patches/cdrtools-shorttrack-cue.patch"
fi
# The MODE1/2352 parser fix above keeps raw sectors, but its cue entry must
# still carry Mode 1 data form, or the drive rejects the SAO CUE sheet.
if ! grep -q 'CUE with MODE1/2352 keeps the raw 2352-byte sectors' \
    "$CDRTOOLS_SOURCE/cdrecord/drv_mmc.c"; then
    patch --silent -p1 -d "$CDRTOOLS_SOURCE" \
        < "$SCRIPT_DIR/patches/cdrtools-mode1-raw-cue-dataform.patch"
fi

if [[ ! -f "$CDRDAO_SOURCE/Makefile" ]]; then
    (
        cd "$CDRDAO_SOURCE"
        PKG_CONFIG_LIBDIR="$EMPTY_PKG_CONFIG" PKG_CONFIG_PATH= \
            ./configure --prefix="$BUILD_DIR/cdrdao-install" \
                --without-gcdmaster --without-ogg-support \
                --without-mp3-support --without-lame
    )
fi
"$MAKE_PATH" -C "$CDRDAO_SOURCE" -j"$JOBS"

# Cdrtools 3.02a09's cdda2wav configure probes fail with modern GCC/Linux
# headers. This app only needs cdrecord and readcd, so omit unrelated programs
# and man-page targets while retaining their shared source libraries.
for target in \
    "$CDRTOOLS_SOURCE/TARGETS/55btcflash" \
    "$CDRTOOLS_SOURCE/TARGETS/55cdda2wav" \
    "$CDRTOOLS_SOURCE/TARGETS/55cmd" \
    "$CDRTOOLS_SOURCE/TARGETS/55mkisofs" \
    "$CDRTOOLS_SOURCE/TARGETS/55mkisofs!@!diag" \
    "$CDRTOOLS_SOURCE/TARGETS/55rscsi" \
    "$CDRTOOLS_SOURCE/TARGETS/55scgcheck" \
    "$CDRTOOLS_SOURCE/TARGETS/55scgskeleton" \
    "$CDRTOOLS_SOURCE/TARGETS/85man"; do
    rm -f "$target"
done

# Upstream CDRtools warns that its build is not parallel-safe. Keep this part
# serial; the Cdrdao build above still uses the configured job count.
"$MAKE_PATH" -C "$CDRTOOLS_SOURCE" GMAKE_NOWARN=true \
    CFLAGS=-Wno-error=implicit-int -j1

find_backend_binary() {
    local tool="$1"
    local result
    result="$(find "$CDRTOOLS_SOURCE/$tool/OBJ" -type f -name "$tool" -perm -u+x -print -quit)"
    if [[ -z "$result" ]]; then
        printf 'Could not find the built %s executable.\n' "$tool" >&2
        exit 1
    fi
    printf '%s' "$result"
}

cp "$CDRDAO_SOURCE/dao/cdrdao" "$BACKEND_DIR/cdrdao"
cp "$(find_backend_binary cdrecord)" "$BACKEND_DIR/cdrecord"
cp "$(find_backend_binary readcd)" "$BACKEND_DIR/readcd"
chmod 755 "$BACKEND_DIR/cdrdao" "$BACKEND_DIR/cdrecord" "$BACKEND_DIR/readcd"
