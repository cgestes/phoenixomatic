# Working notes

Durable things that were expensive to learn. `docs/DESIGN.md` says what the
instrument is; this says how to work on it without repeating measurements.

## Profiling

The device number (`model.cpu_load`, drawn in the header) says *whether* there
is a problem. It cannot say where. For that, profile on the desktop:

```sh
S=<scratchpad>
$S/benchbuild.sh $S/bench.cpp $S/bench      # -O2 -g -fno-omit-frame-pointer
$S/bench 3000 22050 full > /dev/null &      # long enough to sample
sample $(pgrep -n bench) 20 1 -file $S/prof.txt
```

`bench.cpp` is a headless render loop — no SDL, no UI, no window — so
everything on the stack is DSP. Three patch arguments:

- `boot` — the default patch. Most effects sit at zero mix and skip themselves,
  so this profiles the parts that are already free.
- `full` — every stage wet, every modulation row live. The worst case, and the
  one to optimise against.
- `fx` — effects modulated, oscillators left alone, so the source is
  deterministic and two builds can be compared sample for sample.

`BENCH_DUMP=<file>` writes the raw render; `BENCH_STAGE=<name>` restricts `fx`
mode to one stage. Comparing two builds' dumps is how a change is shown to be
sound-neutral rather than asserted to be.

### The desktop profile under-reports transcendentals

Apple Silicon does `sinf`/`exp2f`/`tanhf` in a handful of cycles. The ESP32-S3
has an FPU but no hardware transcendentals, so each is a soft library call
costing tens of cycles. **Structure transfers; transcendental weighting does
not.** A function that is 2% here can be 20% there.

Corollary, found by the user rather than by me: on the device, changing the
oscillator waveform between SIN and SQR barely moved the load — because
`OscVoice::process` called `exp2` unconditionally every sample regardless of
waveform, so picking SQR saved one library call out of two.

`~/src/miniacid` — the sibling project on the same hardware — calls `sinf`,
`tanhf` and `expf` freely per sample in every drum voice and runs fine. So
transcendentals are affordable at this scale; they are not the first thing to
attack.

### Chaos defeats sample-for-sample comparison

Two oscillators cross-modulating through the bus is a chaotic system in the
literal sense. Any change, however benign, diverges exponentially: comparing
two builds over 20 s in `full` mode showed the difference *larger than the
signal*, which means nothing at all. Use `fx` mode, where the source is
deterministic, or compare statistics over short windows.

### Watch for the test measuring a clamp

This has now cost three separate investigations:

- VOWEL's formants read 24% low because the sweep found the lowest
  *saturating* frequency, not a peak.
- A filter test reported "no difference" because eight modulation rows drove
  the cutoff so far past its ceiling that it sat pinned — a pinned parameter is
  the same number every sample whatever else changes.
- A modulation-rate comparison read as bit-identical because `kChaosStride` is
  16 and `kParamStride` is 8: 8 divides 16, so both builds sampled the
  identical value sequence.

When a measurement comes back as *exactly* zero difference, suspect the test.

## What the device costs, measured

`bench_results/device.txt` is the table; `src/bench/` is how it is made. One
sample at 22050 Hz on a 240 MHz core is **10884 cycles**, and that is the whole
budget. The headline rows:

| | cycles | % of a sample |
|---|---|---|
| `engine/boot patch` | 10386 | **95%** |
| `engine/comp+filter live` | 14114 | 130% |
| `engine/all stages wet` | 59913 | 550% |

**Roughly 70% of the boot patch is not any DSP unit.** The units actually
running at boot -- two oscillators with one modulation row each, two chaos
cores, DIRT, GRAIN, the looper write, two idle envelopes -- sum to about 2900
cycles against a measured 10386. The remaining ~7500 is the render loop's own
glue: `publishBus()`, the stage array, the chain walk, `measureGates()`, and
the clock/sequencer/drum ticks, all running every sample whether or not
anything downstream reads them. The desktop profiler put `render`'s self time
at 27%; on the device the same code is three quarters of the cost, because it
is bulk load-store work and this part is bad at that.

That is where the remaining work is. Not in the voice.

**The transcendental multiplier, measured rather than guessed** (cycles):

| | | | |
|---|---|---|---|
| `exp2f` | 674 | `powf` | 665 |
| `tanhf` | 370 | `tanf` | 249 |
| `expf` / `logf` | 243 | `cosf` | 127 |
| `sinf` | 108 | `sqrtf` | 80 |
| `divide` | 61 | `floorf` | 47 |
| **`fastExp2`** | **54** | **`fastTanh`** | **92** |
| `multiply` | 3 | | |

`sinf` is cheap and `exp2f` is not -- which is the whole answer to why changing
the oscillator waveform barely moved the load. SIN over SQR is 180 cycles on
top of an `exp2f` that ran regardless.

**The heavy effects are mutually exclusive on this hardware.** PLATE is 4115
cycles (38% of a sample), ENSEMBLE 2647 (24%), ROOM and SHIMMER ~2510 (23%),
GRAIN at full density 1855 (17%), COMB 1662 (15%) against SVF's 267. Two of
these can run together; all of them cannot, and no micro-optimisation changes
that. `engine/all stages wet` at 550% is the proof.

**The UI is 16.9 ms for a full redraw and identical on every page** -- 15.97 to
16.95 ms across all sixteen. Flat like that means it is not the drawing, it is
the panel push: 240x135x2 bytes over SPI is about what 16.9 ms buys. It is 42%
of a core at 25 fps, but on the *other* core from the audio task.

**This board has no PSRAM.** The engine is 272132 bytes and the largest free
internal block after the UI is 270324, so it fits only because nothing else
asks for anything. 7 KB of extra statics was enough to make `setup()` bail at
"no room for the engine" -- which presents as a working UI with no sound,
because `loop()` keeps drawing after setup returns early. Worth fixing so the
panel says so.

## Performance findings

Measured with `sample` over `bench full`, 16667 stack samples.

### Parameter setters were 13.3% of the render

Every modulated parameter was summed and pushed into its DSP object once a
sample. The objects early-out on an unchanged value, which is why a still patch
is cheap — but a modulated parameter changes every sample, so the early-out
never fires and the full recompute runs: a bilinear tangent for a filter
corner, a pointer rewind for a reverb size.

Fixed with `kParamStride` (`audio_config.h`), the same idea as `kChaosStride`
and as miniacid's `MINIACID_AUTOMATION_SAMPLE_STRIDE`, which is set to 255.
Ours is 8 — 2.8 kHz of control rate at 22050. Setters fell to **3.2%**.

Override with `-DPHX_PARAM_STRIDE=n` to compare against audio rate.

**The trade, measured.** Striding is transparent for slow modulation and is
not for audio-rate modulation, because it aliases the modulator:

| stage | slow (chaos) source | audio-rate source |
|---|---|---|
| DIRT | −22.5 dB | −26.4 dB |
| FX | −55.4 dB | −33.3 dB |
| DELAY | −32.8 dB | −5.7 dB |
| SPACE | −34.4 dB | −1.8 dB |
| GRAIN | −70.3 dB | −4.5 dB |

(error relative to the stride-1 render). The three that suffer are the ones
whose parameter is a *position* — a delay time, a reverb size, a grain pitch —
where holding the value for eight samples is a step in a read pointer rather
than a slightly stale coefficient. Patching an oscillator into a delay time is
a normal thing to do on this machine, so this is a real cost, accepted because
the device does not run otherwise. If it needs fixing properly, the answer is
to interpolate those positions across the stride, not to shorten it.

### gateEdge was 4.7%

`measureGates()` asks it once per gate source per sample — ten calls — and each
one ran `gateHidden(src, machine_mode)` and then a nine-way switch to read a
bool already sitting in a member. Replaced with a pointer table built once per
machine mode (`buildGateTable`), with the hidden-gate substitution folded in.
The read stays live, so a source computed later in the sample still reports
this sample's value. Now **0%** — inlined away entirely.

### A muted filter cost full price

Nothing outside the filter block reads it -- no trace, no bus source, only the
mix at the end -- but the block ran regardless of `mute`, computing two `exp2`,
a bilinear tangent and a `process()` per sample and discarding all of it. The
machine *boots* with the filter muted (`model.cpp:326`), so an untouched
phoenixomatic paid in full for a filter nobody could hear. Now guarded on
`!mute && level > 0`, the same bargain the effect stages take.

Look for this shape elsewhere: a `mute` flag that gates only the *sum* into the
mix, rather than the work that produced the thing being summed.

### Skipping fully-dry stages is worth most of the boot patch

`if (fx.mix <= 0.0f && !anyModActive(...)) return;` at the top of each stage is
why `boot` costs half of `full`. The price is that a tail is lost when the mix
reaches zero and starts from silence when it comes back.

## Device

- `arduino-cli` needs the sketch to be `<dirname>.ino` — hence `phoenixocore.ino`.
- **The USB console only appears after a manual reset following each flash.**
- **Never flash while a serial capture is open.** A reader holding the port makes
  esptool fail with `Serial data stream stopped: Possible serial noise or
  corruption` -- and if the upload was backgrounded alongside the capture, that
  error goes unread and the device quietly keeps running the previous firmware.
  Two rounds of measurements were taken off a build that did not contain the
  code being measured. Kill the reader, upload, check it verified, then capture.
- A single `cat` on the port gets EOF and exits immediately across a reset,
  because the port re-enumerates. Capture with a loop that reopens until the
  output's terminator appears.
- A `#define` in the `.ino` reaches only the `.ino`. Every other file is its own
  translation unit. Pass build-wide defines with
  `--build-property "compiler.cpp.extra_flags=-DFOO"`; if the flash size does
  not change, the define did not take.
- The audio task must yield unconditionally. Yielding only when the output
  queue is full starves the idle task whenever the engine cannot keep up —
  which is exactly when it cannot keep up — and the watchdog panics.
- MI-CLOUD and MI-RINGS are compiled out under `PHX_EMBEDDED`; there is no
  portable way for a sketch to add the `stmlib` include path.

### Floor measurements

`PHX_TEST_LEVEL` (`audio_config.h`) renders only part of the engine so the
panel number says what one layer costs alone. Temporary — delete it and the
blocks in `phoenix_engine.cpp` once they have answered the question.

| level | | load |
|---|---|---|
| 1 | one oscillator and the audio plumbing | 17% |
| 2 | + OSC2, runglers, comparator, cross-mod bus | 40% |

A ladder only steps up, so the orthogonal switches went in alongside it --
`PHX_NO_EFFECTS`, `PHX_NO_FILTER`, `PHX_NO_DRUMS`, `PHX_NO_FUNC`, `PHX_NO_SEQ`
in `audio_config.h`, after miniacid's `MINIACID_PERF_TEST_DISABLE_*`. Combine
them freely to leave exactly one subsystem out:

```sh
arduino-cli compile --build-property compiler.cpp.extra_flags="-DPHX_NO_EFFECTS=1 -DPHX_NO_DRUMS=1"
```

The effect switches are one early return per stage, so the chain still walks
and still sums the voices into the output -- the machine keeps making sound
with the effects gone.

Device loads at the boot patch (OSC1 + OSC2 audible, COMP and FILTER muted,
DIRT at mix 1.0 and GRAIN at 0.5, everything else dry):

| build | load |
|---|---|
| full engine | 146% |
| `PHX_NO_EFFECTS=1` | ~100% |
| `+ PHX_NO_FILTER=1` | 63% |

So at the boot patch: DIRT + GRAIN + the looper's ring buffer cost ~46%, and
the **muted** filter cost ~37% -- the largest single item found, for something
nobody could hear. That one needed no switch, only the `mute` guard above.

What is left in the 63% is the voice itself plus the sequencers, the envelope
generators, the drum triggers and the chain walk. Level 2 -- two oscillators,
chaos, the runglers and the comparator -- is 40% of it.
