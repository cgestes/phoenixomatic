#pragma once

#include "../core/model.h"
#include "../dsp/fx.h"

// Start each case with a fresh model and engine so the previous test's
// tails, clock phase and RNG state cannot change the measured workload.
namespace bench {

enum Patch { Boot, Advanced, Tartinator, Plate, Shimmer1, Shimmer6, OscDrums };
inline constexpr const char* kPatchNames[] = {
    "boot patch", "ADVANCED", "TARTINATOR", "dense PLATE",
    "dense SHIMMER x1", "dense SHIMMER x6", "SHIMMER x6 + OSC drums"};

inline void configure(PhoenixModel& m, Patch patch) {
  m.playing = true;
  if (patch == Boot) return;
  m.machine_mode = patch == Tartinator ? MODE_TARTINATOR : MODE_ADVANCED;
  m.applyMachineMode();
  if (patch == Tartinator) return;
  m.muteAll(false);
  if (patch == Advanced) return;

  // Full-density grains, all effects and modulation on both oscillators,
  // the filter, FX, delay and space.
  m.space.mode = patch == Plate ? SPACE_PLATE : SPACE_SHIMMER;
  m.fx.mode = FX_ENSEMBLE;
  m.space.mix = m.delay.mix = m.fx.mix = m.grain.mix = m.glitch.mix = 0.5f;
  m.dirt.mix = 1.0f;
  m.grain.density = 1.0f;
  auto enable = [](auto& rows, float depth) {
    for (auto& row : rows) {
      row.on = true;
      row.amount = depth;
    }
  };
  enable(m.space.mod, 0.1f);
  enable(m.delay.mod, 0.05f);
  enable(m.fx.mod, 0.1f);
  enable(m.filter.mod, 0.1f);
  for (auto& osc : m.osc) enable(osc.mod, 0.1f);
  if (patch == Plate) return;

  m.filter.type = FILT_TYPE_COMB;
  m.comp.shape = CSHAPE_MIN;
  for (auto& d : m.drum) d.trig_src = GATE_CLK;
  if (patch == Shimmer1) return;
  for (auto& send : m.space.shimmer_mix) send = 0.5f;
  if (patch == OscDrums) {
    m.osc[0].mult = 32;
    m.osc[0].div = 1;
    for (auto& d : m.drum) {
      d.trig_src = GATE_OSC1;
      d.div = 1;
      d.chance = 1.0f;
    }
  }
}

}  // namespace bench
