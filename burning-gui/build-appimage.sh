#!/usr/bin/env bash
set -Eeuo pipefail

if (( $# != 6 )); then
    printf 'Usage: %s BUILD_DIR TOOLS_DIR OUTPUT_DIR VERSION QMAKE CURL\n' "$0" >&2
    exit 2
fi

BUILD_DIR="$1"
TOOLS_DIR="$2"
OUTPUT_DIR="$3"
VERSION="$4"
QMAKE_PATH="$5"
CURL_PATH="$6"
PROJECT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
APP_DIR="$BUILD_DIR/appimage-work/AppDir"
SOURCE_BUILD_DIR="$BUILD_DIR/vendor-build"

# Fixed upstream releases and verified SHA-256 digests keep packaging helpers
# and the embedded Type 2 runtime reproducible. They are cached outside vendor/.
LINUXDEPLOY_URL="https://github.com/linuxdeploy/linuxdeploy/releases/download/1-alpha-20251107-1/linuxdeploy-x86_64.AppImage"
LINUXDEPLOY_SHA256="c20cd71e3a4e3b80c3483cef793cda3f4e990aca14014d23c544ca3ce1270b4d"
QT_PLUGIN_URL="https://github.com/linuxdeploy/linuxdeploy-plugin-qt/releases/download/1-alpha-20250213-1/linuxdeploy-plugin-qt-x86_64.AppImage"
QT_PLUGIN_SHA256="15106be885c1c48a021198e7e1e9a48ce9d02a86dd0a1848f00bdbf3c1c92724"
APPIMAGETOOL_URL="https://github.com/AppImage/appimagetool/releases/download/1.9.1/appimagetool-x86_64.AppImage"
APPIMAGETOOL_SHA256="ed4ce84f0d9caff66f50bcca6ff6f35aae54ce8135408b3fa33abfc3cb384eb0"
RUNTIME_URL="https://github.com/AppImage/type2-runtime/releases/download/20251108/runtime-x86_64"
RUNTIME_SHA256="2fca8b443c92510f1483a883f60061ad09b46b978b2631c807cd873a47ec260d"

if [[ "$(uname -m)" != "x86_64" ]]; then
    printf 'This AppImage target currently supports x86_64 hosts only.\n' >&2
    exit 1
fi
if ! command -v mksquashfs >/dev/null 2>&1; then
    printf 'AppImage packaging requires mksquashfs (squashfs-tools).\n' >&2
    exit 1
fi
if ! command -v readelf >/dev/null 2>&1; then
    printf 'AppImage packaging requires readelf (binutils) for its ABI audit.\n' >&2
    exit 1
fi

mkdir -p "$TOOLS_DIR" "$OUTPUT_DIR" "$(dirname "$APP_DIR")"

fetch_verified() {
    local filename="$1"
    local url="$2"
    local expected_sha256="$3"
    local destination="$TOOLS_DIR/$filename"
    local temporary="$destination.part"

    if [[ -f "$destination" ]] &&
        printf '%s  %s\n' "$expected_sha256" "$destination" | sha256sum --check --status; then
        chmod 755 "$destination"
        return
    fi

    rm -f "$destination" "$temporary"
    "$CURL_PATH" --fail --location --retry 3 --output "$temporary" "$url"
    if ! printf '%s  %s\n' "$expected_sha256" "$temporary" | sha256sum --check --status; then
        rm -f "$temporary"
        printf 'Checksum verification failed for %s.\n' "$filename" >&2
        exit 1
    fi
    mv "$temporary" "$destination"
    chmod 755 "$destination"
}

fetch_verified linuxdeploy-x86_64.AppImage "$LINUXDEPLOY_URL" "$LINUXDEPLOY_SHA256"
fetch_verified linuxdeploy-plugin-qt-x86_64.AppImage "$QT_PLUGIN_URL" "$QT_PLUGIN_SHA256"
fetch_verified appimagetool-x86_64.AppImage "$APPIMAGETOOL_URL" "$APPIMAGETOOL_SHA256"
fetch_verified runtime-x86_64 "$RUNTIME_URL" "$RUNTIME_SHA256"

LINUXDEPLOY="$TOOLS_DIR/linuxdeploy-x86_64.AppImage"
QT_PLUGIN="$TOOLS_DIR/linuxdeploy-plugin-qt-x86_64.AppImage"
APPIMAGETOOL="$TOOLS_DIR/appimagetool-x86_64.AppImage"
RUNTIME="$TOOLS_DIR/runtime-x86_64"
export APPIMAGE_EXTRACT_AND_RUN=1
export QMAKE="$QMAKE_PATH"
QT_INSTALL_PLUGINS="$("$QMAKE_PATH" -query QT_INSTALL_PLUGINS)"
EXTRA_PLATFORM_PLUGINS=""
QT_WAYLAND_AVAILABLE=0
for wayland_plugin in "$QT_INSTALL_PLUGINS/platforms"/libqwayland*.so; do
    [[ -f "$wayland_plugin" ]] || continue
    QT_WAYLAND_AVAILABLE=1
    EXTRA_PLATFORM_PLUGINS+="${EXTRA_PLATFORM_PLUGINS:+;}$(basename "$wayland_plugin")"
done
if (( QT_WAYLAND_AVAILABLE != 0 )) &&
    [[ -f "$QT_INSTALL_PLUGINS/wayland-shell-integration/libxdg-shell.so" ]]; then
    export EXTRA_PLATFORM_PLUGINS
else
    # A Wayland platform plugin without its xdg-shell integration fails during
    # startup. In that case ship the working XCB platform only.
    EXTRA_PLATFORM_PLUGINS=""
fi

rm -rf "$APP_DIR"
mkdir -p "$APP_DIR"
DESTDIR="$APP_DIR" cmake --install "$BUILD_DIR" --prefix /usr

DOC_DIR="$APP_DIR/usr/share/doc/pce-disc-burner"
mkdir -p "$DOC_DIR/licenses/cdrdao" "$DOC_DIR/licenses/cdrtools"
mkdir -p "$DOC_DIR/sources"
cp "$PROJECT_DIR/../vendor/README.md" "$DOC_DIR/THIRD_PARTY_SOURCES.md"
cp "$PROJECT_DIR/../vendor/cdrdao-1.2.6.tar.bz2" "$DOC_DIR/sources/"
cp "$PROJECT_DIR/../vendor/cdrtools-3.02a09.tar.bz2" "$DOC_DIR/sources/"
cp "$SOURCE_BUILD_DIR/cdrdao-1.2.6/COPYING" "$DOC_DIR/licenses/cdrdao/COPYING"
cp "$SOURCE_BUILD_DIR/cdrtools-3.02/COPYING" "$DOC_DIR/licenses/cdrtools/COPYING"
cp "$SOURCE_BUILD_DIR/cdrtools-3.02/CDDL.Schily.txt" "$DOC_DIR/licenses/cdrtools/CDDL.Schily.txt"
cp "$SOURCE_BUILD_DIR/cdrtools-3.02/cdrecord/COPYING" "$DOC_DIR/licenses/cdrtools/cdrecord-COPYING"
cp "$SOURCE_BUILD_DIR/cdrtools-3.02/cdrecord/LICENSE" "$DOC_DIR/licenses/cdrtools/cdrecord-LICENSE"

DESKTOP_FILE="$APP_DIR/usr/share/applications/pce-disc-burner.desktop"
ICON_FILE="$APP_DIR/usr/share/icons/hicolor/scalable/apps/pc-engine-pc-fx-disc-burner.svg"
GUI_BINARY="$APP_DIR/usr/bin/pce-disc-burner"
CDRDAO_BINARY="$APP_DIR/usr/bin/backends/cdrdao"
CDRECORD_BINARY="$APP_DIR/usr/bin/backends/cdrecord"
READCD_BINARY="$APP_DIR/usr/bin/backends/readcd"

"$LINUXDEPLOY" --appdir "$APP_DIR" \
    --deploy-deps-only "$GUI_BINARY" \
    --deploy-deps-only "$CDRDAO_BINARY" \
    --deploy-deps-only "$CDRECORD_BINARY" \
    --deploy-deps-only "$READCD_BINARY" \
    --desktop-file "$DESKTOP_FILE" \
    --icon-file "$ICON_FILE" \
    --plugin qt

PLUGIN_DIR="$APP_DIR/usr/plugins"
if [[ -n "$EXTRA_PLATFORM_PLUGINS" ]]; then
    for wayland_group in \
        wayland-shell-integration \
        wayland-decoration-client \
        wayland-graphics-integration-client; do
        source_group="$QT_INSTALL_PLUGINS/$wayland_group"
        if [[ -d "$source_group" ]]; then
            mkdir -p "$PLUGIN_DIR/$wayland_group"
            cp -a "$source_group/." "$PLUGIN_DIR/$wayland_group/"
        fi
    done
fi
find "$PLUGIN_DIR/imageformats" -maxdepth 1 -type f \
    ! -name 'libqgif.so' ! -name 'libqico.so' ! -name 'libqjpeg.so' ! -name 'libqsvg.so' \
    -delete 2>/dev/null || true
rm -f "$PLUGIN_DIR/platforminputcontexts/libibusplatforminputcontextplugin.so" \
    "$PLUGIN_DIR/platforminputcontexts/libqtvirtualkeyboardplugin.so"
rm -rf "$PLUGIN_DIR/xcbglintegrations"
for unused_qt_module in \
    "$APP_DIR/usr/lib"/libQt6Network.so* "$APP_DIR/usr/lib"/libQt6OpenGL.so* \
    "$APP_DIR/usr/lib"/libQt6Pdf.so* "$APP_DIR/usr/lib"/libQt6PrintSupport.so* \
    "$APP_DIR/usr/lib"/libQt6Qml.so* "$APP_DIR/usr/lib"/libQt6QmlMeta.so* \
    "$APP_DIR/usr/lib"/libQt6QmlModels.so* "$APP_DIR/usr/lib"/libQt6QmlWorkerScript.so* \
    "$APP_DIR/usr/lib"/libQt6Quick.so* "$APP_DIR/usr/lib"/libQt6VirtualKeyboard.so*; do
    rm -f "$unused_qt_module"
done
find "$PLUGIN_DIR" -mindepth 1 -type d -empty -delete

# linuxdeploy intentionally skips some common libraries. Collect the external
# dependencies of the app, its backends, and the small Qt plugin set, then
# explicitly bundle those libraries (including libstdc++ and libcap).
LD_LIBRARY_PATH="$APP_DIR/usr/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
export LD_LIBRARY_PATH
ELF_FILES=(
    "$GUI_BINARY" "$CDRDAO_BINARY" "$CDRECORD_BINARY" "$READCD_BINARY"
    "$PLUGIN_DIR/platforms/libqxcb.so"
    "$PLUGIN_DIR/platformthemes/libqxdgdesktopportal.so"
    "$PLUGIN_DIR/platforminputcontexts/libcomposeplatforminputcontextplugin.so"
    "$PLUGIN_DIR/imageformats/libqgif.so" "$PLUGIN_DIR/imageformats/libqico.so"
    "$PLUGIN_DIR/imageformats/libqjpeg.so" "$PLUGIN_DIR/imageformats/libqsvg.so"
)
for wayland_plugin in "$PLUGIN_DIR/platforms"/libqwayland*.so; do
    [[ -f "$wayland_plugin" ]] && ELF_FILES+=("$wayland_plugin")
done
if [[ -n "$EXTRA_PLATFORM_PLUGINS" ]]; then
    for wayland_group in \
        wayland-shell-integration \
        wayland-decoration-client \
        wayland-graphics-integration-client; do
        for wayland_plugin in "$PLUGIN_DIR/$wayland_group"/*.so*; do
            [[ -f "$wayland_plugin" ]] && ELF_FILES+=("$wayland_plugin")
        done
    done
fi
EXTERNAL_LIBRARIES=()
declare -A SEEN_EXTERNAL_LIBRARIES=()
declare -A NEEDED_LIBRARIES=()
for elf in "${ELF_FILES[@]}"; do
    if [[ ! -f "$elf" ]]; then
        printf 'Required Qt runtime plugin is missing: %s\n' "$elf" >&2
        exit 1
    fi
    output="$(ldd "$elf")"
    if grep -q 'not found' <<<"$output"; then
        printf 'Unresolved dependency in %s:\n%s\n' "$elf" "$output" >&2
        exit 1
    fi
    while IFS= read -r line; do
        soname="$(awk '{print $1}' <<<"$line")"
        resolved="$(awk '$2 == "=>" {print $3; exit} $1 ~ /^\// {print $1; exit}' <<<"$line")"
        [[ -n "$resolved" ]] || continue
        case "$resolved" in
            "$APP_DIR"/*)
                real_library="$(readlink -f "$resolved")"
                NEEDED_LIBRARIES["$real_library"]=1
                continue
                ;;
        esac
        library_name="$(basename "$soname")"
        case "$library_name" in
            libc.so.6|ld-linux*.so*|linux-vdso.so*|libm.so.6|libpthread.so.0|libdl.so.2|librt.so.1|libresolv.so.2|libutil.so.1)
                continue
                ;;
        esac
        if [[ -z "${SEEN_EXTERNAL_LIBRARIES[$resolved]:-}" ]]; then
            SEEN_EXTERNAL_LIBRARIES["$resolved"]=1
            EXTERNAL_LIBRARIES+=(--library "$resolved")
        fi
    done <<<"$output"
done

# Drop modules and plugin dependencies pulled in by Qt that this app never
# loads. Only the closure of the GUI, backends, and retained plugins stays.
while IFS= read -r library_path; do
    real_library="$(readlink -f "$library_path" 2>/dev/null || true)"
    if [[ -z "$real_library" || -z "${NEEDED_LIBRARIES[$real_library]:-}" ]]; then
        rm -f "$library_path"
    fi
done < <(find "$APP_DIR/usr/lib" -mindepth 1 -maxdepth 1 \( -type f -o -type l \) -print)

if (( ${#EXTERNAL_LIBRARIES[@]} > 0 )); then
    "$LINUXDEPLOY" --appdir "$APP_DIR" "${EXTERNAL_LIBRARIES[@]}"
fi
cp "$PROJECT_DIR/appimage/AppRun" "$APP_DIR/AppRun"
chmod 755 "$APP_DIR/AppRun"
rm -f "$APP_DIR/AppRun.wrapped"

# Every app and bundled Qt plugin dependency must resolve inside the AppDir,
# apart from the host kernel, ELF loader, and glibc ABI. Display/graphics servers
# remain host services; their client libraries are bundled here.
DEPENDENCY_REPORT="$BUILD_DIR/appimage-dependencies.txt"
GLIBC_SYMBOLS="$(
    while IFS= read -r elf; do
        readelf --version-info "$elf" 2>/dev/null |
            grep -oE 'GLIBC_[0-9]+([.][0-9]+)+' || true
    done < <(find "$APP_DIR/usr" -type f -print)
)"
GLIBC_SYMBOL_FLOOR="$(printf '%s\n' "$GLIBC_SYMBOLS" | sort -V | tail -n 1)"
printf 'Build host: %s; highest required glibc symbol: %s.\n' \
    "$(getconf GNU_LIBC_VERSION)" "${GLIBC_SYMBOL_FLOOR:-unknown}" > "$DEPENDENCY_REPORT"
DEPENDENCY_ERROR=0
audit_elf() {
    local elf="$1"
    local output line soname resolved

    if ! output="$(LD_LIBRARY_PATH="$APP_DIR/usr/lib" ldd "$elf" 2>&1)"; then
        printf 'Could not inspect dependencies of %s:\n%s\n' "$elf" "$output" >&2
        DEPENDENCY_ERROR=1
        return
    fi
    if grep -q 'not found' <<<"$output"; then
        printf 'Unresolved dependency in %s:\n%s\n' "$elf" "$output" >&2
        DEPENDENCY_ERROR=1
        return
    fi

    while IFS= read -r line; do
        soname="$(awk '{print $1}' <<<"$line")"
        resolved="$(awk '$2 == "=>" {print $3; exit} $1 ~ /^\// {print $1; exit}' <<<"$line")"
        [[ -n "$resolved" ]] || continue

        case "$resolved" in
            "$APP_DIR"/*)
                printf 'bundled: %s -> %s\n' "$soname" "${resolved#"$APP_DIR"}" >> "$DEPENDENCY_REPORT"
                ;;
            *)
                case "$(basename "$soname")" in
                    libc.so.6|ld-linux*.so*|linux-vdso.so*|libm.so.6|libpthread.so.0|libdl.so.2|librt.so.1|libresolv.so.2|libutil.so.1)
                        printf 'host ABI: %s -> %s\n' "$soname" "$resolved" >> "$DEPENDENCY_REPORT"
                        ;;
                    *)
                        printf 'Unexpected host library dependency in %s: %s -> %s\n' \
                            "$elf" "$soname" "$resolved" >&2
                        DEPENDENCY_ERROR=1
                        ;;
                esac
                ;;
        esac
    done <<<"$output"
}

for elf in "${ELF_FILES[@]}"; do
    audit_elf "$elf"
done

if (( DEPENDENCY_ERROR != 0 )); then
    printf 'The AppDir is missing bundled libraries; see %s.\n' "$DEPENDENCY_REPORT" >&2
    exit 1
fi

OUTPUT_FILE="$OUTPUT_DIR/PceDiscBurner-${VERSION}-x86_64.AppImage"
rm -f "$OUTPUT_FILE"
ARCH=x86_64 APPIMAGE_EXTRACT_AND_RUN=1 \
    "$APPIMAGETOOL" --runtime-file "$RUNTIME" "$APP_DIR" "$OUTPUT_FILE"
chmod 755 "$OUTPUT_FILE"
printf 'Created %s\nDependency audit: %s\n' "$OUTPUT_FILE" "$DEPENDENCY_REPORT"
