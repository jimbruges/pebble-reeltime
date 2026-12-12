# Gyotaku

A Pebble watchface that draws a new procedurally generated fish on your wrist.

Every interval — every minute, hour, or 12 hours — a fresh fish is generated
right on the watch and sketched on screen stroke by stroke. Flick your wrist
for a new one. The watchface shows the fish, the time, and the date. No phone
connection is needed (except to open the settings page).

Gyotaku is based on **[ReelTime](https://github.com/jimbruges/pebble-reeltime)**
by jimbruges, which drew the fish on the phone; this version generates them
on the watch and adds flick, a vertical layout and a stats panel.

**[Get it on the Pebble app store](https://apps.rePebble.com/b759ba9ff9df480082c81aec)**, or download the `.pbw` from the [latest release](https://github.com/CATEIN/Gyotaku/releases/latest).

![Gyotaku](screenshots/gyotaku.png)

## How it works

- The fish are drawn by a C port of **[fishdraw](https://github.com/LingDong-/fishdraw)**
  by Lingdong Huang, a procedural generator of all sorts of weird fishes
  (`src/c/fishgen/`). It was rewritten for the watch's weak hardware:
  - it runs in small slices (≤ 40 ms, the longest single step ~30 ms on a
    Pebble 2 Duo) from a timer, so the watch stays responsive; a fish takes
    about a second;
  - everything — scratch data and the result — fits in one ~16–18 KB block:
    finished lines are fitted to the frame, simplified and stored as 1–3 byte
    steps as they are drawn; if space runs out, what is stored is simplified
    a little more coarsely;
  - on flint (Pebble 2 Duo) the generator is compiled for the Cortex-M4's
    hardware FPU, about 20× faster than the SDK's default soft-float;
  - fishdraw's slow parts (scale occlusion via a growing polygon union,
    poisson-disk sampling) are replaced by local clipping and jittered grids.
  The species (all of fishdraw's parameters and the Latin name) is the same
  as fishdraw's for a seed; textures differ in their random details.
- The new fish is animated as a ~3.5s quick-draw reveal.
- **Time mode** (optional): the fish is seeded from the exact date and time
  (UTC, to the minute) at which the current interval started — e.g.
  `2026-10-04 11:00` for hourly, `2026-10-04 11:23` for per-minute — so every
  tick *and* every calendar day gets its own fish, while the same moment always
  reproduces the same fish on any boot, reinstall, or phone. A Latin name is
  made up from the same seed.
- **Random mode** (default pairing with names): each interval gets its own fish
  grown from a generated Latin binomen.
- The name is set in small italic (Droid Serif Italic) at the bottom of the
  fish's frame, so the fish keeps its full size: the fish moves up to make
  room when it can, otherwise the name is written over it.
- **Flick** (optional, on by default): flicking your wrist draws a new random
  fish, which stays until the next interval begins.
- **Vertical layout** (optional): the fish swims upwards in a full-height frame
  on the left, drawn bigger (about 15%), with the time and date stacked in a
  column on the right and the name along the bottom.
- **How it was made** (optional, on by default): when a new fish appears, a
  small panel in place of the date shows its body type and pattern, how long
  it took, its line count and size, and the memory used; the date comes back
  10 s after the fish is drawn.
- **Scribble sound** (optional, off by default): while a fish is drawn, the
  speaker plays pencil-on-paper scratching, synthesised on the watch in step
  with the pen: louder on long lines, with short breaks where the pen lifts.
  Quiet or Normal; silent when the watch is muted or in Quiet Time.
- Settings are persisted on the watch, so everything survives reboots and
  phone disconnections.
- The current fish is saved when the watchface closes, so coming back to it
  (after a notification or the app menu) shows it instantly instead of
  generating it again.

## Settings

Open the config page from the Pebble app (watchface → settings):

| Setting | Options |
|---|---|
| New fish every… | 1 minute / 1 hour / 12 hours |
| Time-seeded mode | fish (and its name) seeded from date + time of the interval start |
| Border | thin frame around the fish, on/off |
| Colours | background, fish, text — 19-colour swatches or random |
| Line thickness | Thin (1px) / Normal (2px) / Bold (3px) |
| Draw the fish vertically | on/off |
| Flick to draw a new fish | on/off |
| Show how each fish was made | on/off |
| Scribble sound | Off / Quiet / Normal |

## Building

Requires the [Pebble SDK](https://developer.rebble.io/). The app targets
**emery** (Pebble Time 2, 200×228) and **flint** (Pebble 2 Duo, 144×168).

```sh
pebble build
pebble install --emulator emery   # or --phone <device> for hardware
```

The flint build uses the hardware FPU, which the flint emulator does not
emulate (the app faults on the first float instruction there). To try flint
in the emulator, set `FPU_PLATFORMS = []` in `wscript`.

To test the generator on a desktop (fish as JSON, with timing and memory
figures), from the repository root:

```sh
gcc -m32 -O2 -fno-math-errno -o fishgen_test tools/fishgen_test.c -lm
./fishgen_test out 144 92 17000 1 3600:1 3600:2 3600:3
```

## Project layout

- `src/c/main.c` — watch app: runs the generator in slices, draws the reveal
  animation, renders time/date/labels, handles flicks, persists settings.
- `src/c/fishgen/` — the fish generator (C port of fishdraw, MIT, see
  `fishdraw.LICENSE`). `binomen_tables.h` and
  `resources/data/syllables.bin` (the Latin name syllables, kept as a
  resource so they take no RAM) are generated by `tools/gen_syllables.js`.
- `src/pkjs/index.js` — phone side: just the settings page and the settings
  round-trip with the watch.
- `resources/images/menu_icon.png` — launcher icon, generated by
  `tools/gen_icon.py`.
- `tools/` — the desktop test harness for the generator, the syllable table
  generator, the JS fishdraw the port is based on (`tools/fishdraw/`), and
  helpers for previewing the fonts and generating the icon.

## Credits

- Based on **[ReelTime](https://github.com/jimbruges/pebble-reeltime)** by
  jimbruges: the watchface idea, layout, settings page and colour themes.

- Fish drawings by **[fishdraw](https://github.com/LingDong-/fishdraw)**
  © 2021 Lingdong Huang, MIT License. Ported to C for this
  watchface; the JavaScript it was ported from is in `tools/fishdraw/`,
  and the upstream original is the `vendor/fishdraw/` submodule.
- Date and name fonts: Droid Serif Bold and Italic by Steve Matteson
  (Google, Apache License 2.0; see `resources/fonts/DroidSerif.LICENSE`).
- Built for Pebble / Rebble.
