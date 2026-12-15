# HDR Calibration for Umbriel + Noctalia

Measures what an HDR monitor really shows and saves it as Umbriel's per-output
HDR luminance keys, so games and video tone-map to the panel instead of to the
EDID's guess.

| Test | Pattern | Saves |
| --- | --- | --- |
| Peak brightness | 10% window at 10000 nits; raise the inner square from 100 nits until it disappears | `hdr_max_luminance` |
| Black level | Black screen; raise a square from 0 until it just shows | `hdr_min_luminance` |

Black level matters mostly on LCDs. Their backlight leaks, so "black" is
around 0.02–0.1 nits, and a game that knows this can keep shadow detail
above it. On an OLED black is an unlit pixel at about 0 nits. Any value
there, measured or from the EDID, gives the same picture.

Full-screen brightness (`hdr_max_average_luminance`) has no test. A monitor's
power limiter, ABL on OLEDs, dims the whole frame evenly. A full-screen
pattern therefore only finds the same clip point as the peak test, not the
real full-screen brightness. The plugin leaves the key alone. Umbriel uses
the EDID value unless you set it by hand, for example from a light meter
reading.

## Parts

- `plugin/hdr-calibrate/native/`: C source of `umbriel-hdr-pattern`, a small
  Wayland client. The service runs `make -C native` when it starts, which
  builds it into `plugin/hdr-calibrate/bin/` the first time and again only
  when the source changes. The helper draws the pattern full-screen on one
  output as a layer-shell overlay, in 16-bit `XBGR16161616` tagged
  BT.2020/PQ through color-management-v1. On an HDR output Umbriel passes PQ
  through without tone mapping or scaling, so a pixel encoded at N nits
  reaches the monitor as N nits. `--edid <connector>` prints
  the monitor's own HDR static metadata as JSON. The on-screen texts come
  from the plugin's translations through `--title`, `--goal`, `--keys` and
  `--unit`; its bitmap font covers ASCII plus Å, Ä and Ö.
- `plugin/hdr-calibrate/`: the Noctalia plugin. Its service forces
  `hdr = "on"` for the test and sends the monitor's own EDID luminance as the
  HDR metadata, as runtime overrides. A monitor that tone-maps toward the
  metadata then has nothing to compress and clips at its real limit, whatever
  value was saved before. It runs the helper, restores every
  override, and writes the result to Umbriel's config file. The file is
  validated after the edit and put back if Umbriel rejects it; the previous
  version stays next to it as `config.toml.hdrcal.bak`. Translations:
  English and Swedish, in `translations/`.

## Install

Building the helper needs `make`, `cc`, `pkg-config`, `wayland-scanner`,
`wayland-protocols`, `wayland-client` and `libdisplay-info`. On Arch:
`pacman -S --needed base-devel wayland wayland-protocols libdisplay-info`.

```sh
noctalia msg plugins source add local-hdr path ~/Kod/noctalia-hdr-calibrate/plugin
noctalia msg plugins enable virtualboost/hdr-calibrate
```

Add the "HDR Calibration" widget to a bar, or open the panel with
`noctalia msg panel-toggle virtualboost/hdr-calibrate:panel`.

## Keys in a test

| Key | Brightness tests | Black level |
| --- | --- | --- |
| Up / Down | ±10 nits | ×1.25 / ÷1.25 |
| Left / Right | ±1 nit | ×1.05 / ÷1.05 |
| PgUp / PgDn | ±100 nits | ×2 / ÷2 |
| Enter | save | save |
| Esc | cancel | cancel |
| H | hide the text | hide the text |

## Notes

- A monitor mode can change the EDID values (the AW3225QF reports 993 nits in
  HDR Peak 1000 and 427 in True Black 400). Calibrate again after switching.
- If the square only fades and never disappears, the monitor is rolling off
  instead of clipping. Check its on-screen menu for an HDR tone-mapping option
  in that mode. The point where the square becomes indistinguishable is still
  the value to give games.
- Needs Umbriel with per-output `hdr_*_luminance` keys (the luminance override
  patch on the `patches` branch).

## About

I made this plugin with Claude, Anthropic's AI coding assistant, which wrote
the code and documentation with me. I tested it on my own monitors, and I am
responsible for it as its author.
