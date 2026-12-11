# PCE / PC-FX Disc Burner

A native Qt 6 Linux desktop app for burning PC Engine / PC-FX CUE/BIN images
to CD-R, with the vendored Cdrdao and CDRtools backends built from source.

- `burning-gui/` — application sources, CMake build, AppImage packaging,
  verification and probe scripts. See [`burning-gui/README.md`](burning-gui/README.md)
  for the full writing behaviour, pregap handling and TOC checks.
- `vendor/` — the Cdrdao and CDRtools source archives, pinned by `SHA256SUMS`
  (see [`vendor/README.md`](vendor/README.md) for upstream links and licenses).

## Build

Requirements: Qt 6 Widgets (6.2+), CMake 3.21+, GNU make, a C/C++ toolchain,
bzip2/tar, and `patch`.

```sh
cmake -S burning-gui -B build/burning-gui -DCMAKE_BUILD_TYPE=Release
cmake --build build/burning-gui -j"$(nproc)"
./build/burning-gui/pce-disc-burner
```

Optional AppImage (x86_64; also needs `curl`, `readelf`, `mksquashfs`):

```sh
cmake -S burning-gui -B build/burning-gui -DCMAKE_BUILD_TYPE=Release -DPCE_BUILD_APPIMAGE=ON
cmake --build build/burning-gui --target pce-disc-burner-appimage
```

Drive access uses PolicyKit (`pkexec`) for elevated burns; install a PolicyKit
agent or grant the current user optical-drive permissions.

## Status

I've used this quite extensively to burn my discs for PC-FX quite extensively.
I did encounter a few errors at times so i can't guarantee its fully glitch-free !
Read `burning-gui/README.md` before the first burn.
