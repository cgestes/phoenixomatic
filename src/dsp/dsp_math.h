// Small maths every DSP module needs, in one place.
//
// These were an anonymous-namespace copy per translation unit — clamp1 six
// times, clamp01 twice, pi under three spellings. Six copies of a two-line
// function is not a cost worth paying attention to on its own; six *chances*
// to change one of them and not the others is.
#pragma once

#include <cmath>
#include <cstdint>

#include "audio_config.h"   // PHX_EMBEDDED: fastRecip must agree everywhere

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

// One over x, for positive x.
//
// The S3's FPU has no divide instruction: a `/` is a call into ROM costing 61
// cycles, measured, and the boot patch made twenty-eight of them a sample. A
// guess taken from the exponent bits and three Newton steps is accurate to the
// last bit or so and runs inline in about half that. Anywhere the divisor is a
// constant, keep its reciprocal instead -- that is three cycles.
inline float fastRecip(float x) {
#if defined(PHX_EMBEDDED)
  union { float f; int32_t i; } u;
  u.f = x;
  u.i = 0x7EF127EA - u.i;
  float r = u.f;
  r = r * (2.0f - x * r);
  r = r * (2.0f - x * r);
  r = r * (2.0f - x * r);
  return r;
#else
  return 1.0f / x;
#endif
}

inline float fastTanh(float x) {
  if (x < -3.0f) return -1.0f;
  if (x > 3.0f) return 1.0f;
  float x2 = x * x;
  return x * (27.0f + x2) * fastRecip(27.0f + 9.0f * x2);
}

// floor(), exactly, for anything that fits in an int -- which every phase and
// every buffer position here does. floorf is a library call of 47 cycles and
// the FPU truncates in one instruction.
inline float fastFloor(float x) {
  float t = static_cast<float>(static_cast<int>(x));
  return t > x ? t - 1.0f : t;
}

// The fractional part, 0 <= f < 1. Exact in the same sense.
inline float fract(float x) { return x - fastFloor(x); }

// sin(2 pi t) for a phase t in 0..1. Folded onto a quarter turn and a
// seventh-order polynomial, 6e-7 from the real thing: a hundred and twenty
// decibels down, which is the noise floor of a float in this machine.
inline float sinTurns(float t) {
  float q = t - 0.5f;                       // -0.5..0.5, and the sign flips
  if (q > 0.25f) q = 0.5f - q;
  else if (q < -0.25f) q = -0.5f - q;
  float q2 = q * q;
  return -q * (6.283164046f +
               q2 * (-41.33714236f + q2 * (81.34076409f - q2 * 70.99335575f)));
}

// The same for a phase in -1..1, so a signal can be used as an angle.
inline float sinSigned(float t) { return sinTurns(t < 0.0f ? t + 1.0f : t); }

// round(), halves away from zero, as the library has it.
inline float roundAway(float x) {
  return static_cast<float>(static_cast<int>(x < 0.0f ? x - 0.5f : x + 0.5f));
}

// tan(pi t) for t in 0..0.45, which is what a bilinear filter wants: t is the
// corner as a fraction of the sample rate.
inline float tanHalfTurns(float t) {
  float q = t * 0.5f;                       // in turns, 0..0.225
  float q2 = q * q;
  float s = q * (6.283164046f +
                 q2 * (-41.33714236f + q2 * (81.34076409f - q2 * 70.99335575f)));
  float c = 0.9999999538f +
            q2 * (-19.73917151f +
                  q2 * (64.93459501f + q2 * (-85.24042088f + q2 * 56.24300177f)));
  return s * fastRecip(c);
}

// fastExp2 with two more terms: 1.2e-7 rather than 1.5e-4. For coefficients
// that sit next to one, where the error that matters is not in the number but
// in its distance from unity -- a feedback gain, a decay per sample.
inline float fineExp2(float x) {
  if (x < -126.0f) return 0.0f;
  if (x > 126.0f) return 3.4028235e38f;
  int e = static_cast<int>(x);
  if (x < 0.0f && static_cast<float>(e) != x) --e;
  float f = x - static_cast<float>(e);
  float p = 1.0f +
            f * (0.6931524722f +
                 f * (0.2401528001f +
                      f * (0.05583595069f +
                           f * (0.008973348383f + f * 0.001885310734f))));
  union { float f; int32_t i; } u;
  u.i = static_cast<int32_t>(e + 127) << 23;
  return p * u.f;
}
inline constexpr float kLog2E = 1.44269504f;
inline float fineExp(float x) { return fineExp2(x * kLog2E); }

// log2 of a positive, normal x, to 3e-7.
inline float fastLog2(float x) {
  union { float f; int32_t i; } u;
  u.f = x;
  // Split so the mantissa lands in 0.707..1.414, centred on one.
  int32_t e = (u.i - 0x3F3504F3) >> 23;
  u.i -= e * (1 << 23);
  float m = u.f - 1.0f;
  float p = m * (1.442699728f +
                 m * (-0.7213758775f +
                      m * (0.4804649388f +
                           m * (-0.3589616711f +
                                m * (0.297263837f +
                                     m * (-0.2726995622f + m * 0.1706318486f))))));
  return static_cast<float>(e) + p;
}

// x to the k, for x above zero.
inline float fastPow(float x, float k) { return fineExp2(k * fastLog2(x)); }

// Square root of an equal-power crossfade weight, 0 <= x <= 1.
// With six SHIMMER layers this runs twelve times per sample.
inline float windowSqrt(float x) {
#if defined(PHX_EMBEDDED)
  // Seed 1/sqrt(x) from the float bits, then refine it with three Newton
  // steps. At zero the seed and iterates stay finite and x*r is zero.
  uint32_t bits;
  __builtin_memcpy(&bits, &x, sizeof(bits));
  bits = 0x5f375a86u - (bits >> 1);
  float r;
  __builtin_memcpy(&r, &bits, sizeof(r));
  const float half = 0.5f * x;
  r *= 1.5f - half * r * r;
  r *= 1.5f - half * r * r;
  r *= 1.5f - half * r * r;
  return x * r;
#else
  return x <= 1e-30f ? 0.0f : fastPow(x, 0.5f);
#endif
}

// tanh for the places where its shape was the library's and should stay so.
// fastTanh above is a different curve on purpose; this one is the same curve
// to within 1e-6.
inline float fineTanh(float x) {
  if (x > 9.0f) return 1.0f;
  if (x < -9.0f) return -1.0f;
  float e = fineExp2(x * (2.0f * kLog2E));
  return (e - 1.0f) * fastRecip(e + 1.0f);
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
