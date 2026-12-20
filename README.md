<p align="center">
  <img src="tved-banner.svg" alt="tved — terminal video editor" width="100%">
</p>

<p align="center">
  <strong>A tiny text-driven video editor that reads VEGAS Pro projects and renders them with ffmpeg.</strong>
</p>

<p align="center">
  <a href="https://tansecret115-dot.github.io/manjaros-tved/"><strong>Website</strong></a>
  ·
  <a href="https://github.com/tansecret115-dot/manjaros-tved">GitHub</a>
  ·
  <a href="https://tansecret115-dot.github.io/manjaros-tved/tved.c">Download tved.c</a>
</p>

---

`tved` is a single-file C video editor. A project is just a text file: one line for each clip, effect, generator, and setting. That makes timelines easy to generate, diff, edit in a terminal, or keep in version control.

It also includes a VEGAS-style TUI with a live preview, timeline, clip trimming, effects, media replacement, pitch control, reverse playback, and rendering.

## Features

- **Plain-text projects** — readable, scriptable, and easy to edit by hand.
- **VEGAS `.veg` import** — tracks, clips, Pan/Crop, Track Motion 2D shadows, text placement, fades, speed, reverse, pitch, solid/text/noise/color-gradient generators, light flares, and effect chains.
- **VEGAS effects** — Color Curves, Levels, HSL, Color Corrector, Chroma Keyer, Gradient Map, blurs, Threshold, Cookie Cutter, Spherize, Pinch/Punch, Mirror, Deform, Convolution, Unsharp Mask, Pixelate, Radial Pixelate, Add Noise, Line Sync, Min and Max, Layer Dimensionality, Defocus, AutoLooks (approximate), TV Simulator, Film Effects, News Print, Light Rays, Border, Bump Map, Lens Flare, Crop, Timecode, and more.
- **NewBlue effects** — AE Ghost, AE Line Drawing, Colored Pencil, LE Glow Pro, ME Wiggle, V4 Fish Eye, AE DuoChrome, and STRipple (Sapphire `S_WarpWaves` uses the same ripple).
- **Exact VEGAS warps** — Pinch/Punch, Spherize, Swirl, Wave, and the Sapphire/NewBlue radial ripple use the original ffmpeg `geq` formulas, including subpixel sampling and the plug-in coordinate conventions. Pinch/Punch, Spherize, and Swirl follow VEGAS Scaling semantics (1.0 reaches the frame edge, 0.5 is half frame). Wave also takes per-axis speed, frequency, amplitude, and phase, with optional separate passes and no-pixel-clipping. These are CPU-heavy; preview short sections while tuning them.
- **SandBox-measured effects** — TV Simulator, Newsprint, Film Effects, Deform, Gradient Map, Unsharp Mask, Cookie Cutter, Bump Map, Border, Lens Flare, the warps above, and the VEGAS color effects (HSL, Black and White, Brightness and Contrast, Levels, Color Corrector, Color Corrector Secondary including Chrominance, limits, masks and Alpha, LAB Adjust, Color Balance, Saturation Adjust, and White Balance's matrix; Equalize Histogram is not applied) use SandBox's measured VEGAS arithmetic. Threshold follows VEGAS's 16–235 video levels for legacy `.veg` imports. Cookie Cutter covers all 14 OFX shapes and both Keep/Cut methods; TV Simulator covers roll, tearing, aperture grill, interlace, scan band, phosphor glow, and static; Newsprint covers the halftone grid and color/monochrome/offset inks; Film Effects reads grain, tint, color, and grayscale from legacy records and uses VEGAS's per-pixel grain. Legacy Film Effects particle blocks whose order/units are not established are kept out of the render, while the manual `film:0..7` preset looks remain. Light Rays keeps its faster approximation.
- **Keyframed effect import** — `--enable-extra-keyframes` samples almost every animated OFX effect parameter, including Pan/Crop and track effects, into short interpolated segments.
- **Third-party import approximations** — NewBlue, Sapphire, Boris FX, Red Giant, and HitFilm plugins map to the closest native tved effect instead of being dropped.
- **3D Shadow** — a floor-level shadow/extrusion card for layered roomscan-style panels.
- **Audio effects** — vibrato, tremolo, echo, reverb, chorus, flanger, phaser, bitcrush, EQ, filters, fades, multi-voice pitch mixing, and optional Windows VST2/VST3 bridging through Wine.
- **Terminal timeline editor** — VEGAS-like layout, live preview, mouse and keyboard editing.
- **Fast ffmpeg rendering** — chunked, optionally parallel, with hardware encoder support.
- **Single C file** — no build system, no runtime dependencies beyond ffmpeg/ffprobe.

## Requirements

- A C compiler and `libm`
- `ffmpeg` and `ffprobe` in `PATH`
- For MP4 output: an ffmpeg build with `libx264` and AAC
- ffmpeg's `rubberband` filter for high-quality and keyframed pitch shifting
- Optional: the external `multipitch` tool for `multipitch=` audio clips
- Optional: Wine plus the bundled `vsthost32.exe` / `vsthost64.exe` / `vst3host64.exe` for VST processing
- A terminal with Unicode support for the TUI

## Build

```sh
cc -O2 -Wall -Wextra -o tved tved.c -lm
```

Optional VST bridge hosts (they are already included in this repository; rebuild them with MinGW after changing the host sources):

```sh
i686-w64-mingw32-gcc -O2 -o vsthost32.exe vsthost.c -lole32 -loleaut32 -luuid
x86_64-w64-mingw32-gcc -O2 -o vsthost64.exe vsthost.c -lole32 -loleaut32 -luuid
```

`vst3host64.exe` is built from `vst3host.cpp` and the Steinberg VST3 SDK. On Arch, install `vst3sdk` and `mingw-w64-gcc`, then run `./build-vst3host.sh`. Set `VST3SDK=/path/to/vst3sdk` if the SDK is somewhere else.

## Install

```sh
# install for your user (~/.local/bin)
curl -fsSL https://tansecret115-dot.github.io/manjaros-tved/install.sh | bash

# or install system-wide (/usr/local/bin)
curl -fsSL https://tansecret115-dot.github.io/manjaros-tved/install.sh | bash -s -- --system
```

The installer detects Arch, Debian/Ubuntu, Fedora/RHEL, openSUSE, Alpine, Void, and Solus systems and installs any missing compiler, `curl`, `ffmpeg`, or `ffprobe` packages with sudo. Use `--no-deps` to skip that. It also adds `tved-update`, which downloads the latest source and recompiles it in place:

```sh
tved-update
```

## Quick start

```sh
./tved new demo.tved
./tved edit demo.tved
```

Render from the TUI with `R`, or directly:

```sh
./tved render demo.tved -o demo.mp4
```

Import a VEGAS project:

```sh
./tved import "project.veg" --media-dir /path/to/media -o project.tved
```

Or open the `.veg` directly in the editor:

```sh
./tved edit "project.veg" --all-media sample.mp4
```

## Project format

```text
size 1280x720
fps 30
rate 44100
pitch resample
length 6

media clip clip.mp4

video 1 0 4 clip in=1.5
audio 1 0 4 clip vol=0.8

text  2 0.5 3 "hello" size=64 color=yellow
color 3 1   0.5 #ffffff opacity=0.35 blend=addition
```

Each video/audio line has a track, start time, length, and media name. Extra options control the in-point, speed, reverse playback, pitch, volume, placement, fades, and effects. Audio keyframes can be written with `volkey=T,V;T,V` and `pitchkey=T,S;T,S`; volume is frame-smooth and pitch is lerped every 20 ms through ffmpeg rubberband.

For multi-voice pitch mixing, add semitones to an audio or `av` clip. It needs `--enable-multipitch` and the external `multipitch` executable:

```text
audio 2 0 4 clip multipitch=-12,0,12
```

```sh
./tved render project.tved -o out.mp4 --enable-multipitch
```

tved looks for `multipitch` next to its own executable, in `PATH`, in common install locations, and at `~/IronVideo/editor/multipitch`. If it is not found, tved downloads it into `~/.cache/tved/multipitch`; if that download fails, rendering stops with an error. Override the search with `TVED_MULTIPITCH=/path/to/multipitch`. The source audio is preprocessed once per source/voice list, so a long source can take a while.

### VST bridge

Windows VST2 and VST3 effects can be used when the matching plugin is supplied explicitly:

```sh
./tved render project.veg --all-media clip.mp4 -o out.mp4 \
  --vst-plugin "/mnt/OS/Program Files (x86)/VstPlugins/CMT_Bitcrusher_2/CMT_Bitcrusher_2.dll"

./tved render project.tved -o out.mp4 \
  --modern-vst-plugin "/mnt/OS/Program Files (x86)/VstPlugins/64 bit/ElastiquePitchV2.vst3"

./tved import project.veg --vst-plugin plugin.dll -o project.tved
```

`--modern-vst-plugin` accepts a `.vst3` bundle or the module binary inside it. For a bundle, tved resolves `Contents/x86_64-win/*.vst3` automatically. 32-bit VST3 modules are not supported yet.

`--multiple-vsts` scans the current directory when it has no value, or a comma-separated list of directories:

```sh
./tved render project.tved -o out.mp4 --multiple-vsts
./tved render project.tved -o out.mp4 --multiple-vsts "/path/one,/path/two"
```

Matching rules:

- Plugin and effect names are normalized, case-insensitive, and punctuation-insensitive.
- `IL Vocodex` also matches `IL Vocodex (demo)` / `IL Vocodex (Old Version)`.
- `OrangeVocoder`, `Orange Vocoder`, and VEGAS's registered name `Effect` are treated as the same plugin family.
- Partial matches such as `Frequency Shifter` ↔ `Full Bucket Frequency Shifter` are accepted.
- If a project effect has no matching plugin, it is skipped and rendering continues.
- If no VST arguments are supplied, all VST effects are ignored.
- If a plugin produces an all-silent output, the dry audio is kept and that effect is skipped; a broken plugin cannot silence a clip.

VST effects are read from the audio plug-in chains of `.veg` files and preserved as `vstfx="Name"` options in the generated `.tved` file. Existing speed, pitch, multipitch, volume, and native audio effects still apply afterward.

Saved VST2 preset state from `.veg` files is decoded and preserved in generated `.tved` files:

- `vstpreset="Name"` — saved preset/program name.
- `vstset="0=0.5;1=1.0;..."` — saved parameter values (`FxCk`/`.fxp` program presets).
- `vstchunk="<base64>"` — saved plugin program chunk (`FPCh`/`.fxp` chunks).

The same `CcnK` + `FPCh`/`FxCk` layout is used by standard VST2 `.fxp` presets, so project presets and external `.fxp` files decode with the same rules. IL Vocodex needs its modulator input enabled to produce sound; tved appends the compatibility setting after the saved state, so the clip self-vocodes when the project sidechain is unavailable. VST3 saved state is not decoded yet; VST3 plugins currently use their default preset.

### Standalone Linux program backends

The standalone effect programs are used when they are present. tved looks for these names next to its own executable, in `~/IronVideo/editor`, and in `TVED_PROGRAMS` (colon/comma-separated directories):

- `ov` — Orange Vocoder
- `vocodex` — IL Vocodex
- `4orm` — 4ormulator
- `grumble` — tb_grumblebum
- `vocoder` — generic vocoder fallback

Any `--vst-plugin`, `--modern-vst-plugin`, or `--multiple-vsts` argument enables the bridge; matching native programs are preferred, and the Wine VST is used as a fallback. You can also pass a program directly:

```sh
./tved render project.tved -o out.mp4 --vst-plugin /home/beebo/IronVideo/editor/ov
./tved render project.tved -o out.mp4 --multiple-vsts /home/beebo/IronVideo/editor
```

Saved preset names are passed to `ov` and `vocodex`; `4orm` uses `-e N` from the saved `Init N` name, and `grumble` uses its `init` preset. The native programs are static Linux executables, so they do not need Wine.

Other programs found in the editor folder:

- `elastique` / `elastique36` — native Elastique pitch shifter; VST3 Elastique still uses the VST3 host because the saved VST3 pitch state is not decoded.
- `mp` — a duplicate copy of `4orm`.
- `p1280f9484v` / `p1280fe520v` — video-effect programs, not VST audio effects.
- `multipitch` — already supported by `--enable-multipitch`.

If no VST argument is supplied, neither VST nor native program processing is enabled.

**Current limits:** VST2 and VST3 hosting use the included Windows host executables under Wine. VST3 support is 64-bit only. VST3 saved presets are not decoded yet. VST failures and silent outputs are logged, and the render continues with the dry audio. Native program availability depends on the programs being installed next to tved or in `TVED_PROGRAMS`.

```text
video 2 0 3 clip in=2 x=880 y=40 w=360 h=202 opacity=0.9
video 2 3 2 clip in=6 reverse=1 win=640,360,640,360 win2=640,360,2560,1440
video 3 5 1 clip in=8 fx="mirror:1" fx="curves:..."
```

`win` is Pan/Crop in the source's own pixels: centre X, centre Y, width, height. `win2` animates to a second window over `wint` seconds.

### Effects

Short effects can be written directly:

```text
video 1 0 4 clip hue=180 sat=2 swirl=180,1.5 invert=1
video 2 0 4 clip fx="tv:1" fx="vignette:0.6,0.5,0.5,0.5,0.5"
video 3 0 4 clip fx="levels:0,0,1,0,1,2"
video 4 0 4 clip fx="chromakey:0.16,0.956,0.094,0,1,0"
video 5 0 4 clip fx="aeghost:0.85,0.035,1,1,1" fx="wiggle:20,1,0.5"
video 6 0 4 clip fx="fisheye:0.545,0.5,0.5" fx="duochrome:0.5,0,0.5,0,1,0,0.66"
video 7 0 4 clip fx="3dshadow:0.84,2,3,1,5,0.5,0.6"
video 8 0 4 clip fx="addnoise:0.35,1,0,1"
```

The generic form is:

```text
fx="NAME:numbers"
```

Effects run in the order written. Effects imported from VEGAS are written the same way, so a project is portable and editable after import.

Color effects added for VEGAS compatibility: `bricon:BRIGHT,CONTRAST[,CENTER]`, `lab:LIGHTNESS,A,B,INVERT,DESAT`, `vcc:LOW_U,LOW_V,MID_U,MID_V,HIGH_U,HIGH_V,SAT,POWER,GAIN,OFFSET`, `seccc:` with 23 measured values (the 11-value legacy order `ROT,SAT,GAMMA,GAIN,OFFSET,LO,HI,SMOOTH,HUEC,HUEW,HUES` still works), `vbal:R,G,B,TYPE` (TYPE 0 highlights, 1 midtones, 2 shadow; moves after Preserve luminosity), `vsat:AMOUNT,CENTER,HALFSPREAD,LOW,HIGH`, and `threshold:T[,LEGACY]` (`LEGACY=1` compares in 16–235 video levels; `.veg` imports older than VEGAS Pro 18 set it automatically).

Named Deform presets can be used directly:

```text
fx="deform:divided"
fx="deform:multiplied"
fx="deform:curve-top"
fx="deform:shear-horizontally"
```

A project-wide video output effect can be added after compositing:

```text
outputfx "vignette:..."
```

Run `./tved help` for the full effect list and parameter layouts.

## Commands

| Command | Purpose |
| --- | --- |
| `tved new PROJECT` | Write an example project. |
| `tved check PROJECT` | Validate and list clips with their numbers. |
| `tved timeline PROJECT [WIDTH]` | Draw the timeline as text. |
| `tved frame PROJECT TIME OUT.png` | Render one frame. |
| `tved render PROJECT -o OUT.mp4` | Render the project. |
| `tved exportsh PROJECT [-o SCRIPT.sh]` | Write a standalone shell script with the ffmpeg commands. |
| `tved edit PROJECT` | Open the terminal timeline editor. |
| `tved import X.veg\|X.vf -o X.tved` | Convert a VEGAS project. |
| `tved veginfo X.veg\|X.vf` | Inspect a VEGAS project's tracks, sources, and effects. |
| `tved relink PROJECT [-o OUT] [--search DIR]` | Find missing media by filename and rewrite paths. |
| `tved pack PROJECT -o DIR [--search DIR]` | Copy media and write a portable project folder. |

`PROJECT` can also be a `.veg` or `.vf` file for `render`, `check`, `frame`, `timeline`, and `exportsh`; it is imported on the fly.

`relink` searches the project folder, `$HOME`, mounted drives, and any `--search` folders by filename. `pack` relinks, copies every media file into `DIR/media/`, and writes a project beside it that uses relative paths.

## TUI keys

| Key | Action |
| --- | --- |
| `Space` | Play / pause |
| `J` / `K` / `L` | Reverse / stop / play |
| `←` / `→` | Scrub one frame |
| `Shift ←` / `Shift →` | Move the selected clip |
| `↑` / `↓` | Choose track |
| `Tab` / `Shift-Tab` | Next / previous clip |
| `[` / `]` | Trim in / out to the playhead |
| `S` | Split the selected clip at the playhead |
| `M` | Replace the selected clip's media |
| `F` / `X` | Add an effect / remove the last effect |
| `P` | Set audio pitch in semitones |
| `Del` | Delete the selected clip |
| `+` / `-` | Zoom timeline |
| `0` | Fit the project |
| `Home` / `End` | Go to start / end |
| `W` | Save |
| `R` | Render to MP4 / MOV / MKV |
| `Ctrl-Z` | Undo |
| `Q` | Quit |

Mouse: click the timeline to seek/select, drag clips, and use the wheel to zoom. Edits are written back to the text project, preserving comments and effect chains.

## Importing VEGAS projects

VEGAS projects usually contain Windows paths. Point tved at your media with one of these:

```sh
tved import project.veg --media-dir /media/clips -o project.tved
tved import project.veg --all-media sample.mp4 -o project.tved
tved import project.veg --media "Source Name=file.mp4" -o project.tved
tved import project.veg -m1 first-video.mp4 -a1 first-audio.wav -o project.tved
```

`.vf` files use the same Wave64 container and are accepted anywhere a `.veg` is accepted.

Useful import options:

- `--size WxH`, `--fps N`, `--ar HZ` — override project settings
- `--limit SEC` — import only the first part of the timeline
- `--src-offset SEC` — shift source in-points
- `--skip-audio NAME` — leave out one source's audio
- `--fx-report FILE` — write a detailed Markdown report of suppressed/no-op and unsupported effects, with track, time, preset, plugin, and reason
- `--musicoverride FILE` — required (no default); use this music file instead of the project's music/audio-only sources
- `--no-speed`, `--no-cutoff`, `--no-pancrop`, `--no-track-shadow`, `--no-generators`, `--no-fx`, `--no-video`
- `--enable-extra-keyframes` — split imported animated OFX effects into short interpolated segments (linear/Gaussian blur, HSL, spherize, radial blur, invert, brightness/contrast, black & white)
- `--last-in-front`, `--blend TRACK=MODE`, `--font FILE`, `--time-unit N`

During import, tved reports which effects were copied. Effects it cannot reproduce are listed instead of being silently dropped. Track Motion 2D shadows are imported automatically; use `--no-track-shadow` to ignore them.

## Rendering

```sh
./tved render project.tved -o out.mp4
./tved render project.veg --all-media clip.mp4 -o out.mp4 --size 1280x720
./tved render project.tved -o preview.mp4 --preview
```

Common options:

- `--from T --to T` — render a time range
- `--size WxH` — output size; positions scale with it
- `--preset NAME` — x264/x265 speed preset
- `--crf N` — quality (lower is better; default 18)
- `-c:v CODEC` — video encoder
- `--vb RATE`, `--ab RATE` — bitrates for encoders without CRF
- `--chunk SEC`, `-j N` — chunk length and parallel jobs
- `--seek` — per-clip input seeking for media from all over a long file
- `--music FILE` — replace all MP3/WAV music media with one file
- `--enable-multipitch` — allow `multipitch=` audio clips
- `--vst-plugin FILE` — bridge one Windows VST2 DLL
- `--modern-vst-plugin FILE` — bridge one 64-bit VST3 bundle/file
- `--multiple-vsts [DIRS]` — scan current dir or comma-separated dirs for VSTs
- `--no-audio`, `--keep`, `--print`

## Exporting a standalone shell script

`exportsh` writes a POSIX shell script containing the raw ffmpeg commands and filter graphs tved would use. The script does not call tved; it only needs `ffmpeg` (and `base64`, or `openssl` as a fallback, for embedded LUTs and warp maps).

```sh
./tved exportsh project.tved -o project.sh --video project.mp4
./tved exportsh project.veg --all-media clip.mp4 -o project.sh --size 1280x720
./project.sh
```

- `-o FILE` / `--script FILE` — script path; default is `PROJECT.sh`
- `--video FILE` — video path written inside the script; default is `PROJECT.mp4`
- `-o -` or `--print` — print the script instead of writing it
- `FFMPEG=... ./project.sh` — use a different ffmpeg binary
- `TVED_KEEP=1 ./project.sh` — keep the temporary filter/part directory

Everything except the source media is embedded in the script. Multipitch audio is preprocessed and embedded too, so the exported script does not need the `multipitch` tool. Use `--from`, `--to`, `--size`, `--chunk`, and the other render options as usual.

## How it works

1. A text project is parsed into tracks and clips.
2. Each clip is decoded, trimmed, fitted to its rectangle, and transformed by Pan/Crop.
3. Colour effects are baked into 3D LUTs; Pinch/Punch, Spherize, Swirl, Wave, and Ripple use exact ffmpeg `geq` warps, while Deform and Radial Pixelate use precomputed remap maps.
4. Layers are composited from back to front.
5. Optional project-wide output effects run after compositing.
6. ffmpeg encodes the result in chunks; the chunks are concatenated into the final file.

## Notes and limitations

- VEGAS import is best-effort. Unsupported VEGAS or third-party plugins are reported and skipped.
- Preset names are only labels. An effect called "Reset to None" is kept when its stored parameters still describe a real effect, as often happens in localized or backported projects.
- Some NewBlue/third-party looks are approximated by preset name because their original engines are not available.
- Complex effect chains, especially per-pixel warps and blurs, can render slowly at high resolution.
- `pitch rubberband` requires ffmpeg's rubberband filter; keyframed `pitchkey` also requires it for smooth updates.
- `multipitch` is external and gated behind `--enable-multipitch`; VST support is not implemented yet.
- `.veg` files often reference Windows paths; use the media replacement options above.
- The TUI is designed for a reasonably large terminal. Smaller windows still work but hide some detail.

## Credits

- Original **tved** by **zkmx** on Discord.
- Modified fork maintained by **manjaroperson** on Discord / **tansecret115-dot** on GitHub.
- Built around [ffmpeg](https://ffmpeg.org/).

---

<p align="center">
  <img src="tved-logo.svg" alt="tved icon" width="96">
</p>

<p align="center">
  <sub>tved is an independent project. VEGAS Pro is a trademark of Boris FX. tved is not affiliated with or endorsed by Boris FX.</sub>
</p>
