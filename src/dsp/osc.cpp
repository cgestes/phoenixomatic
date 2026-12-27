#include "osc.h"

#include <cmath>

#include "dsp_math.h"

#include "../core/model.h"
#include "audio_config.h"

namespace {
// Exponential FM depth at full travel, in octaves. Two keeps a sequencer row
// at +100 spanning its notes rather than launching the oscillator out of the
// audible band.
constexpr float kExpOctaves = kOctavesFullScale;
// Linear FM depth at full travel, as a multiple of the base frequency. Past
// 1.0 the instantaneous frequency crosses zero, which is where through-zero
// starts to matter.
// Linear FM is not volts-per-octave, but full scale should still mean full
// scale: ten times the base frequency at full travel.
constexpr float kLinDepth = kOctavesFullScale;
}  // namespace

void OscVoice::init(float sample_rate) {
  sample_rate_ = sample_rate > 1.0f ? sample_rate : 22050.0f;
  inv_rate_ = 1.0f / sample_rate_;
  // Stay under Nyquist in both directions: a runaway row should scream, not
  // alias into mush.
  nyquist_ = sample_rate_ * 0.48f;
  reset();
}

void OscVoice::reset() {
  phase_ = 0.0f;
  out_ = 0.0f;
  for (int i = 0; i < 8; ++i) dc_[i] = 0.0f;
}

void OscVoice::setWave(uint8_t wave) { wave_ = wave < WAVE_COUNT ? wave : 0; }
void OscVoice::setBaseHz(float hz) { base_hz_ = hz < 0.01f ? 0.01f : hz; }

inline float OscVoice::shape(float p) const {
  switch (wave_) {
    case WAVE_SIN: return sinTurns(p);
    case WAVE_TRI: return 4.0f * std::fabs(p - 0.5f) - 1.0f;
    case WAVE_SAW: return p * 2.0f - 1.0f;
    default:       return p < 0.5f ? 1.0f : -1.0f;
  }
}

PHX_HOT float OscVoice::process(const ModInput* mods, int count, const float* bus) {
  float exp_octaves = 0.0f;  // exponential FM, in octaves
  float lin = 0.0f;          // linear FM, as a multiple of the base frequency
  float pm = 0.0f;           // phase offset, applied at read time
  float gain = 1.0f;         // everything in the amplitude family
  bool through_zero = false;

  if (count > 8) count = 8;
  for (int i = 0; i < count; ++i) {
    const ModInput& m = mods[i];
    if (m.amount == 0.0f) continue;

    float a = m.amount;
    float v = bus[m.src];

    switch (m.mode) {
      case MOD_FM_EXP:
        exp_octaves += a * v * kExpOctaves;
        break;
      case MOD_FM_AC:
        // Same depth with the source's DC removed, so the oscillator stays
        // where it was tuned however far the source drifts.
        trackDc(m.row, v, kDcCoeff);
        exp_octaves += a * (v - dc_[m.row]) * kExpOctaves;
        break;
      case MOD_FM_LIN:
        lin += a * v * kLinDepth;
        break;
      case MOD_FM_TZ:
        lin += a * v * kLinDepth;
        through_zero = true;
        break;
      case MOD_PM:
        // A whole cycle at full travel: enough for real sideband grit.
        pm += a * v;
        break;
      case MOD_AM:
        // Two-quadrant: the modulator folds to 0..1, so it can silence the
        // carrier but never invert it.
        gain *= 1.0f + a * ((v + 1.0f) * 0.5f - 1.0f);
        break;
      case MOD_AM_OFFSET:
        // The +5V offset version: the modulator swings around unity rather
        // than around silence, so the carrier is never fully cut.
        gain *= 1.0f + a * v * 0.5f;
        break;
      case MOD_AM_RECT:
        // Rectified, so the amplitude effect happens at twice the modulator's
        // rate.
        gain *= 1.0f + a * (std::fabs(v) - 1.0f);
        break;
      default:
        // RM, four-quadrant: at full depth this is a straight multiply and the
        // carrier inverts along with the modulator.
        gain *= 1.0f - std::fabs(a) + a * v;
        break;
    }
  }

  if (exp_octaves > 8.0f) exp_octaves = 8.0f;
  if (exp_octaves < -8.0f) exp_octaves = -8.0f;

  // fastExp2, not exp2f: 54 cycles against 674 on the device, measured, which
  // is 5.7% of a whole sample's budget recovered per oscillator. It is also
  // what made a single modulation row cost 606 cycles while the six after it
  // cost 47 each -- the first row moves the exponent off zero and the library
  // call leaves its fast path. Whole octaves stay bit-exact, so an unmodulated
  // patch is tuned identically; the worst error anywhere is 0.26 cents.
  float hz = base_hz_ * fastExp2(exp_octaves) + base_hz_ * lin;
  // Linear FM without through-zero folds at the rail; through-zero keeps going
  // and runs the wave backwards, which is the whole difference between them.
  if (!through_zero && hz < 0.0f) hz = 0.0f;

  if (hz > nyquist_) hz = nyquist_;
  if (hz < -nyquist_) hz = -nyquist_;

  phase_ += hz * inv_rate_;
  // Less than half a turn a sample either way, so one step always brings it
  // back. Both ways, because through-zero runs it backwards.
  if (phase_ >= 1.0f) phase_ -= 1.0f;
  else if (phase_ < 0.0f) phase_ += 1.0f;

  const float read = pm == 0.0f ? phase_ : fract(phase_ + pm);

  out_ = clamp1(shape(read) * gain);
  return out_;
}
