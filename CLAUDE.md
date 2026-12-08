# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## What this is

A DirectWrite-compatible TrueType rasteriser (hinting interpreter, scan converter, ClearType/grayscale filters) in plain C (`engine/`), delivered to Omarchy (Arch + Hyprland) through three Arch packages that all compile the same engine sources:

| Package | Delivery |
|---|---|
| `dwrite-text/` | `libdwft.so`, an `LD_PRELOAD` shim interposing FreeType's `FT_Load_Glyph` / `FT_Render_Glyph` for desktop apps. Approximate (toolkit layout/blending unchanged). |
| `chromium-dwrite/` | Arch's `chromium` PKGBUILD plus patches that put the engine inside Skia. Pixel-exact with Chrome on Windows. |
| `google-chrome-dwrite/` | Same behaviour as `chromium-dwrite`, applied to Google's stripped `chrome` binary in memory at startup. |

There is no test suite in the repo.

## Build

```sh
make -C dwrite-text                 # -> libdwft.so
make -C google-chrome-dwrite        # -> libchrome-dwrite.so, chrome-dwrite-locate
cd dwrite-text && makepkg -si       # package + install (same for google-chrome-dwrite)
cd chromium-dwrite && makepkg       # full Chromium build: 4-8 h, ~100 GB; Rust from rustup (see README)
```

The local PKGBUILDs (`dwrite-text`, `google-chrome-dwrite`) have no download sources: `prepare()` copies files from the repo (`$startdir/..`) into `src/`. **When adding a source file, add it to both the Makefile and the `cp` list in the PKGBUILD's `prepare()`**, and bump `pkgrel`. `chromium-dwrite`'s PKGBUILD copies `engine/*.{c,h,inc}` into `third_party/skia/src/ports/dwrite_engine` and applies the `chromium-dwrite-*.patch` files; `ninja -C out/Release skia` runs first to fail fast on Skia patch breakage.

Runtime switches useful when debugging:
- desktop shim: `dwrite-text run <app>`, `DWFT_DEBUG=1` (decision summary at exit), `DWFT_DISABLE=1`, `DWFT_EXCLUDE`, `DWFT_LCD_APPS` (GTK4 apps forced to the cairo renderer with ClearType colours; default `nautilus`), `DWFT_LCD_ROUND=0` (keep GTK4's fractional layout in those apps)
- Chrome hook: `CHROME_DWRITE=0`, `CHROME_DWRITE_DEBUG=1`, `CHROME_DWRITE_CONF_DIR=<dir>` (alternate `.conf` dir)
- Chromium build: `CHROMIUM_DWRITE=0`
- Locator by hand: `google-chrome-dwrite/chrome-dwrite-locate /opt/google/chrome/chrome` prints the `.conf`

## Architecture

**Engine layering** (`engine/`): `ttinterp.c` (TrueType bytecode interpreter) ← `ttengine.c` (builds DWrite's interpreter state from the font, scales, grid-fits; outputs the hinted outline overscaled in 26.6) ← `ttscan.c` (DWrite's scan converter; `.inc` files are included variants) ← `dwglyph.c` (public API `dwg_font_open` / `dwg_render`: picks the rendering mode from the font's `gasp` table the way Skia does, sets oversampling 6x5 / 6x1 / 4x4 / 8x1, applies DWrite's filters, handles subpixel offset). Consumers only use `dwglyph.h`. It returns nonzero for glyphs it can't do; every consumer must then fall back to the stock rasteriser. The engine is shared byte-for-byte by all three packages, so a change there affects the desktop shim, the Chromium build and the Chrome hook.

Compile flags matter for exactness: `-fwrapv` everywhere, and `-ffp-contract=off` for the Chrome hook (no FMA), to match Windows' output.

**Google Chrome patching** has two halves:
1. `locate.c` (`chrome-dwrite-locate`) runs as root from a pacman hook after each Chrome install/upgrade. It scans the stripped ELF for anchors that survive rebuilds (`SK_ABORT("Bad format")` string, the `'VDMX'` lookup, a GTK log string), walks to the vtables and code that use them, checks Skia's struct layout, and writes `/var/lib/google-chrome-dwrite/<build-id>.conf`. On any mismatch it exits nonzero so nothing is hooked blind.
2. `hook.c` (`libchrome-dwrite.so`) is preloaded by one line that `google-chrome-dwrite patch` adds to `/opt/google/chrome/google-chrome`. At load it reads the `.conf` for the running build ID and patches vtable slots in place (`SkFontationsScalerContext` generateMetrics/Image/Path, `SkTypeface_Fontations::onFilterRec`), plus code bytes for Blink's ascent/descent borrow, GTK `IncludeFontScaleInDeviceScale`, and (only when the process's `--user-agent` names Windows NT) the Linux platform strings in the client hints and `navigator.platform`. The vtable slots are patched, not the objects' vtable pointers, so CFI checks still pass. `fakebold.c` rebuilds DirectWrite's unhinted outline for synthetic bold.

Skia struct offsets are hardcoded for Chrome/Skia 158 in both `hook.c` and `locate.c`; a new Chrome major version may need both updated together.

**Chromium patches**: each `chromium-dwrite-*.patch` here is the source-level counterpart of a hook in `hook.c` (skia ↔ scaler context hooks, blink ↔ ascent/descent, scale ↔ IncludeFontScaleInDeviceScale, ua ↔ `--windows-user-agent` launcher line plus the `ua-*` code patches, applied only with a Windows `--user-agent`). Keep the two in sync when changing behaviour. The other patches and most of the PKGBUILD are Arch's upstream `chromium` packaging; every local change in the PKGBUILD is marked with a `chromium-dwrite` comment, so rebasing onto a new Arch PKGBUILD means carrying over those marked hunks.
