// Small maths every DSP module needs, in one place.
//
// These were an anonymous-namespace copy per translation unit — clamp1 six
// times, clamp01 twice, pi under three spellings. Six copies of a two-line
// function is not a cost worth paying attention to on its own; six *chances*
// to change one of them and not the others is.
#pragma once

#include <cmath>

inline constexpr float kPi = 3.14159265f;
inline constexpr float kTwoPi = 6.28318531f;
inline constexpr float kHalfPi = 1.57079633f;
// For a constant-power pan applied to a signal that is already stereo:
// cos and sin are both 1/sqrt(2) in the middle, so a centred source would
// otherwise come out three decibels down.
inline constexpr float kSqrt2 = 1.41421356f;

// tanh, near enough, for a few operations instead of a library call.
//
// This matters only on hardware, and there it matters a great deal: the
// filter's limiter runs it once a sample, DIRT twice, the ladder again, and on
// the Cardputer each one is a software routine of a few hundred cycles.
//
// The rational form below is the usual Pade approximant: unit slope at zero,
// monotone, odd, and never past one. Its worst error against the real thing is
// 0.024, at x = 1.57 -- two and a half percent, not the thousandth I first
// wrote here before measuring it. That is a slightly different saturation
// curve rather than a wrong one, and it moves the machine's own output by 0.7%
// rms, which is why it is used on every platform: a saturator is a shape, and
// having two shapes depending on where you run it would be worse than having
// one that is 2% off an ideal nobody can point to.
// Three, not some rounder number: x(27+x^2) = 27+9x^2 factors to (x-3)^3, so
// three is exactly where this reaches one. Clamping anywhere past it lets a
// saturator return more than unity, which is the one thing a saturator must
// never do -- measured, a bound of 4.97 overshot to 1.031.
// Two to the power of x, near enough, without the library call.
//
// exp2f is 674 cycles on the ESP32-S3 -- measured, not guessed -- which is 6.2%
// of a whole sample's budget at 22050 Hz. Every oscillator calls it once a
// sample to turn octaves into hertz, and it is the reason a modulation row on
// an oscillator costs 606 cycles while the six rows after it cost 47 each: the
// first row moves the exponent off zero, and exp2f leaves its fast path.
//
// Split into the integer and fractional parts of x. The integer part is free --
// it is the float's own exponent field, so it goes in by addition. The
// fraction needs 2^f on [0,1), which is what the cubic does. Measured against
// the real thing over twenty-four octaves, its worst relative error is 1.5e-4,
// which is 0.26 cents of pitch -- about a twentieth of what an ear can pick
// out, in exchange for roughly thirty times less work. Whole octaves come back
// bit-exact, checked from -8 to +8, so a patch with nothing modulating it is
// tuned identically to before.
inline float fastExp2(float x) {
  // Outside this the answer does not fit in a float anyway, and the exponent
  // arithmetic below would wrap into a wrong number rather than an infinity.
  if (x < -126.0f) return 0.0f;
  if (x > 126.0f) return 3.4028235e38f;
  // Truncation rounds toward zero, so a negative x needs one taken off to
  // become a true floor -- without it every negative octave lands an octave
  // high, which is the kind of bug that only shows up below the base note.
  int e = static_cast<int>(x);
  if (x < 0.0f && static_cast<float>(e) != x) --e;
  float f = x - static_cast<float>(e);
  float p = 1.0f +
            f * (0.6960656421638072f +
                 f * (0.2244943362527310f + f * 0.0794154583653140f));
  union { float f; int32_t i; } u;
  u.i = static_cast<int32_t>(e + 127) << 23;
  return p * u.f;
}

inline float fastTanh(float x) {
  if (x < -3.0f) return -1.0f;
  if (x > 3.0f) return 1.0f;
  float x2 = x * x;
  return x * (27.0f + x2) / (27.0f + 9.0f * x2);
}

inline float clamp1(float v) { return v < -1.0f ? -1.0f : (v > 1.0f ? 1.0f : v); }
inline float clamp01(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }

// The one-pole smoothing coefficient DELAY and SPACE share for DAMP: 0 keeps
// the highs, 1 takes them. Both modules mapped 0..1 onto the same 0.05..0.95
// span independently, so changing the feel of DAMP in one silently disagreed
// with the other.
inline float dampCoeff(float damp) { return 0.05f + 0.9f * clamp01(damp); }

// Advance a circular index by one. The obvious `(i + 1) % n` is a real integer
// division when n is a runtime value — tens of cycles on the Cardputer, and
// this runs a dozen times a sample.
inline void wrapInc(int* i, int n) {
  int v = *i + 1;
  *i = v >= n ? 0 : v;
}
