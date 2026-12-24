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
- **VEGAS `.veg` import** — tracks, clips, active takes, subclips (ranges, reverse offsets, repeats), Pan/Crop, Track Motion 2D shadows, text placement, fades, speed, reverse, pitch, Normalize gain, channels, Reduce Interlace Flicker, Undersample, track polarity, LUT Filter (`.cube` files), solid/text/noise/color-gradient generators, light flares, and effect chains. VEGAS 5 Audio Track FX lists and later Audio Track FX chains are read; Pitch Shift on a track becomes `trackpitch`, and other track effects are reported.
- **VEGAS effects** — Color Curves, Levels, HSL, Color Corrector, Chroma Keyer, Gradient Map, blurs, Threshold, Cookie Cutter, Spherize, Pinch/Punch, Mirror, Deform, Convolution, Unsharp Mask, Pixelate, Radial Pixelate, Add Noise, Line Sync, Min and Max, Layer Dimensionality, Defocus, AutoLooks (approximate), TV Simulator, Film Effects, News Print, Light Rays, Border, Bump Map, Lens Flare, Crop, Timecode, and more.
- **NewBlue effects** — AE Ghost, AE Line Drawing, Colored Pencil, LE Glow Pro, ME Wiggle, V4 Fish Eye, AE DuoChrome, Color Fixer Pro (color balance correction, saturation, brightness, film gamma and Min Black / Max White, including the `Add Pop` preset), and STRipple (Sapphire `S_WarpWaves` uses the same ripple).
- **Exact VEGAS warps** — Pinch/Punch, Spherize, Swirl, Wave, and the Sapphire/NewBlue radial ripple use the original ffmpeg `geq` formulas, including subpixel sampling and the plug-in coordinate conventions. Pinch/Punch, Spherize, and Swirl follow VEGAS Scaling semantics (1.0 reaches the frame edge, 0.5 is half frame). Wave also takes per-axis speed, frequency, amplitude, and phase, with optional separate passes and no-pixel-clipping. These are CPU-heavy; preview short sections while tuning them.
- **SandBox-measured effects** — TV Simulator, Newsprint, Film Effects, Deform, Gradient Map, Unsharp Mask, Cookie Cutter, Bump Map, Border, Lens Flare, the warps above, and the VEGAS color effects (HSL, Black and White, Brightness and Contrast, Levels, Color Corrector, Color Corrector Secondary including Chrominance, limits, masks and Alpha, LAB Adjust, Color Balance, Saturation Adjust, and White Balance's matrix; Equalize Histogram is not applied) use SandBox's measured VEGAS arithmetic. Threshold follows VEGAS's 16–235 video levels for legacy `.veg` imports. Cookie Cutter covers all 14 OFX shapes and both Keep/Cut methods; TV Simulator covers roll, tearing, aperture grill, interlace, scan band, phosphor glow, and static; Newsprint covers the halftone grid and color/monochrome/offset inks; Film Effects reads grain, tint, color, and grayscale from legacy records and uses VEGAS's per-pixel grain. Legacy Film Effects particle blocks whose order/units are not established are kept out of the render, while the manual `film:0..7` preset looks remain. Light Rays keeps its faster approximation.
- **Keyframed effect import** — `--enable-extra-keyframes` linearly tweens animated OFX parameters and legacy effect keyframes (including HSL, Pinch/Punch, Wave, TV Simulator, Swirl and Spherize) directly in the renderer, plus Pan/Crop and track effects. Point effects use per-frame interpolated LUTs; other supported effects use time expressions, avoiding one-clip-per-frame explosions.
- **Third-party effects** — NewBlue, Sapphire, Boris FX, Red Giant, and HitFilm plugins are mapped from their OpenFX parameters instead of being dropped: Sapphire `S_WarpWaves` follows its documented wave controls (`warpwaves`), Boris `BCC3Bulge` follows the documented center/height/perspective/radius/taper/stretch controls (`bccbulge`), and the remaining third-party looks use native tved equivalents or approximations.
- **3D Shadow** — a floor-level shadow/extrusion card for layered roomscan-style panels.
- **Audio effects and switches** — vibrato, tremolo, echo, reverb, chorus, flanger, phaser, bitcrush, EQ, filters, fades, multi-voice pitch mixing, channels (left/right/combine/swap), invert phase, Normalize gain, five stretch methods (`smooth`, `deep`, `quick`, `pieces`, `none`), formant preservation, and event/track pitch. Video events support Mute, Lock, Loop/subclips, Reduce Interlace Flicker and Undersampling.
- **Terminal timeline editor** — VEGAS-like layout, live preview, mouse and keyboard editing.
- **Fast ffmpeg rendering** — chunked, optionally parallel, with hardware encoder support.
- **Single C file** — no build system, no runtime dependencies beyond ffmpeg/ffprobe.

## Requirements

- A C compiler and `libm`
- `ffmpeg` and `ffprobe` in `PATH`
- For MP4 output: an ffmpeg build with `libx264` and AAC
- ffmpeg's `rubberband` filter for high-quality and keyframed pitch shifting
- Optional: the external `multipitch` tool for `multipitch=` audio clips
- A terminal with Unicode support for the TUI

## Build

```sh
cc -O2 -Wall -Wextra -o tved tved.c -lm
```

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

### Event switches, subclips and audio options

```text
trackpitch 2 3          # pitch audio track 2 up 3 semitones
trackinvert 2 1         # invert the phase of audio track 2

video 1 0 4 clip in=0.5 clip=0.5,1.5 loop=1
video 2 0 4 clip in=0.5 clip=0.5,1.5 loop=0 reverse=1
audio 1 0 4 clip normalize=0.5 channels=swap invertphase=1 stretch=deep formants=preserved pitch=2
audio 2 0 4 clip mute=1 locked=1
```

- `clip=START,LENGTH` holds a clip to a source range (seconds in the file). With `loop=1` it repeats that range; with `loop=0` it stops at the range, holding the last video frame and ending the sound. Plain clips with `loop=0` are also not repeated.
- `mute=1` hides and silences a clip; `locked=1` protects it from edits in the TUI editor.
- `normalize=GAIN` multiplies audio gain by the measured/entered Normalize value. `channels=both|left|right|combine|swap` sets the stereo mapping; `invertphase=1` flips polarity.
- `stretch=smooth|deep|quick|pieces|none` chooses the audio stretch method. `none` is tape speed (pitch follows speed and the event's own pitch does nothing); the other methods use ffmpeg `rubberband` when available (otherwise `atempo`). `formants=preserved` keeps formants while shifting pitch.
- `interlace=1` reduces interlace flicker with a 1-2-1 line blend before Pan/Crop and effects. `undersample=RATE` (0..1) shows only that share of frames, each held; `0.5` is every other frame.

For multi-voice pitch mixing, add semitones to an audio or `av` clip. It needs `--enable-multipitch` and the external `multipitch` executable:

```text
audio 2 0 4 clip multipitch=-12,0,12
```

```sh
./tved render project.tved -o out.mp4 --enable-multipitch
```

tved looks for `multipitch` next to its own executable, in `PATH`, in common install locations, and at `~/IronVideo/editor/multipitch`. If it is not found, tved downloads it into `~/.cache/tved/multipitch`; if that download fails, rendering stops with an error. Override the search with `TVED_MULTIPITCH=/path/to/multipitch`. The source audio is preprocessed once per source/voice list, so a long source can take a while.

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

Color effects added for VEGAS compatibility: `bricon:BRIGHT,CONTRAST[,CENTER]`, `lab:LIGHTNESS,A,B,INVERT,DESAT`, `vcc:LOW_U,LOW_V,MID_U,MID_V,HIGH_U,HIGH_V,SAT,POWER,GAIN,OFFSET`, `seccc:` with 23 measured values (the 11-value legacy order `ROT,SAT,GAMMA,GAIN,OFFSET,LO,HI,SMOOTH,HUEC,HUEW,HUES` still works), `vbal:R,G,B,TYPE` (TYPE 0 highlights, 1 midtones, 2 shadow; moves after Preserve luminosity), `vsat:AMOUNT,CENTER,HALFSPREAD,LOW,HIGH`, `colorfixer:CORR,SAT,BRIGHT,GAMMA,MINBLACK,MAXWHITE,R,G,B` (NewBlue Color Fixer Pro; values normalized, sample color defaults to white), `lutfilter:FILE,GAIN,INTERP` (VEGAS LUT Filter; interpolation 0 linear, 1 tetrahedral), and `threshold:T[,LEGACY]` (`LEGACY=1` compares in 16–235 video levels; `.veg` imports older than VEGAS Pro 18 set it automatically).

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
- `--enable-extra-keyframes` — import animated OFX and legacy effect keyframes as linearly tweened clips (including HSL, blur, spherize, Pinch/Punch, Wave, Swirl, Spherize and TV Simulator); point effects use per-frame interpolated LUTs and spatial effects use time expressions
- `--last-in-front`, `--blend TRACK=MODE`, `--font FILE`, `--time-unit N`

During import, tved reports which effects were copied, how many subclips and audio track effects it read, and which effects it cannot reproduce. VEGAS 5 Audio Track FX lists and later Audio Track FX chains are reported; Pitch Shift on a track is applied as `trackpitch`, while the other track plug-ins are preserved for reference. Audio Event FX Pitch Shift is already applied per clip. Track Motion 2D shadows are imported automatically; use `--no-track-shadow` to ignore them.

Imported `.veg` events also carry active-take selection, Normalize gain, event channels, Reduce Interlace Flicker, Undersample rates, and subclip ranges (including reversed subclips and Loop inferred when an event is longer than its subclip). VEGAS stretch-method numbers and resample-mode choices are not translated into tved settings; tved's own `stretch=` methods and ffmpeg's frame-rate conversion are used. Event Mute, Lock and Loop bits are not identified in `.veg` files yet (except inferred subclip repeats).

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
- Audio track FX are read and reported but not processed, except Pitch Shift which becomes `trackpitch`. Subclip ranges extending past the end of the source file use the source looping behavior instead of blank frames/silence. `deep`, `quick` and `pieces` are approximations built on ffmpeg's rubberband filter; `formants=preserved` needs rubberband.
- Preset names are only labels. An effect called "Reset to None" is kept when its stored parameters still describe a real effect, as often happens in localized or backported projects.
- Some NewBlue/third-party looks are approximated by preset name because their original engines are not available. NewBlue Color Fixer Pro (`0a120792`) is read from its DXT settings and drawn with tved's own color-correction math; Sapphire WarpWaves and Boris BCC Bulge follow their published controls with tved's own shading. LUT Filter reads `.cube` files from disk: it looks in the current/project and media directories, then in the same fallback locations as `multipitch` (`TVED_LUT`, `PATH`, the executable's directory, `(current directory)/input`, the cache, HOME locations, and finally `/` directly and then recursively; nothing is downloaded). Windows paths are resolved by basename; if `Thermal.cube` is absent, a built-in thermal palette is used.
- Complex effect chains, especially per-pixel warps and blurs, can render slowly at high resolution.
- `pitch rubberband` requires ffmpeg's rubberband filter; keyframed `pitchkey` also requires it for smooth updates.
- `multipitch` is external and gated behind `--enable-multipitch`.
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
