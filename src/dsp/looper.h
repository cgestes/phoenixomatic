// GLITCH and GRAIN — two ways of replaying what just happened.
//
// One buffer, two readers. Beat-repeat and granular are both "hold on to the
// last second and play pieces of it back"; giving each its own recorder would
// have cost 86 KB twice for the same samples. The recorder is always running,
// so neither has a warm-up: switching either on replays audio that is already
// there rather than a second of silence.
//
// GLITCH grabs a slice and loops it. Its length is in milliseconds because
// this machine has no tempo — there is no beat to repeat, only an interval,
// and the comparator's edge is what decides when to grab a new one.
//
// GRAIN throws overlapping windowed reads at a position that drifts backwards,
// each one pitched and panned a little differently.
#pragma once

#include <cstdint>

#include "audio_config.h"

class Looper {
 public:
  void init(float sample_rate);
  void reset();

  // Always call this, every sample, whatever is switched on: the buffer is
  // what both readers are reading.
  // Both channels. On a build that cannot afford two buffers the right one
  // aliases the left and this is the mono sum, which is what it always was.
  void write(float l, float r);

  // --- GLITCH ---------------------------------------------------------------
  void setGlitchLength(float ms);
  void setGlitchPitch(float ratio);   // 1 = as recorded, 0.5 = an octave down
  void setGlitchReverse(bool on);
  // `gate_edge` is the machine's own gate arriving; `take` is whether this one
  // wins its CHANCE roll. A gate that arrives and does not win *ends* the
  // repeat, which is what makes CHANCE mean "how often", rather than only
  // "how often the loop is replaced" -- but not before the slice that is
  // playing has finished: the slice is the quantum, and the gate is only
  // consulted at its boundary. See the definition.
  void glitch(bool gate_edge, bool take, float* left, float* right);
  // Whether a slice is looping, as opposed to the live signal going past.
  bool glitchArmed() const { return glitch_armed_; }
  // The length actually in use after clamping, which is not always the length
  // asked for: the buffer is one second, so a gate slower than that cannot be
  // filled and the panel should say so rather than repeat the request back.
  float glitchLengthMs() const { return glitch_len_ * 1000.0f / sample_rate_; }

  // --- GRAIN ----------------------------------------------------------------
  void setGrainSize(float ms);
  void setGrainDensity(float v);      // 0..1, how many are in the air at once
  void setGrainSpread(float v);       // 0..1, how far back they reach
  void setGrainPitch(float ratio);
  void grain(float* left, float* right);

 private:
  // A second. Long enough for a slow repeat and for grains to reach back into
  // something that has changed, short enough to sit beside DELAY and SPACE.
  // One second, at whatever rate this build is sized for.
  static constexpr int kLen = kMaxSampleRate;
  static constexpr int kGrains = 8;

  // One position, both channels. Reading them together rather than one at a
  // time is what keeps the interpolation between them in step.
  void read(float pos, float* l, float* r) const;

  struct Grain {
    bool on = false;
    float pos = 0.0f;      // read head, in samples from the buffer start
    float step = 1.0f;     // pitch
    float age = 0.0f;      // 0..len
    float len = 1.0f;
    float win_step = 0.0f;   // window points per sample of age
    float pan = 0.0f;
    // Worked out once, when the grain starts. The pan does not move for the
    // life of a grain, so a cos and a sin per grain per sample were being
    // spent arriving at the same two numbers -- sixteen library calls a sample
    // with eight grains in the air.
    float gain_l = 1.0f;
    float gain_r = 1.0f;
  };

  uint32_t rng();

  // Stereo where there is room for it. A repeat or a grain taken from a mono
  // sum is mono however wide the thing that fed it was, and GLITCH at any mix
  // then flattened the image -- which is the bug this fixes at the source
  // rather than by not touching the signal.
  //
  // The Cardputer cannot afford the second second: 44 KB there against 192 on
  // desktop, on top of an engine that is already most of its memory. It keeps
  // the sum, and the two reads return the same number.
  // Up to four times full scale, because GLITCH can sit anywhere in the chain
  // and what reaches it has not been limited yet.
  using Store = SampleStore<4>;
  StoredSample buf_[kLen] = {};
#if !defined(PHX_EMBEDDED)
#define PHX_LOOPER_STEREO 1
  StoredSample buf_r_[kLen] = {};
#endif
  int write_ = 0;
  float sample_rate_ = kSampleRate;

  void arm();
  float glitch_len_ = 2205.0f;
  float glitch_step_ = 1.0f;
  bool glitch_reverse_ = false;
  float glitch_read_ = 0.0f;
  float glitch_start_ = 0.0f;
  bool glitch_armed_ = false;
  // A gate that arrived mid-slice, held until the slice wraps.
  bool glitch_pending_ = false;
  bool glitch_pending_take_ = false;
  // After a "no" at a boundary: a rest of one slice length before the gate
  // is listened to again, so a fast gate cannot re-arm a millisecond later.
  float glitch_rest_ = 0.0f;

  float grain_len_ = 1100.0f;
  float grain_density_ = 0.5f;
  float grain_spread_ = 0.5f;
  float grain_step_ = 1.0f;
  Grain grains_[kGrains];
  float grain_clock_ = 0.0f;

  uint32_t rng_ = 0x9E3779B9u;
};
