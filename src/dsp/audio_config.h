#pragma once

#include <cstddef>
#include <cstdint>

// Arduino builds compile every source file separately, so a define placed in
// the sketch does not reach the DSP translation units. Derive the hardware
// profile from the toolchain's build-wide marker instead.
#if defined(ARDUINO) && !defined(PHX_EMBEDDED)
#define PHX_EMBEDDED 1
#endif

// PHX_HOT puts a function in internal RAM instead of flash.
//
// Code on this part runs out of SPI flash through a 16 KB instruction cache,
// and both cores share it. One sample's worth of the render touches about that
// much code by itself, so it was evicting itself -- and every panel redraw on
// the other core evicted the rest. A miss is several hundred cycles. That, not
// arithmetic, is what made "all stages wet" cost 550% of a core when the
// instructions in it come to 130%.
//
// So: everything the audio task runs once a sample carries this, and nothing
// it calls once a sample may live in flash -- which rules out libm. It costs
// internal RAM one for one, which is paid for by StoredSample below. Put it on
// out-of-line definitions only; an inline function goes where its caller is.
#if defined(__XTENSA__)
#define PHX_STR2(x) #x
#define PHX_STR(x) PHX_STR2(x)
#define PHX_HOT __attribute__((section(".iram1.phx." PHX_STR(__COUNTER__))))
#else
#define PHX_HOT
#endif

// Two different numbers, and confusing them is the whole hazard here.
//
// kSampleRate is what the machine runs at, and on desktop and web it is chosen
// at run time. kMaxSampleRate is what the *buffers* are sized for, which cannot
// be chosen at run time: a delay line is an array, and an array that holds one
// second at 22 kHz holds less than half a second at 48. Anything that is a
// capacity takes the second one; anything that is a duration takes the first.
//
// 22050 Hz is what the Cardputer's speaker and CPU budget will carry once six
// voices and two chaos cores are running, and it is the default everywhere so
// that a patch sounds the same wherever it is opened. It is also the only rate
// the hardware build has room for -- at 48 kHz the delay, the looper and the
// reverb alone want half a megabyte.
#if defined(PHX_EMBEDDED)
inline constexpr int kMaxSampleRate = 22050;
#else
inline constexpr int kMaxSampleRate = 48000;
#endif
inline constexpr int kSampleRate = 22050;

// The rates the desktop and the browser offer. The low ones are not a
// compatibility concession -- at 8 kHz the comparator's pulse train aliases
// into something the machine cannot make any other way, and that is an
// instrument setting, not a degradation.
inline constexpr int kRateCount = 7;
inline constexpr int kRates[kRateCount] = {
    8000, 11025, 16000, 22050, 32000, 44100, 48000};

// A length that was measured in samples at 22050, expressed at whatever rate
// this build is sized for. Rounds up, because a buffer one sample short is a
// buffer that wraps early.
inline constexpr int atMaxRate(int samples_at_22050) {
  return static_cast<int>(
      (static_cast<long long>(samples_at_22050) * kMaxSampleRate + 22049) /
      22050);
}

// Floor measurements, not features. The engine renders only part of itself so
// the load figure on the panel says what one layer costs on its own:
//
//   1  one oscillator and the audio plumbing
//   2  the basic Benjolin -- two oscillators cross-modulating, the runglers,
//      and the comparator; no filter, no drums, no effects
//
// Set from the build line, never from a source file: a define in the sketch
// reaches only the sketch, and every other file is its own translation unit.
//
//   arduino-cli compile --build-property compiler.cpp.extra_flags=-DPHX_TEST_LEVEL=2
//
// Delete this, and the blocks in phoenix_engine.cpp, once they have answered
// the question. They are not modes and must not become modes.
#if !defined(PHX_TEST_LEVEL)
#define PHX_TEST_LEVEL 0
#endif

// The other half of the same temporary scaffolding, and the better half: one
// switch per subsystem instead of a ladder, so a measurement can leave out
// exactly one thing rather than only everything above a line. Borrowed from
// miniacid's MINIACID_PERF_TEST_DISABLE_*, which got this right first.
//
//   arduino-cli compile --build-property compiler.cpp.extra_flags=-DPHX_NO_EFFECTS=1
//
// Combine them freely: -DPHX_NO_EFFECTS=1 -DPHX_NO_DRUMS=1 and so on. Delete
// the lot once they have answered the question.
#if !defined(PHX_NO_EFFECTS)
#define PHX_NO_EFFECTS 0     // DIRT, FX, GLITCH, GRAIN, DELAY, SPACE
#endif
#if !defined(PHX_NO_FILTER)
#define PHX_NO_FILTER 0
#endif
#if !defined(PHX_NO_DRUMS)
#define PHX_NO_DRUMS 0
#endif
#if !defined(PHX_NO_FUNC)
#define PHX_NO_FUNC 0        // the two envelope generators
#endif
#if !defined(PHX_NO_SEQ)
#define PHX_NO_SEQ 0
#endif

// -DPHX_BENCH=1 turns the firmware into the measuring bench: it prints the
// table from src/bench/bench.h over the serial port and never starts the audio
// task or the UI loop. Temporary, like the rest.
#if !defined(PHX_BENCH)
#define PHX_BENCH 0
#endif

// How the long buffers keep a sample.
//
// GLITCH/GRAIN's recorder and DELAY's line are a second each, 88 KB apiece as
// floats, on a part with about 300 KB to its name: the engine came to 272136
// bytes and the largest free block was 270324. As sixteen-bit words they are
// half that, which is what pays for running the render out of RAM.
//
// `Range` is the largest value the buffer has to hold; anything past it clips.
// Truncated rather than rounded, so what goes round a feedback loop always
// loses a little and a tail reaches true zero instead of a limit cycle.
#if defined(PHX_EMBEDDED)
using StoredSample = int16_t;
template <int Range>
struct SampleStore {
  static constexpr float kIn = 32767.0f / static_cast<float>(Range);
  static constexpr float kOut = static_cast<float>(Range) / 32767.0f;
  static StoredSample pack(float v) {
    int i = static_cast<int>(v * kIn);
    if (i > 32767) i = 32767;
    if (i < -32767) i = -32767;
    return static_cast<StoredSample>(i);
  }
};
#else
using StoredSample = float;
template <int Range>
struct SampleStore {
  static constexpr float kOut = 1.0f;
  static StoredSample pack(float v) { return v; }
};
#endif

// Interleaved stereo. The Cardputer's speaker is mono but its headphone jack
// is not, and DELAY and SPACE are the only things on the machine that make the
// channels differ. Named because the frames-versus-samples contract otherwise
// gets restated as a literal 2 in every platform.
inline constexpr int kChannels = 2;
inline constexpr size_t kBlockSize = 256;

// Chaos cores are slow by nature; running them every sample would be waste.
inline constexpr int kChaosStride = 16;

// Effect coefficients are control-rate, not audio-rate.
//
// Every modulated parameter used to be summed and pushed into its DSP object
// once a sample. The objects early-out on an unchanged value, which is why a
// still patch is cheap -- but a modulated one changes every sample, so the
// early-out never fires and the recompute runs in full: a bilinear tangent for
// a filter corner, a pointer rewind for a reverb size. Profiled on the desktop
// with every row live, that was 13.3% of the render, more than any single DSP
// block except the reverb itself.
//
// Eight samples is 2.8 kHz of control rate at 22050 -- far above anything an
// ear hears as a parameter moving, and far below what it costs to recompute
// coefficients for each one. Audio-rate modulation is unaffected: FM, PM and
// AM go through the oscillator's own per-sample path, not through setters.
#if !defined(PHX_PARAM_STRIDE)
#define PHX_PARAM_STRIDE 8
#endif
inline constexpr int kParamStride = PHX_PARAM_STRIDE;

// Control decisions (sequencer advance, fate, drum triggers) land on exact
// sample boundaries rather than block boundaries, so a 16th at 120bpm is not
// smeared across 11ms.
inline constexpr int kStepsPerBeat = 4;
