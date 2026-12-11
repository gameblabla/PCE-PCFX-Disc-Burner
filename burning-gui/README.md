# PC Engine / PC-FX Disc Burner

This is a native Qt 6 desktop application, independent of `burning.sh`. It opens
CUE files with the native file picker or by dropping one anywhere on the main
panel, detects Linux optical drives, and uses disc-at-once writing for homebrew
CD-R images.

## Build

Requirements: Qt 6 Widgets, CMake 3.21+, a C++17 compiler, GNU make, and the
usual C/C++ build tools. CMake builds `cdrdao`, `cdrecord`, and `readcd` from
the source archives in `vendor/`, then places them in `backends/` beside the
application. No system-installed burning programs or network access are needed
to build. `pkexec` invokes the desktop's PolicyKit authentication agent when a
burn operation needs elevated access. Install a PolicyKit agent for the desktop
session (KDE provides one), or configure optical-drive permissions for the
current user. Without either option, the app reports that drive access is
unavailable instead of silently trying a privileged write.

```sh
cmake -S burning-gui -B build/burning-gui -DCMAKE_BUILD_TYPE=Release
cmake --build build/burning-gui
./build/burning-gui/pce-disc-burner
```

The first build compiles the vendored backends and takes longer than later
Qt-only rebuilds. Set `-DPCE_BURN_BACKEND_JOBS=4` to change Cdrdao's build
parallelism; CDRtools is built serially for compatibility with its makefiles.
The AppImage target also needs `curl`, `readelf` from binutils, and `mksquashfs`
from squashfs-tools.

## AppImage

To enable the optional x86_64 AppImage target:

```sh
cmake -S burning-gui -B build/burning-gui -DCMAKE_BUILD_TYPE=Release \
  -DPCE_BUILD_APPIMAGE=ON
cmake --build build/burning-gui --target pce-disc-burner-appimage
```

The target stages the GUI and backends, bundles Qt 6 (including available XCB,
Wayland platform, and shell integration plugins) and every non-glibc shared
library needed by the GUI and backend executables, and creates
`PceDiscBurner-1.0-x86_64.AppImage`. The dependency audit is written to
`build/burning-gui/appimage-dependencies.txt`. Pinned linuxdeploy, its Qt
plugin, appimagetool, and the AppImage runtime are downloaded once into the
build directory and SHA-256 checked; the source archive builds stay offline.
The audit records the highest required glibc symbol version.
Set `-DPCE_APPIMAGE_OUTPUT_DIR=/some/path` to change the output directory.

AppImage still uses the host Linux kernel and glibc ABI and needs a working
desktop/display service and optical device permissions. It does not need the
host Qt installation, C++ runtime, `libcap`, or separately installed disc
burning tools. Elevated backend launches are staged outside the AppImage's FUSE
mount, together with its bundled runtime libraries, so PolicyKit can access and
execute them. The image includes the Cdrdao and CDRtools source archives and
license notices. AppImage packaging cannot safely bundle glibc itself, so build
on the oldest Linux base you intend to support. This target currently emits
x86_64 images.

## Writing behavior

- Cdrdao handles single-file CUE sheets with a single data-track family. The
  selected driver and speed are passed through, and audio bytes are swapped as
  in `burning.sh`.
- Mixed MODE1/MODE2 sheets and multi-file CUE sheets use `cdrecord`'s CUE
  backend. This includes the supplied PC-FX example, whose two tracks are
  MODE1/2352 and MODE2/2352. The bundled CDRtools backend includes a small
  parser fix that preserves raw MODE1/2352 sectors; upstream CDRtools 3.02a09
  otherwise rejects that track mode before writing. The bundled backend also
  describes those MODE1/2352 tracks to the drive as Mode 1 data (data form
  0x10, as cdrdao does for MODE1_RAW); without that, the CUE sheet entry used
  data form 0x00. If a drive rejects the
  SAO CUE sheet and cdrecord reports that it failed before writing the lead-in,
  the app retries the same operation once in `-raw96r` mode. For BINARY CUEs
  with a track shorter than four seconds, the app uses `-raw96r -shorttrack`
  from the start to keep later track positions aligned with the sheet. The
  bundled CDRtools backend carries `-shorttrack` through its CUE parser. A
  RAW96R dummy pass is never forced: CDRtools warns that most CD writers do not
  support dummy writes in raw mode. If selected, use sacrificial rewritable
  media; the app then makes one best-effort drive reset, asks for a fresh blank
  CD-R, and checks that the drive reports an empty disc before writing. Many
  SATA drives reject the reset, which is harmless; replacing the dummy disc is
  what matters. It also stops if the dummy output shows short-track padding.
- **Pregaps.** A track's TOC entry is its `INDEX 01`; `INDEX 00`..`INDEX 01` is its
  pregap. cdrecord misreads an `INDEX 00` stored at the head of a track's own file (it
  assumes the *previous* track's data contains the pregap) and moves the track start
  into the pregap: a real RAINBOW burn put Track 2 at LBA 375 instead of 600 and the
  PC-FX BIOS found silence where the boot sector must be. When a CUE does that, the
  app now stages one trimmed file per track starting at `INDEX 01` plus an explicit
  `PREGAP`, and logs the layout it will request. Pregap sectors are then generated by
  the drive; a PC-FX never reads them. cdrdao (single data family) is unchanged.
- **Check disc layout** (on by default). After the write, `cdrecord -toc` reads the real
  TOC and every track start, the lead-out and the data/audio flag are compared with the
  CUE. A mismatch is reported loudly and the disc is marked unusable. A CUE may carry
  `REM PCFX_EXPECT_TOC <start1> <start2> ... <lead-out>`; the app refuses a CUE whose
  INDEX entries disagree with it. `REM PCFX_DISC_ID 00|10|20` documents the disc ID the
  image was mastered for (00 = CD-ROM; 20 = CD-ROM XA makes the drive's default read
  mode XA and shifts a Mode 1 boot sector by 8 bytes, so PC-FX discs must be 00).
- `pce-disc-burner --check-cue image.cue [--stage DIR] [--readback raw]` prints the
  layout without a drive; `verify-burn.sh image.cue /dev/sr0` runs the TOC check and a
  raw sector comparison against a disc already burned.
- `Simulated` is off by default and runs only when checked. The app ejects the
  disc after the pass and asks before continuing. For short-track RAW96R CUEs,
  or when an SAO simulation falls back to RAW96R, the app warns that dummy mode
  may mark the medium complete, attempts one drive reset, asks for a fresh blank
  CD-R, and refuses to write unless a subsequent media-status check reports an
  empty disc. A rejected reset does not stop this flow.
- `Verify disc` is off by default. When enabled, `cdrdao read-cd --read-raw` reads the
  disc back as raw 2352-byte sectors (`readcd` cannot) and the app compares every
  sector from each track's `INDEX 01` onward with the image: any BINARY CUE, one file
  or many, including MODE2/2336 and mixed-mode layouts. Audio may come back in either
  byte order. Pregap sectors are not compared.

The upstream Cdrdao project provides a command-line program and internal
static archives, but no stable public library API. The app therefore builds
and invokes Cdrdao's executable, while using the separately vendored CDRtools
executables for CUE layouts Cdrdao rejects. Archive URLs, hashes, and license
notices are listed in `vendor/README.md`.
