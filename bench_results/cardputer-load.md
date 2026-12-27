# Cardputer ADV audio budget

**2026-12-27 · simulated DSP load**. At 22,050 Hz and 240 MHz a stereo frame
has 10,884 cycles. A 256-frame block lasts 11.61 ms. The percentages below
are the share of that time spent in `PhoenixEngine::render`. A sustained
100% leaves no time for the rest of the audio task.

| Patch | main `4928f0e` mean | Branch `e42287a` mean | Optimized mean | Optimized p95 | Optimized max |
|---|---:|---:|---:|---:|---:|
| Boot | 75.4% | 23.5% | 23.4% | 23.5% | 23.6% |
| ADVANCED, all voices enabled | 91.5% | 36.4% | 36.2% | 37.5% | 37.7% |
| TARTINATOR | 86.8% | 33.1% | 32.9% | 34.2% | 34.4% |
| Dense PLATE | 164.1% | 69.3% | 66.1% | 67.6% | 69.3% |
| Dense SHIMMER, one layer | 171.0% | 77.5% | 71.4% | 72.6% | 73.3% |
| Dense SHIMMER, six layers | 197.1% | 95.8% | 79.5% | 80.8% | 81.5% |
| Six layers, all drums triggered by OSC-1 | 204.7% | 104.1% | 82.8% | 83.7% | 84.1% |

Each run starts with a fresh engine, warms up for 30 blocks and measures
256 blocks (65,536 frames) using the settings in
[`engine_patches.h`](../src/bench/engine_patches.h). The stress cases combine
all voices, ENSEMBLE, full grain density, the other effects and modulation.
The last case sets OSC-1 to 32/1 and triggers all four drums on every
rising edge. These cases sample the available patches. Other combinations
can cost more.

The simulator runs the cross-compiled DSP (`xtensa-esp32s3-elf-g++`, GCC
14.2, `-O2 -DPHX_EMBEDDED=1`) under QEMU's Xtensa `de233_fpu` CPU model.
A local instruction trace model estimates pipeline stalls and branches.
The table excludes flash miss penalties, data cache effects, UI contention,
speaker output and task scheduling. Flash misses were particularly frequent
on main. The audio task also yields one tick per block, up to 1 ms.
The older [device measurements](device.txt) used different code and patches.

## What changed

The branch already ran the hot DSP from internal RAM, settled routing at
block boundaries and packed the long buffers into 16-bit samples. This pass
keeps the sample rate, stereo output, modulation cadence and six SHIMMER layers.

- SHIMMER computes phase increments and send normalization when controls change.
  Its equal-power windows use an inline square root on the Cardputer.
- SPACE updates lengths only for the selected reverb. DELAY reuses the longest
  tap for feedback even when that tap is muted. ENSEMBLE shares its first LFO
  calculation with the chorus path.
- Drum envelopes latch precomputed decay values on each hit. Oscillators read
  modulation directly from the bus, preserving the one-sample feedback path.

The target compiler reports 184,792 bytes for the engine object, down from
184,832 on the branch and 272,136 on main. This allocation comes from the
heap at startup and is separate from the Arduino build's global memory total.

## Audio checks

Compared with `e42287a`, the cross-compiled DSP under QEMU produced identical
16-bit stereo output at boot, in ADVANCED and in TARTINATOR. Across 512 blocks
per patch, the largest difference in the other four cases and an extra VOWEL
filter variant was one 16-bit step. The host build with `PHX_EMBEDDED=1`
also passed 96 five-second randomized runs under AddressSanitizer and
UndefinedBehaviorSanitizer. These checks cover the render buffer. Speaker
playback and audible dropouts still need an on-device check.

## Checking on hardware

1. Close any serial reader. Run `./flash.sh` to build and upload the instrument.
   Set `PHX_PORT` when several USB devices are attached. Press RESET and open
   the USB console at 115200 baud.
2. Watch the header while changing pages and playing the patch. On serial,
   look for about 86 blocks/s, approximately 1.00x real time and zero blocks
   over budget. The peak is in microseconds. A render over 11,610 µs uses more
   than one block's time. Buffering can absorb isolated late blocks.
3. For the controlled comparison, `./flash.sh --bench` replaces the instrument
   with the serial benchmark. Reset, capture through `# bench done`, and
   compare the seven `engine/` rows. The benchmark runs in isolation. Use
   the instrument for the final check with the display and speaker active.
4. Close the reader and run `./flash.sh` to restore the instrument.

Add `--build` to either command to compile without uploading. The two
outputs are kept in `build/cardputer/` and `build/cardputer-bench/`.
The desktop equivalent is `make -C platform_sdl` followed by
`platform_sdl/phoenixomatic bench --only engine`. Desktop times measure
the host CPU.
