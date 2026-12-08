# Windows (DirectWrite) text rendering for Omarchy

Make text on Linux look like it does on Windows. A DirectWrite-compatible
TrueType engine (hinting, scan conversion, ClearType and grayscale filters)
replaces FreeType's glyph rendering, for desktop apps and for Chromium.

| Package | Affects | Result |
|---|---|---|
| `dwrite-text` | GTK3/GTK4/Pango, Qt (incl. the Omarchy bar), foot/fcft, anything that uses the system FreeType | Glyphs are hinted and filtered like DirectWrite. Layout, positions and blending stay the toolkit's own, so the result looks Windows-like but is not pixel-exact. |
| `chromium-dwrite` | Chromium (web pages and browser UI) | Glyph images come from the engine inside Skia, with Chrome-on-Windows gamma: text matches Chrome on Windows pixel for pixel. |
| `google-chrome-dwrite` | Google Chrome (the official binary) | The same changes as `chromium-dwrite`, patched into Google's binary in memory at startup. Re-applied automatically after every Chrome update. |

Chrome and Chromium render text with Skia's Fontations backend, which is compiled
into the binary, so the desktop shim never reaches them. Use `chromium-dwrite`
(build Chromium yourself) or `google-chrome-dwrite` (patch Google Chrome).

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
- GTK4 apps named in `DWFT_LCD_APPS` (comma list, default `nautilus`) get ClearType
  colours anyway. GTK4 hard-codes grayscale antialiasing, and its GPU renderers draw
  glyphs as alpha masks, so for those processes the shim sets `GSK_RENDERER=cairo`
  (software rendering; this overrides a session value such as Omarchy's NVIDIA
  `GSK_RENDERER=gl`) and turns cairo's GRAY font option into SUBPIXEL/RGB.
  `DWFT_LCD_APPS=` turns this off.
- `DWFT_LCD_ROUND` (default `1`): those apps also lay text out on whole pixels (hinted
  advances, rounded glyph positions), the way ClearType text is spaced on Windows.
  `DWFT_LCD_ROUND=0` keeps GTK4's fractional layout, which cairo snaps per glyph to
  quarter pixels, so the letter spacing looks uneven.
- Variable fonts fall back to FreeType, and that includes GTK's default UI font,
  Adwaita Sans. To get the engine in an app, give it a static TrueType font. For
  Nautilus, add to `~/.config/gtk-4.0/gtk.css`:
  `window.nautilus-window { font-family: "Segoe UI"; }`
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

## google-chrome-dwrite (Google Chrome)

Patches the official Google Chrome (`google-chrome`, `-beta` or `-unstable` from the
AUR). Nothing to compile from Chromium; it takes a few seconds.

```sh
cd google-chrome-dwrite && makepkg -si      # build, install, and patch Chrome
google-chrome-dwrite status                 # what is applied
sudo google-chrome-dwrite patch             # re-apply by hand (normally automatic)
sudo google-chrome-dwrite unpatch           # back to stock (also done on package removal)
CHROME_DWRITE=0 google-chrome-stable        # stock rendering for one run
```

After every Chrome install or upgrade, a pacman hook runs `google-chrome-dwrite patch`.
Restart Chrome to apply it.

How it works:

- `chrome-dwrite-locate` finds the hook points in the new `chrome` binary, which is
  stripped. It looks for strings that survive rebuilds, then for the vtables and code
  that use them. It also checks that Skia's struct layout is still the one the hooks
  expect. The result is saved in `/var/lib/google-chrome-dwrite/<build-id>.conf`.
- Chrome's launcher script (`/opt/google/chrome/google-chrome`) gets one line that
  preloads `libchrome-dwrite.so`. At startup the library applies the hooks for the
  running build, all in memory; the `chrome` binary on disk is never modified.
  A build without a `.conf` file runs stock.
- The hooks: `SkFontationsScalerContext` `generateMetrics` and `generateImage` get
  their images from the engine, with Chrome-on-Windows gamma. `generatePath` gives
  synthetic bold (a bold style on a font with no bold face) DirectWrite's unhinted
  outline, rebuilt from the font by `fakebold.c`. `onFilterRec` keeps
  the gray-from-ClearType flag. Blink's Linux-only 1px ascent/descent borrow is
  skipped. `IncludeFontScaleInDeviceScale` is treated as false, as in
  `chromium-dwrite-scale.patch`: the desktop text size (`omarchy` font size,
  GTK `text-scaling-factor`) enlarges Chrome's UI fonts but no longer zooms pages.
  Google's build has this check compiled inline (a vtable-pointer compare), so
  those two branches are rewritten. The vtables are patched in place, so Chrome's
  CFI checks still pass.

Verified on Chrome 158.0.8127.107. A synthetic-bold glyph whose DirectWrite outline has more points than
Chrome's hinted one stays stock (none seen so far).

### Windows user agent (optional)

Some sites serve Linux browsers different pages from Windows ones. Facebook, for
example, asks Linux for `Helvetica, Arial` where Windows gets Segoe UI. With
`--windows-user-agent` in `~/.config/chrome-flags.conf` or `~/.config/chromium-flags.conf`,
the browser presents itself as Chrome on Windows 11 x64, with its real version:

- chromium-dwrite (`chromium-dwrite-ua.patch`): the user agent string, the client hints
  (`Sec-CH-UA-Platform: "Windows"`, platform version, architecture) and
  `navigator.platform` (`Win32`).
- Google Chrome (launcher line added by `google-chrome-dwrite patch`): the user agent
  string, plus two code patches that `libchrome-dwrite.so` applies only when Chrome runs
  with a Windows user agent: the client hints platform (`Sec-CH-UA-Platform: "Windows"`,
  `navigator.userAgentData.platform`) and `navigator.platform` (`Win32`, also in
  workers). Chrome sends only the low-entropy client hints with a custom user agent, so
  platform version and architecture are empty rather than Windows values.

Remove the line to go back to the normal Linux user agent.

If a Chrome update changes too much, `patch` says the hook points were not found.
That Chrome then runs stock until google-chrome-dwrite is updated. Chrome started
without its launcher (e.g. `/opt/google/chrome/chrome` directly) is also stock.

## Layout

| Path | What |
|---|---|
| `engine/` | The rendering engine (plain C): `ttinterp.c` TrueType interpreter, `ttengine.c` scaling and grid fitting, `ttscan.c` scan converter, `dwglyph.c` sampling grids and filters |
| `dwrite-text/` | FreeType preload shim, `dwrite-text` control script, Arch package |
| `chromium-dwrite/` | Chromium patches and Arch package |
| `google-chrome-dwrite/` | Google Chrome: hook-point locator, in-memory patch library, `google-chrome-dwrite` command, pacman hook, Arch package |

## License

MIT, see [LICENSE](LICENSE). The Chromium PKGBUILD and the Arch/Chromium patches
in `chromium-dwrite/` keep their original licenses (BSD-3-Clause).
