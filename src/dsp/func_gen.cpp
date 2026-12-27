#include "func_gen.h"

#include <cmath>

#include "audio_config.h"
#include "dsp_math.h"

namespace {

// The shortest a segment is allowed to be: two samples, whatever the rate.
// Not a time -- a time would mean the machine got snappier when you raised the
// sample rate, and this is as fast as a signal can go at any of them. Two and
// not one, because a single-sample step has no slope at all and the linear
// interpolation on the way to whatever it drives would invent one anyway.
constexpr float kMinSegmentSamples = 2.0f;

// SLOPE's shape, not its range. Linear, the useful ends were three clicks of a
// hundred: at 20 Hz, slope 0 gave a 0.18 ms attack and slope 5 already gave
// 2.36 -- everything percussive squeezed into the bottom of the dial, and
// every thin tail into the top. Smoothstep is flat at both ends and steep in
// the middle, which spends the resolution where the interesting settings are
// and takes it from around "equal halves", where nobody needs a hundredth.
float slopeCurve(float s) { return s * s * (3.0f - 2.0f * s); }

}  // namespace

void FuncGen::init(float sample_rate) {
  sample_rate_ = sample_rate > 1.0f ? sample_rate : 22050.0f;
  dirty_ = true;
  reset();
}

void FuncGen::reset() {
  level_ = 0.0f;
  out_ = 0.0f;
  smoothed_ = 0.0f;
  stage_ = mode_ == FUNC_CYCLE ? ATTACK : IDLE;
  gate_ = false;
  last_gate_ = false;
}

void FuncGen::setShape(float v) {
  v = clamp01(v);
  if (v != shape_) { shape_ = v; dirty_ = true; }
}
void FuncGen::setSlope(float v) {
  v = clamp01(v);
  if (v != slope_) { slope_ = v; dirty_ = true; }
}
void FuncGen::setSmooth(float v) {
  v = clamp01(v);
  if (v != smooth_) { smooth_ = v; dirty_ = true; }
}

void FuncGen::setRate(float hz) {
  // From a shape that takes twenty seconds to one that takes five
  // milliseconds. Past that it is a click, and past *that* it is an
  // oscillator, and there are two of those already.
  hz = hz < 0.05f ? 0.05f : (hz > 200.0f ? 200.0f : hz);
  if (hz != rate_) { rate_ = hz; dirty_ = true; }
}

void FuncGen::resolve() {
  dirty_ = false;
  // One whole rise and fall takes 1/rate. SLOPE splits that between them, so
  // moving SLOPE changes the shape without changing how long it lasts -- which
  // is the point of having a rate at all.
  const float total = sample_rate_ / rate_;            // in samples
  const float rise_frac = 0.001f + slopeCurve(slope_) * 0.998f;
  float rise = total * rise_frac;
  float fall = total * (1.0f - rise_frac);
  if (rise < kMinSegmentSamples) rise = kMinSegmentSamples;
  if (fall < kMinSegmentSamples) fall = kMinSegmentSamples;
  up_ = 1.0f / rise;
  down_ = 1.0f / fall;

  // An eighth to eight across the dial. It was a quarter to four, which ran
  // out before the shape did: at eight the fall drops most of the way in the
  // first tenth of its time and then trails, which is the tail a cymbal has
  // and a power of four cannot make.
  curve_ = std::exp2((shape_ - 0.5f) * 6.0f);

  // Above the middle the corners are rounded off, up to a filter slow enough
  // that a short shape barely gets off the ground -- which is the sound of it,
  // and is why the ceiling is where it is rather than higher.
  if (smooth_ > 0.5f) {
    const float amount = (smooth_ - 0.5f) * 2.0f;
    const float hz = 200.0f * std::exp2(-amount * 9.0f);   // 200 Hz down to 0.4
    round_k_ = 1.0f - std::exp(-kTwoPi * hz / sample_rate_);
  }
}

void FuncGen::setMode(uint8_t mode) {
  uint8_t m = mode < FUNC_MODE_COUNT ? mode : 0;
  if (m == mode_) return;
  mode_ = m;
  // Switching to CYCLE has to start it, and switching away has to stop it
  // somewhere rather than leaving it mid-rise for ever.
  if (mode_ == FUNC_CYCLE) {
    stage_ = ATTACK;
  } else if (stage_ == HOLD || (stage_ == ATTACK && !gate_)) {
    stage_ = RELEASE;
  }
}

PHX_HOT void FuncGen::setGate(bool high) { gate_ = high; }

// How a segment gets from one end to the other, and which end it is matters.
//
// One power curve for both was wrong, and measurably so: with the same x^k
// applied to a rise and a fall, the exponential end of the dial gave a decay
// that starts fast -- which is what you want -- and an attack that leaves
// slowly and arrives all at once, which is the opposite of snappy. SHAPE moved
// the attack from 22 ms to 33 ms, in the wrong direction.
//
// Mirrored on the way up, so one dial runs from soft at the bottom, through a
// straight line in the middle, to percussive at the top: fast off the mark
// *and* fast off the peak. Still continuous, since both forms are x at k = 1.
PHX_HOT float FuncGen::contour(float x, bool rising) const {
  if (x <= 0.0f) return 0.0f;
  if (x >= 1.0f) return 1.0f;
  // Straight in the middle of the dial, which is where it starts and where a
  // power is an expensive way of doing nothing.
  float y = x;
  if (curve_ != 1.0f) {
    y = rising ? 1.0f - fastPow(1.0f - x, curve_) : fastPow(x, curve_);
  }

  if (smooth_ < 0.5f) {
    // Below the middle the segment folds. Tides does this by running the
    // shaper past its own end and letting it wrap; here it is a ripple whose
    // count and depth both grow as the dial goes down, and which fades out
    // toward the end of the segment so the arrival is still clean.
    float amount = (0.5f - smooth_) * 2.0f;
    float bumps = 1.0f + amount * 5.0f;
    float ripple = sinTurns(fract(y * bumps)) * amount * 0.45f * (1.0f - y);
    y += ripple;
    if (y < 0.0f) y = 0.0f;
    if (y > 1.0f) y = 1.0f;
  }
  return y;
}

PHX_HOT void FuncGen::process(int dt_samples) {
  if (dt_samples <= 0) return;
  // An envelope that has finished and has not been asked again is a pow and an
  // exp a sample, spent arriving at zero. Both generators run whether or not
  // anything is listening, so this is the common case rather than the rare one.
  if (stage_ == IDLE && level_ <= 0.0f && !gate_ && mode_ != FUNC_CYCLE) {
    out_ = 0.0f;
    smoothed_ = 0.0f;
    return;
  }
  if (dirty_) resolve();
  const float dt = static_cast<float>(dt_samples);
  const float up = up_ * dt;
  const float down = down_ * dt;

  bool edge = gate_ && !last_gate_;
  last_gate_ = gate_;

  switch (mode_) {
    case FUNC_CYCLE:
      // A gate restarts it rather than starting it: it was already going.
      if (edge) { level_ = 0.0f; stage_ = ATTACK; }
      if (stage_ != RELEASE) {
        level_ += up;
        if (level_ >= 1.0f) { level_ = 1.0f; stage_ = RELEASE; }
      } else {
        level_ -= down;
        if (level_ <= 0.0f) { level_ = 0.0f; stage_ = ATTACK; }
      }
      break;

    case FUNC_AHR:
      // The attack is not interruptible. A one-sample trigger still gets the
      // whole rise, which is the only reason to choose this over AR.
      if (edge) stage_ = ATTACK;
      if (stage_ == ATTACK) {
        level_ += up;
        if (level_ >= 1.0f) { level_ = 1.0f; stage_ = gate_ ? HOLD : RELEASE; }
      } else if (stage_ == HOLD) {
        if (!gate_) stage_ = RELEASE;
      } else if (stage_ == RELEASE) {
        level_ -= down;
        if (level_ <= 0.0f) { level_ = 0.0f; stage_ = IDLE; }
      }
      break;

    default:   // FUNC_AR
      // Follows the gate all the way: let go halfway up and it falls from
      // halfway up.
      if (gate_) {
        stage_ = ATTACK;
        level_ += up;
        if (level_ > 1.0f) level_ = 1.0f;
      } else if (level_ > 0.0f) {
        stage_ = RELEASE;
        level_ -= down;
        if (level_ < 0.0f) level_ = 0.0f;
      } else {
        stage_ = IDLE;
      }
      break;
  }

  // Which segment we are in decides which way the curve bends.
  float shaped = contour(level_, stage_ == ATTACK || stage_ == HOLD);

  if (smooth_ > 0.5f) {
    // One step of the pole per sample covered, which is what a call with more
    // than one in it asks for.
    for (int i = 0; i < dt_samples; ++i) {
      smoothed_ += (shaped - smoothed_) * round_k_;
    }
    out_ = smoothed_;
  } else {
    smoothed_ = shaped;
    out_ = shaped;
  }
  if (out_ < 0.0f) out_ = 0.0f;
  if (out_ > 1.0f) out_ = 1.0f;
}
