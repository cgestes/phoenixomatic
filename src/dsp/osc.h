// Oscillator with the five-row modulation bank applied per sample.
//
// The bank is the instrument: each row carries a source value, a bipolar
// amount and a type, and the type decides how it lands. Rows are summed per
// type, not blended, so an FM-DC row and an AM row from the same source do
// genuinely different things at the same time.
#pragma once

#include <cstdint>

// What the engine hands the oscillator each sample: the live value of the
// source, and the row's own settings copied from the model.
struct ModInput {
  float value = 0.0f;   // -1..1, straight off the patch bus
  float amount = 0.0f;  // -1..1, the attenuverter
  uint8_t mode = 0;     // OscModType
  // Which row of the bank this is. The engine hands over only the rows that
  // are doing something, and the AC-coupled mode keeps a running mean per row.
  uint8_t row = 0;
};

// Named OscVoice, not Osc: `Osc` is the UI-side state struct in core/model.h.
class OscVoice {
 public:
  // One-pole highpass coefficient for AC coupling, ~2 Hz at 22050.
  static constexpr float kDcCoeff = 0.9994f;

  void init(float sample_rate);
  void setWave(uint8_t wave);
  // Base pitch in Hz before modulation.
  void setBaseHz(float hz);
  void reset();

  // `mods` is the live rows of the bank. Returns -1..1.
  float process(const ModInput* mods, int count);

  // Keeps a row's running mean warm while the row is off or doing something
  // else, so switching it to AC does not thump. `k` is the pole for however
  // many samples have gone by since the last call: a mean taken over eighty
  // milliseconds does not need asking every sample.
  void trackDc(int row, float value, float k) {
    dc_[row] = dc_[row] * k + value * (1.0f - k);
  }

  float value() const { return out_; }
  float phase() const { return phase_; }

 private:
  float shape(float phase) const;

  float sample_rate_ = 22050.0f;
  float inv_rate_ = 1.0f / 22050.0f;
  float nyquist_ = 22050.0f * 0.48f;
  float base_hz_ = 110.0f;
  float phase_ = 0.0f;
  float out_ = 0.0f;
  uint8_t wave_ = 0;
  // AC-coupled FM needs the source's running mean removed; a one-pole
  // highpass state per bank is enough and costs one multiply.
  float dc_[8] = {0};
};
