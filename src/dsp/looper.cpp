#include "looper.h"

#include <cmath>

#include "audio_config.h"
#include "dsp_math.h"

namespace {

// The grain window: a raised cosine, built once.
//
// It moves with the grain's age so it cannot be hoisted the way the pan gains
// were, but 256 points read with interpolation are within a ten thousandth of
// the real curve and cost an index and a multiply instead of a library call --
// which was being made once per grain per sample, eight times over.
constexpr int kWinPoints = 256;
float g_window[kWinPoints + 1];
bool g_window_ready = false;

void buildWindow() {
  if (g_window_ready) return;
  for (int i = 0; i <= kWinPoints; ++i) {
    float u = static_cast<float>(i) / static_cast<float>(kWinPoints);
    g_window[i] = 0.5f - 0.5f * std::cos(u * kTwoPi);
  }
  g_window_ready = true;
}
}  // namespace

void Looper::init(float sample_rate) {
  sample_rate_ = sample_rate > 1.0f ? sample_rate : kSampleRate;
  reset();
}

void Looper::reset() {
  buildWindow();
  for (int i = 0; i < kLen; ++i) buf_[i] = 0;
#if defined(PHX_LOOPER_STEREO)
  for (int i = 0; i < kLen; ++i) buf_r_[i] = 0;
#endif
  write_ = 0;
  glitch_read_ = 0.0f;
  glitch_start_ = 0.0f;
  glitch_armed_ = false;
  glitch_pending_ = false;
  glitch_pending_take_ = false;
  glitch_rest_ = 0.0f;
  for (int i = 0; i < kGrains; ++i) grains_[i] = Grain{};
  grain_clock_ = 0.0f;
}

PHX_HOT uint32_t Looper::rng() {
  rng_ ^= rng_ << 13;
  rng_ ^= rng_ >> 17;
  rng_ ^= rng_ << 5;
  return rng_;
}

PHX_HOT void Looper::write(float l, float r) {
#if defined(PHX_LOOPER_STEREO)
  buf_[write_] = Store::pack(l);
  buf_r_[write_] = Store::pack(r);
#else
  buf_[write_] = Store::pack((l + r) * 0.5f);
#endif
  wrapInc(&write_, kLen);
}

inline void Looper::read(float pos, float* l, float* r) const {
  // Wrapped and interpolated: both readers move their heads at rates other
  // than one sample per sample, so neither lands on an integer.
  while (pos < 0.0f) pos += static_cast<float>(kLen);
  while (pos >= static_cast<float>(kLen)) pos -= static_cast<float>(kLen);
  int i0 = static_cast<int>(pos);
  const float frac = pos - static_cast<float>(i0);
  if (i0 >= kLen) i0 -= kLen;          // a wrap can round up onto the end
  int i1 = i0 + 1 >= kLen ? 0 : i0 + 1;
  *l = (buf_[i0] * (1.0f - frac) + buf_[i1] * frac) * Store::kOut;
#if defined(PHX_LOOPER_STEREO)
  *r = (buf_r_[i0] * (1.0f - frac) + buf_r_[i1] * frac) * Store::kOut;
#else
  *r = *l;
#endif
}

// --- GLITCH -----------------------------------------------------------------

PHX_HOT void Looper::setGlitchLength(float ms) {
  float n = ms * 0.001f * sample_rate_;
  if (n < 32.0f) n = 32.0f;                      // shorter than this is a click
  if (n > kLen - 2) n = kLen - 2;
  glitch_len_ = n;
}

void Looper::setGlitchPitch(float ratio) {
  glitch_step_ = ratio < 0.05f ? 0.05f : (ratio > 4.0f ? 4.0f : ratio);
}

void Looper::setGlitchReverse(bool on) { glitch_reverse_ = on; }

// The slice ends at the write head, so it is the audio that just played
// rather than whatever happens next.
PHX_HOT void Looper::arm() {
  glitch_start_ = static_cast<float>(write_) - glitch_len_;
  glitch_read_ = glitch_reverse_ ? glitch_len_ : 0.0f;
  glitch_armed_ = true;
}

PHX_HOT void Looper::glitch(bool gate_edge, bool take, float* left, float* right) {
  // The gate marks the boundaries; CHANCE decides what happens at each one.
  // Both are needed, because a window that does *not* repeat is a real
  // outcome and there has to be something that ends the previous one.
  //
  // Arming used to be one-way: the first slice ever grabbed looped for the
  // rest of the session, so CHANCE only controlled how often the loop was
  // replaced, never whether it played at all. At 30% you got a permanent
  // stutter rather than the occasional one the number promises.
  //
  // But the decision is only taken at a slice boundary. Taken at every edge,
  // a gate faster than the slice -- the comparator, which is the default and
  // the only gate the clockless modes have, runs at audio rate -- restarted or
  // ended the repeat every fraction of a millisecond, and a 90 ms LEN was
  // never heard: what came out was a buzz. So an edge that lands while a
  // slice is playing is held, and its answer applied when the slice wraps.
  // The slice is the quantum; the gate says what happens at the end of it.
  // With SYNC on, LEN is the gate's own period, so nothing changes there.
  //
  // A "no" is a quantum too: one slice length of rest before the gate is
  // heard again. Without it a fast gate re-armed within a millisecond of
  // every stop, and CHANCE at anything above zero meant "always". With it,
  // CHANCE is the share of slice-lengths that repeat, which is what the
  // number says. A slow gate never notices: its edges are further apart
  // than the rest anyway.
  if (gate_edge) {
    if (glitch_armed_ || glitch_rest_ > 0.0f) {
      glitch_pending_ = true;
      glitch_pending_take_ = take;
    } else if (take) {
      arm();
    }
  }
  if (!glitch_armed_ && glitch_rest_ > 0.0f) {
    glitch_rest_ -= 1.0f;
    if (glitch_rest_ <= 0.0f && glitch_pending_) {
      glitch_pending_ = false;
      if (glitch_pending_take_) arm();
      else glitch_rest_ = glitch_len_;
    }
  }
  if (!glitch_armed_) {
    read(static_cast<float>(write_) - 1.0f, left, right);
    return;
  }

  float vl, vr;
  read(glitch_start_ + glitch_read_, &vl, &vr);
  glitch_read_ += glitch_reverse_ ? -glitch_step_ : glitch_step_;
  const bool wrapped = glitch_reverse_ ? glitch_read_ < 0.0f
                                       : glitch_read_ >= glitch_len_;
  if (wrapped && glitch_pending_) {
    glitch_pending_ = false;
    if (glitch_pending_take_) {
      // A fresh slice: the audio that just played, up to the write head.
      arm();
      read(glitch_start_ + glitch_read_, &vl, &vr);
      glitch_read_ += glitch_reverse_ ? -glitch_step_ : glitch_step_;
    } else {
      glitch_armed_ = false;
      glitch_rest_ = glitch_len_;
      read(static_cast<float>(write_) - 1.0f, left, right);
      return;
    }
  }
  // Wrapped within the slice, not the buffer: that loop is the whole effect.
  //
  // Looped rather than subtracted once, because LEN is a modulation
  // destination: shrink it while a slice is playing and the read head is left
  // far outside the new window, walking back one length per sample. Measured
  // going from 500 ms to 2 ms mid-loop, it took 232 ms to find the window
  // again, and read whatever was next door in the buffer until it did.
  if (glitch_len_ >= 1.0f) {
    while (glitch_read_ >= glitch_len_) glitch_read_ -= glitch_len_;
    while (glitch_read_ < 0.0f) glitch_read_ += glitch_len_;
  }

  // A short fade at each end of the slice, or every repeat starts with a click
  // where the waveform jumps.
  //
  // A quarter of the slice at most, rather than a flat 64 samples. Fixed, the
  // fade swallowed the short end of the dial whole: a 2 ms slice is 44 samples,
  // so it was entirely ramp and never reached full level — measured at 0.37 of
  // the input, with 5 ms at 0.59 and nothing clean until 10 ms.
  float edge = glitch_len_ * 0.25f;
  if (edge > 64.0f) edge = 64.0f;
  float g = 1.0f;
  if (edge >= 1.0f) {
    if (glitch_read_ < edge) g = glitch_read_ * fastRecip(edge);
    else if (glitch_read_ > glitch_len_ - edge) g = (glitch_len_ - glitch_read_) * fastRecip(edge);
  }
  if (g < 0.0f) g = 0.0f;
  if (g > 1.0f) g = 1.0f;

  *left = vl * g;
  *right = vr * g;
}

// --- GRAIN ------------------------------------------------------------------

PHX_HOT void Looper::setGrainSize(float ms) {
  float n = ms * 0.001f * sample_rate_;
  if (n < 64.0f) n = 64.0f;
  if (n > static_cast<float>(kLen / 2)) n = static_cast<float>(kLen / 2);
  grain_len_ = n;
}

PHX_HOT void Looper::setGrainDensity(float v) { grain_density_ = clamp01(v); }
PHX_HOT void Looper::setGrainSpread(float v) { grain_spread_ = clamp01(v); }

PHX_HOT void Looper::setGrainPitch(float ratio) {
  grain_step_ = ratio < 0.05f ? 0.05f : (ratio > 4.0f ? 4.0f : ratio);
}

PHX_HOT void Looper::grain(float* left, float* right) {
  // New grains are started on a clock whose rate follows DENSITY. At the top a
  // fresh one begins every eighth of a grain length, which is what makes it a
  // texture instead of a stutter.
  const float interval = grain_len_ * fastRecip(0.5f + grain_density_ * 7.5f);
  grain_clock_ += 1.0f;
  if (grain_clock_ >= interval) {
    grain_clock_ -= interval;
    for (int i = 0; i < kGrains; ++i) {
      if (grains_[i].on) continue;
      Grain& g = grains_[i];
      g.on = true;
      g.len = grain_len_;
      g.win_step = static_cast<float>(kWinPoints) * fastRecip(grain_len_);
      g.age = 0.0f;
      // Reaching back a random distance is what SPREAD means: at zero every
      // grain starts where the tape is now, so they all say the same thing.
      float back = (rng() >> 8) * (1.0f / 16777216.0f) * grain_spread_ *
                   (static_cast<float>(kLen) - grain_len_ - 4.0f);
      g.pos = static_cast<float>(write_) - grain_len_ - back;
      g.step = grain_step_;
      g.pan = ((rng() >> 8) * (1.0f / 16777216.0f) * 2.0f - 1.0f) * grain_spread_;
      // The two gains the pan implies, settled here rather than recomputed for
      // every sample of the grain's life.
      const float turn = (g.pan * 0.5f + 0.5f) * 0.25f;
      g.gain_l = sinTurns(turn + 0.25f) * kSqrt2;
      g.gain_r = sinTurns(turn) * kSqrt2;
      break;
    }
  }

  float l = 0.0f, r = 0.0f;
  for (int i = 0; i < kGrains; ++i) {
    Grain& g = grains_[i];
    if (!g.on) continue;
    // Raised cosine: it starts and ends at exactly zero, so grains can overlap
    // without the seams adding up into clicks.
    // The window, from a table rather than a cosine. This one does move with
    // the grain's age, so it cannot be hoisted the way the pan was -- but a
    // 256-point raised cosine read with interpolation is within a ten
    // thousandth of the real curve and costs an index and a multiply.
    float w;
    const float x = g.age * g.win_step;
    if (x <= 0.0f || x >= static_cast<float>(kWinPoints)) {
      w = 0.0f;
    } else {
      int wi = static_cast<int>(x);
      float wf = x - static_cast<float>(wi);
      w = g_window[wi] + (g_window[wi + 1] - g_window[wi]) * wf;
    }
    float vl, vr;
    read(g.pos, &vl, &vr);
    vl *= w;
    vr *= w;
    // Panned, but starting from what the two channels already were rather
    // than from one number in the middle: a grain taken out of a wide passage
    // keeps its own width, and PAN moves it from there.
    l += vl * g.gain_l;
    r += vr * g.gain_r;
    g.pos += g.step;
    g.age += 1.0f;
    if (g.age >= g.len) g.on = false;
  }

  // Divided by the square root of how many can overlap, not by the count: the
  // grains are uncorrelated, so their sum grows with the root and dividing by
  // the count would make a dense setting quieter than a sparse one.
  //
  // Derived from kGrains rather than written down as the 0.4 it comes to. The
  // bare constant was a trap for whoever changes the grain count, and it was
  // not quite the law it claimed to be either — 1/sqrt(8) is 0.354, and the
  // extra 13% is a deliberate make-up, because GRAIN at full mix already sits
  // under the dry signal. Kept, so this is a comment fix and not a level
  // change: measured identical at peak 1.000, rms 0.323.
  static_assert(kGrains == 8, "norm below is 1.13 / sqrt(kGrains)");
  constexpr float norm = 1.13f / 2.82842712f;
  *left = clamp1(l * norm);
  *right = clamp1(r * norm);
}
