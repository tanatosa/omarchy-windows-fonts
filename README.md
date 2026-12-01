# Windows (DirectWrite) text rendering for Omarchy

Make text on Linux look like it does on Windows. A DirectWrite-compatible
TrueType engine (hinting, scan conversion, ClearType and grayscale filters)
replaces FreeType's glyph rendering, for desktop apps and for Chromium.

| Package | Affects | Result |
|---|---|---|
| `dwrite-text` | GTK3/GTK4/Pango, Qt (incl. the Omarchy bar), foot/fcft, anything that uses the system FreeType | Glyphs are hinted and filtered like DirectWrite. Layout, positions and blending stay the toolkit's own, so the result looks Windows-like but is not pixel-exact. |
| `chromium-dwrite` | Chromium (web pages and browser UI) | Glyph images come from the engine inside Skia, with Chrome-on-Windows gamma: text matches Chrome on Windows pixel for pixel. |

Google Chrome and stock Chromium can't be changed from outside: they render text
with Skia's Fontations backend compiled into the binary, so the desktop shim never
reaches them. Use `chromium-dwrite` instead.

You need the Windows fonts themselves (Segoe UI, Arial, ...) installed for the
Windows look; the engine renders whatever TrueType fonts your apps request.

## dwrite-text (desktop apps)

```sh
cd dwrite-text && makepkg -si               # build and install
dwrite-text on                              # enable (new apps now, all apps after re-login)
dwrite-text status
dwrite-text run gnome-text-editor           # try one app without enabling
dwrite-text off                             # disable
sudo pacman -R dwrite-text                  # uninstall (turn it off first)
```

"DWrite Text Toggle" in the app launcher runs `dwrite-text toggle`.

How it works: `libdwft.so` is preloaded and interposes `FT_Load_Glyph` /
`FT_Render_Glyph`. For TrueType glyphs in gray or horizontal-LCD mode the bitmap
comes from the engine. Everything else falls through to FreeType unchanged: CFF and
variable fonts, color glyphs, rotated or emboldened outlines, and mono mode.
`dwrite-text on` writes `~/.config/uwsm/env.d/50-dwrite-text`, which uwsm reads at
login, and sets `LD_PRELOAD` in the systemd user environment, which `uwsm-app`
launches inherit.

- Hyprland, hyprlock and hypridle are never touched (`DWFT_EXCLUDE`).
- `DWFT_DISABLE=1` turns the shim off for one process.
- `DWFT_DEBUG=1` prints a decision summary when the process exits.
- Colour fringes need `rgba=rgb` in fontconfig. GTK4 and most terminals render
  grayscale on Wayland and get the DirectWrite grayscale filter instead.
- If a desktop session breaks, run `rm ~/.config/uwsm/env.d/50-dwrite-text` from a
  TTY and log in again.

## chromium-dwrite (browser)

Builds Arch's Chromium with the engine patched into Skia. This takes about 4-8 hours
and about 100 GB of disk.

```sh
# Omarchy's package mirror has no rustc-dev, so Rust comes from rustup:
sudo pacman -S --needed rustup
rustup toolchain install 1.100.0 --profile minimal --component rustc-dev,rust-src,llvm-tools,rustfmt
rustup default 1.100.0
sudo pacman -S --needed --asdeps esbuild gn go gperf jre-openjdk-headless lld ninja \
     rust-bindgen typescript vulkan-headers simdutf
cd chromium-dwrite && makepkg
sudo pacman -U chromium-dwrite-*.pkg.tar.zst    # replaces chromium
sudo pacman -S chromium                          # back to stock
```

`CHROMIUM_DWRITE=0 chromium` gives stock rendering for one run.

No Google API key is bundled, so features that need one (e.g. geolocation, some
Google services) are off. To enable them, get your own key
(<https://www.chromium.org/developers/how-tos/api-keys>) and build with
`GOOGLE_API_KEY=... makepkg`.

- `chromium-dwrite-skia.patch`: the engine in Skia's FreeType and Fontations scaler contexts.
- `chromium-dwrite-gn.patch`: the `dwrite_engine` source set.
- `chromium-dwrite-blink.patch`: Windows ascent/descent rounding.
- `chromium-dwrite-scale.patch`: the desktop text size (`omarchy-display-text-size`,
  GTK `text-scaling-factor`) enlarges Chromium's UI fonts only, as on Windows,
  instead of being folded into the page's device pixel ratio.

The PKGBUILD is Arch's `chromium` PKGBUILD with every change marked `chromium-dwrite`.

## Layout

| Path | What |
|---|---|
| `engine/` | The rendering engine (plain C): `ttinterp.c` TrueType interpreter, `ttengine.c` scaling and grid fitting, `ttscan.c` scan converter, `dwglyph.c` sampling grids and filters |
| `dwrite-text/` | FreeType preload shim, `dwrite-text` control script, Arch package |
| `chromium-dwrite/` | Chromium patches and Arch package |

## License

MIT, see [LICENSE](LICENSE). The Chromium PKGBUILD and the Arch/Chromium patches
in `chromium-dwrite/` keep their original licenses (BSD-3-Clause).
