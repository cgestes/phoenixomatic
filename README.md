# phoenixomatic

**modularcore** presents the **phoenixomatic**: a benjolin-flavoured chaos machine for the
M5Stack **Cardputer ADV** and the **browser**, from one C++ codebase.

Two chaos oscillators, two oscillators, two eight-step sequencers, a comparator, four channels
of fate and four drums — all permanently wired to each other. **You play it by turning
attenuverters, not by patching.**

### ▶ [Play it in the browser](https://cgestes.github.io/phoenixomatic/)

No install, no patch cables. Published from `main` on every push.

> Status: **it makes sound.** The full engine is running — chaos cores, the rungler, two
> oscillators with nine modulation types, a comparator time base, a resonant filter, sequencers,
> fate and four drum voices, on desktop and web from the same C++. The Cardputer build compiles.
> The latest [Cardputer load estimates](bench_results/cardputer-load.md) still need a hardware run.
> See [docs/DESIGN.md](docs/DESIGN.md) for how it all fits together.

## Building

### Desktop

```sh
brew install sdl2
cd platform_sdl
make          # -> ./phoenixomatic
make run      # build and launch
./phoenixomatic -h            # usage and the full keymap
./phoenixomatic 6             # window scale, 1..8 (default 4)
./phoenixomatic shot out/     # write a BMP of every screen
./phoenixomatic --audio-list  # list audio outputs
./phoenixomatic --audio 2     # start on output 2
```

On macOS the **Audio Output** menu picks the output while it runs. The Cardputer
has one speaker and the browser gives us whatever it is using, so neither offers
a choice.

### Web

```sh
cd platform_sdl
make wasm     # needs Docker running; uses the emscripten/emsdk image
make serve    # build, then serve web/ on :8080
```

### Cardputer ADV

With the ESP32 Arduino core and M5Cardputer library installed, open
`phoenixocore.ino` and select **M5Cardputer**. The sketch uses `src/` and
`cardputer_display.cpp`. The Arduino build ignores `platform_sdl/`.

The command-line workflow uses zsh and `arduino-cli`.

```sh
./flash.sh --build           # build/cardputer/ (no upload)
./flash.sh --build --bench   # build/cardputer-bench/ (no upload)
./flash.sh                   # build and upload the instrument
```

The header shows render time as a percentage of the audio available in each block.
At 22,050 Hz a 256-frame block gives the engine **11.61 ms**. A sustained 200%
means it needs twice that time. The serial report also shows peak render time,
over-budget blocks and the rate at which audio reaches the speaker queue.
See [the benchmark notes](bench_results/cardputer-load.md) for a hardware check.

## Keys

| Key | Action |
|---|---|
| `↑` `↓` | move between rows |
| `←` `→` | move between the fields of the focused row |
| `A` / `Z` | raise / lower the focused field, finely |
| `S` / `X` | the same, coarsely — the step every control used to take |
| `D` / `C` | the same, in big jumps: across a range in a handful of presses |
| `I` / `SHIFT+I` | send the focused field / the page to the bottom of its range (hard left on a pan, −100 on an attenuverter) |
| `O` | send the focused field to the **middle** of its range — 50 on a level, centre on a pan |
| `SHIFT+O` | zero every field on the page. Deliberately not the page's midpoint: a page-wide reset is worth a key, a page-wide "everything halfway" is not |
| `P` / `SHIFT+P` | send the focused field / the page to the top of its range |
| `R` / `T` / `SHIFT+R` | randomise the focused field / the whole row / the whole page |
| `1`–`8` | mute/unmute OSC-1, OSC-2, COMP, FILTER, KIK, SNR, HH, OH (`0` is reserved for mixing) |
| `-` / `=` | mute everything / start everything |
| `ESC` | invert every mute |
| `SPACE` | toggle the focused thing — a mod row on/off, a step to a rest. Above a module's bank it silences the module (freeze on CHAOS). On HOME it is play/stop. |
| `[` `]` | previous / next screen — walks sub-pages too: 1 in CLASSIC and PHOENIXJOLIN, 12 in TARTINATOR, 17 in BENJOLIN, 24 in ADVANCED |
| `CTRL`+`↑`/`↓` | jump sub-pages directly |
| `BACKSPACE` | clear a step to a rest (SEQ) |

## Layout

```
phoenixocore.ino           Cardputer ADV entry point
display.h / .cpp           IGfx: fill, pixel, 6x8 cell blit, line
fonts/                     5x7 ASCII + the custom block/LED/bar glyphs
cardputer_display.*        M5Cardputer backend
platform_sdl/              desktop + wasm backend, Makefile, web shell
src/core/model.*           all state; the engine writes its live fields
src/dsp/                   chaos cores, oscillators, drums, the engine
src/ui/text_screen.*       the 40x16 cell grid with dirty tracking
src/ui/phoenix_display.*   page host, header, mix footer, splash
src/ui/components/         attenuverter bank, the bird
src/ui/pages/              one file per page
docs/DESIGN.md             the plan
```

The screen is a **40 × 16 grid of 6 × 8 character cells** on a 240 × 135 panel. Pages write cells;
`TextScreen` diffs against the previous frame and repaints only what moved, which is what keeps
the Cardputer's SPI panel fast. Pages that need real pixels — the scopes, the comparator trace,
the phoenix — reserve a cell region and paint it after the text flush.

## Licence

MIT. The 5×7 font is from the Adafruit GFX library (MIT).
