#include "phoenix_engine.h"

#include <cmath>

#include "dsp_math.h"

#include "audio_config.h"

namespace {

// shapeComp and foldTri live in model.h, beside the enum they switch on, so
// that the LOGIC page's sketch can run the same law it is drawing.

// How far the filter's bank can drag the cutoff at full travel.
constexpr float kFilterModOctaves = kOctavesFullScale;

// The oscillators' DC pole, for a step of kChaosStride samples: rows that are
// off have their mean kept warm at that rate rather than every sample.
constexpr float powInt(float x, int n) { return n <= 0 ? 1.0f : x * powInt(x, n - 1); }
constexpr float kDcStride = powInt(OscVoice::kDcCoeff, kChaosStride);

// 0…100 onto -1…+1. The halves are exact, so at RANGE 2 — the default — the
// full width of the step scale lands on the bus with nothing clamped off
// either end, and RANGE is a straight scaler either side of that.
inline float noteToBus(int8_t note) {
  constexpr float kPerNote =
      1.0f / (static_cast<float>(kSeqNoteMax - kSeqNoteMin) * 0.5f);
  return (static_cast<float>(note) - static_cast<float>(kSeqNoteMid)) * kPerNote;
}

}  // namespace

PhoenixEngine::PhoenixEngine(PhoenixModel& model, float sample_rate)
    : model_(model) {
  // Before anything can ask.
  buildGateTable();
  setSampleRate(sample_rate);
}

// Everything downstream takes its rate at init and derives its coefficients
// from it, so changing rate is the same work as building the engine -- which
// is why this is what the constructor calls rather than a second copy of it.
// It stops the sound: every delay line, filter state and reverb tail is built
// for the old rate and means nothing at the new one.
void PhoenixEngine::setSampleRate(float sample_rate) {
  sample_rate_ = sample_rate > 1.0f ? sample_rate : 22050.0f;
  inv_rate_ = 1.0f / sample_rate_;
  model_.sample_rate = sample_rate_;
  {
  for (int i = 0; i < 2; ++i) {
    chaos_[i].init(sample_rate_, 0x1234u + static_cast<uint32_t>(i) * 7919u);
    osc_[i].init(sample_rate_);
  }
  for (int i = 0; i < kDrumVoices; ++i) {
    drum_[i].init(sample_rate_, static_cast<uint8_t>(i),
                  0xBEEFu + static_cast<uint32_t>(i) * 2654435761u);
  }
  filter_.init(sample_rate_);
  for (int i = 0; i < kFuncGens; ++i) {
    func_[i].init(sample_rate_);
  }
  delay_.init(sample_rate_);
  dirt_.init(sample_rate_);
  dirt_r_.init(sample_rate_);
  fx_.init(sample_rate_);
  looper_.init(sample_rate_);
  space_.init(sample_rate_);
  // ~70ms, so a single-sample pulse is still visible on a 25fps panel.
  led_hold_samples_ = static_cast<int>(sample_rate_ * 0.07f);
  // IRON holds its gate open for a beat after each pulse. A gate source is an
  // instant; a tail needs a window.
  gate_hold_samples_ = static_cast<int>(sample_rate_ * 0.06f);
  }
}

PHX_HOT uint32_t PhoenixEngine::rng() {
  rng_state_ ^= rng_state_ << 13;
  rng_state_ ^= rng_state_ >> 17;
  rng_state_ ^= rng_state_ << 5;
  return rng_state_;
}

PHX_HOT float PhoenixEngine::randUnit() {
  return static_cast<float>(rng() >> 8) * (1.0f / 16777216.0f);
}

void PhoenixEngine::applyParams() {
  {
    dirt_.setMode(model_.dirt.mode);
    // Both of them. Only the left one was ever told, so the right channel
    // ran SOFT however the page was set: measured at BRUTAL with drive 75,
    // the right channel's level was identical to SOFT's to the digit.
    dirt_r_.setMode(model_.dirt.mode);
    looper_.setGlitchReverse(model_.glitch.reverse);
    looper_.setGlitchPitch(shimmerRatio(model_.glitch.pitch));
    grain_ratio_ = shimmerRatio(model_.grain.pitch);
    looper_.setGrainPitch(grain_ratio_);
    fx_.setMode(model_.fx.mode);
  }

  {
    // Tap times, levels and positions change slowly; only the modulated
    // scalars are worth touching per sample.
    const DelayState& dl = model_.delay;
    for (int i = 0; i < kDelayTaps; ++i) {
      delay_.setTap(i, dl.tap[i].time_ms, dl.tap[i].level, dl.tap[i].pan);
    }
  }

  {
    const SpaceState& sp = model_.space;
    space_.setMode(sp.mode);
    for (int i = 0; i < kShimmerCount; ++i) {
      space_.setShimmerMix(i, sp.shimmer_mix[i]);
    }
    space_.setShimmerAlgo(sp.shimmer_algo);
    space_.setDrive(sp.drive);
  }

  for (int i = 0; i < 2; ++i) {
    const Chaos& c = model_.chaos[i];
    chaos_[i].setMode(c.mode);
    chaos_[i].setSkew(c.skew);
    chaos_[i].setRunglerSteps(c.steps);
    chaos_[i].setRunglerDiv(c.clk_div);
    // Locked to the pulse, or free. One shape's worth of wander per ratio, so
    // "1:1" means the chaos core comes round once per pulse.
    float cp = c.sync.sync ? mainPeriodMs() : 0.0f;
    chaos_[i].setRate(cp > 0.0f ? 1000.0f / (cp * clockRatioValue(c.sync.ratio))
                                : c.rate);
    chaos_[i].setRunglerChance(c.chance);

    const Osc& o = model_.osc[i];
    osc_[i].setWave(o.wave);
    // C3 times a whole-number ratio, detuned by FINE in cents, then moved by
    // the global rate offset that carries both oscillators — and therefore the
    // machine's whole sense of time — together.
    float ratio = static_cast<float>(clampRatioTerm(o.mult)) /
                  static_cast<float>(clampRatioTerm(o.div));
    float hz = kRootHz * ratio *
               fineExp2(static_cast<float>(o.dtune) / 1200.0f + model_.rate_offset);
    osc_[i].setBaseHz(hz);
  }
  for (int i = 0; i < kDrumVoices; ++i) {
    const Drum& d = model_.drum[i];
    drum_[i].setParams(d.tune, d.decay, d.p3, d.p4, d.p5);
  }
  filter_.setType(model_.filter.type);
}

PHX_HOT void PhoenixEngine::publishBus() {
  bus_[SRC_CHA] = chaos_[0].out(model_.chaos[0].pick);
  bus_[SRC_CHB] = chaos_[1].out(model_.chaos[1].pick);
  bus_[SRC_OS1] = osc_[0].value();
  bus_[SRC_OS2] = osc_[1].value();
  bus_[SRC_SQ1] = seq_cv_[0];
  bus_[SRC_SQ2] = seq_cv_[1];
  bus_[SRC_CMP] = comp_out_;
  // The clock as a modulation source: a gate you can attenuvert, so the tempo
  // can open a filter or nudge a pitch without going through a trigger input.
  // In BENJOLIN mode the clock does not run and this reads as a flat -1.
  bus_[SRC_CLK] = clk_hold_ > 0 ? 1.0f : -1.0f;
  bus_[SRC_FN1] = func_[0].value();
  bus_[SRC_FN2] = func_[1].value();
}

// True if any live row is aimed at that destination -- so a stage whose mix
// reads zero but is being modulated upward is not skipped.
bool PhoenixEngine::anyModActive(const ModRow* rows, int count, uint8_t dest) {
  for (int i = 0; i < count; ++i) {
    if (rows[i].active() && rows[i].mode == dest) return true;
  }
  return false;
}

void PhoenixEngine::buildGateTable() {
  gate_table_mode_ = model_.machine_mode;
  // A gate the current mode does not have never fires, and a module waiting on
  // one is a module that has silently stopped -- a rungler frozen mid-pattern,
  // a drum that quit, and nothing on the panel to say why. Substituted here
  // rather than rewritten in the model, so the setting survives a trip to
  // BENJOLIN and comes back when you switch out of it.
  for (int g = 0; g < GATE_COUNT; ++g) {
    const uint8_t gate = static_cast<uint8_t>(g);
    gate_bit_[g] = gateHidden(gate, gate_table_mode_)
                       ? static_cast<uint8_t>(GATE_CMP_GT)
                       : gate;
  }
}

// One pass a sample, after the edges for this sample are known.
PHX_HOT void PhoenixEngine::measureGates() {
  ++now_;
  // One look at the word, then only at the bits that are in it.
  for (uint32_t e = edges_; e; e &= e - 1) {
    const int g = __builtin_ctz(e);
    const uint32_t gap = now_ - gate_last_[g];
    gate_last_[g] = now_;
    // Two pulses make a period; the first one only starts the clock.
    if (gap > 1 && gap < gap_max_) gate_period_[g] = static_cast<int>(gap);
  }
}

PHX_HOT float PhoenixEngine::gatePeriodMs(uint8_t gate_src) const {
  if (gate_src >= GATE_COUNT) return 0.0f;
  int n = gate_period_[gate_bit_[gate_src]];
  return n > 0 ? static_cast<float>(n) * 1000.0f * inv_rate_ : 0.0f;
}

PHX_HOT float PhoenixEngine::mainPeriodMs() const {
  // The clock if the mode has one, the comparator otherwise. A Benjolin has no
  // tempo, but it does have a pulse, and locking a delay to it is the same
  // idea -- which is the whole reason this is measured rather than computed.
  float p = modeHasClock(model_.machine_mode) ? gatePeriodMs(GATE_CLK) : 0.0f;
  if (p <= 0.0f) p = gatePeriodMs(GATE_CMP_GT);
  return p;
}

PHX_HOT void PhoenixEngine::tickClock() {
  edges_ &= ~((1u << GATE_CLK) | (1u << GATE_CLK_1) | (1u << GATE_CLK_2));

  // BENJOLIN has no clock. Held at rest rather than merely ignored, so
  // switching modes does not resume mid-bar from wherever it was left.
  if (!modeHasClock(model_.machine_mode) || !model_.playing) {
    clk_phase_ = 0.0f;
    model_.clock.step = 0;
    for (int i = 0; i < kClockDividers; ++i) clk_div_count_[i] = 0;
    return;
  }

  clk_phase_ += clk_inc_;
  if (clk_phase_ < 1.0f) return;

  // Subtract rather than zero: at 300 BPM a sixteenth is still 1100 samples, so
  // this never wraps twice, but keeping the remainder is what stops the tempo
  // being quantised to whole samples.
  clk_phase_ -= 1.0f;
  setEdge(GATE_CLK, true);
  clk_hold_ = led_hold_samples_;
  ++model_.clock.step;

  // The dividers count sixteenths and fire on the first of each group, so
  // DIV-1 at /4 lands on the beat rather than three sixteenths after it.
  for (int i = 0; i < kClockDividers; ++i) {
    int div = model_.clock.div[i];
    if (div < 1) div = 1;
    if (div > kClockDivMax) div = kClockDivMax;
    if ((clk_div_count_[i] % div) == 0) {
      setEdge(static_cast<uint8_t>(GATE_CLK_1 + i), true);
      clk_div_hold_[i] = led_hold_samples_;
    }
    if (++clk_div_count_[i] >= div) clk_div_count_[i] = 0;
  }
}

PHX_HOT void PhoenixEngine::tickSequencers() {
  if (!(edges_ & seq_gates_)) return;
  for (int v = 0; v < 2; ++v) {
    Seq& s = model_.seq[v];
    if (!gateEdge(s.clock_src)) continue;

    int div = clampRatioTerm(s.div);
    if ((++seq_div_count_[v] % div) != 0) continue;

    float chance = s.chance;
    float slew_target = 0.0f;
    int len = kSeqSteps;
    for (int i = 0; i < kSeqModRows; ++i) {
      const ModRow& m = s.mod[i];
      if (!m.active()) continue;
      switch (m.mode) {
        case DEST_CHANCE: chance += m.amount * bus_[m.src]; break;
        case DEST_SLEW:   slew_target += m.amount * bus_[m.src]; break;
        case DEST_LEN:    len += static_cast<int>(m.amount * bus_[m.src] * kSeqSteps); break;
        default: break;  // DEST_CV is applied per sample, not here
      }
    }
    if (len < 1) len = 1;
    if (len > kSeqSteps) len = kSeqSteps;
    if (chance < 0.0f) chance = 0.0f;
    if (chance > 1.0f) chance = 1.0f;

    if (randUnit() < chance) {
      switch (s.dir) {
        case DIR_REV:  seq_step_[v] = (seq_step_[v] + len - 1) % len; break;
        case DIR_RAND: seq_step_[v] = static_cast<int>(rng() % static_cast<uint32_t>(len)); break;
        default:       seq_step_[v] = (seq_step_[v] + 1) % len; break;
      }
    }
    s.step = seq_step_[v];
    // The pole that goes with it, worked out on the step that changes it
    // rather than on every sample until the next one.
    seq_slew_[v] =
        slew_target > 0.001f
            ? 1.0f - fineExp(-fastRecip(slew_target * 0.25f * sample_rate_ + 1.0f))
            : 0.0f;
  }
}

PHX_HOT void PhoenixEngine::tickDrums() {
  if (!(edges_ & drum_gates_)) return;
  for (int i = 0; i < kDrumVoices; ++i) {
    Drum& d = model_.drum[i];
    if (!gateEdge(d.trig_src)) continue;
    // With no global step counter, each voice divides its own incoming edges.
    int div = d.div > 0 ? d.div : 1;
    if ((++drum_count_[i] % div) != 0) continue;
    if (randUnit() >= d.chance) continue;
    drum_hold_[i] = led_hold_samples_;
    if (!d.mute) drum_[i].trigger(0.9f);
  }
}


// --- the chain, one method per stage ---------------------------------------
//
// Extracted from one fixed sequence inside render() so the order can be a
// setting. Each takes the running stereo pair in place.
//
// They share a convention the fixed chain had already settled into: the dry
// path stays stereo and the wet one is computed from the mono sum. That is
// what lets any of them sit after any other without collapsing what an earlier
// stage panned -- put SPACE first and DELAY second and the reverb's stereo
// still survives the delay.

PHX_HOT void PhoenixEngine::stageDirt(float* l, float* r) {
  const DirtState& dt = model_.dirt;
  if (params_due_) {
  float drv = dt.drive, cru = dt.crush, dwn = dt.down, dmix = dt.mix;
  float wid = dt.width;
  for (int i = 0; i < kDirtModRows; ++i) {
    const ModRow& m = dt.mod[i];
    if (!m.active()) continue;
    float v = m.amount * bus_[m.src];
    switch (m.mode) {
      case DIDEST_CRUSH: cru += v; break;
      case DIDEST_DOWN:  dwn += v; break;
      case DIDEST_MIX:   dmix += v; break;
      case DIDEST_WIDTH: wid += v; break;
      default:           drv += v; break;
    }
  }
  // Two instances, one per channel. A distortion is a transfer function rather
  // than a send, so there is no mono wet to mix in: run it on the sum and both
  // channels come out identical, which would silently mono the signal the
  // moment DIRT is moved after anything that made it stereo.
  // WIDTH drives the two channels by different amounts. Symmetric about what
  // the dial says, so turning it up spreads the sound rather than tilting it,
  // and at zero the two are the same number and the output is mono-safe.
  float w = clamp01(wid);
  float dl = drv * (1.0f + w * 0.55f);
  float dr = drv * (1.0f - w * 0.55f);
  dirt_.setDrive(dl);    dirt_.setCrush(cru);
  dirt_.setDownsample(dwn); dirt_.setMix(dmix);
  // Both channels the same going in, and both driven the same: then the second
  // instance is going to work out the first one's answer. Known from the chain
  // rather than by comparing the samples, because a stereo signal's channels
  // cross all the time and a crossing is not a reason to swap states.
  const bool twin = dirt_mono_in_ && w <= 0.0f;
  if (dirt_twin_ && !twin) dirt_r_ = dirt_;   // pick up where the left one is
  dirt_twin_ = twin;
  if (!twin) {
    dirt_r_.setDrive(dr);  dirt_r_.setCrush(cru);
    dirt_r_.setDownsample(dwn); dirt_r_.setMix(dmix);
  }
  }
  *l = dirt_.process(*l);
  *r = dirt_twin_ ? *l : dirt_r_.process(*r);
}

PHX_HOT void PhoenixEngine::stageFx(float* l, float* r) {
  const FxState& fx = model_.fx;
  if (params_due_) {
  float rate = fx.rate, depth = fx.depth, feed = fx.feedback, fmix = fx.mix;
  for (int i = 0; i < kFxModRows; ++i) {
    const ModRow& m = fx.mod[i];
    if (!m.active()) continue;
    float v = m.amount * bus_[m.src];
    switch (m.mode) {
      case FDEST_DEPTH: depth += v; break;
      case FDEST_FEED:  feed += v; break;
      case FDEST_MIX:   fmix += v; break;
      default:          rate += v; break;
    }
  }
  fx_mix_ = clamp01(fmix);
  // The sweep, locked or free. Same rule as everywhere else: a ratio to the
  // pulse the machine already has, measured rather than assumed.
  float fp = fx.sync.sync ? mainPeriodMs() : 0.0f;
  fx_.setRate(fp > 0.0f ? 1000.0f * fastRecip(fp * clockRatioValue(fx.sync.ratio))
                        : rate);
  fx_.setDepth(depth);
  fx_.setFeedback(feed);
  // Its own mix is bypassed and done here instead, against the incoming
  // stereo: Fx::process mixes against the mono it was handed, which was right
  // when nothing upstream of it could be stereo and is not any more.
  fx_.setMix(1.0f);
  }
  // Skipped entirely when it is off, which is what Fx::process used to do for
  // itself before the mix moved out here. Not just a saving: a flanger's line
  // should be cold when you turn it up, not full of whatever went past while
  // it was down.
  const float m01 = fx_mix_;
  if (m01 <= 0.0f) return;
  float wl = 0.0f, wr = 0.0f;
  fx_.process((*l + *r) * 0.5f, &wl, &wr);
  *l = *l * (1.0f - m01) + wl * m01;
  *r = *r * (1.0f - m01) + wr * m01;
}

PHX_HOT void PhoenixEngine::stageLoop(float* l, float* r, bool* written) {
  // One recorder, two readers, running whether or not either is switched on --
  // so turning one up replays audio that is already there rather than a second
  // of silence. GLITCH and GRAIN are one chain stage for the same reason they
  // are one routing entry: they cannot be on opposite sides of their own
  // buffer.
  if (!*written) {
    looper_.write(*l, *r);
    *written = true;
  }
  if (glitch_live_) {
    const GlitchState& gl = model_.glitch;
    if (params_due_) {
    float len = gl.len_ms, ch = gl.chance, gmix = gl.mix;
    for (int i = 0; i < kGlitchModRows; ++i) {
      const ModRow& m = gl.mod[i];
      if (!m.active()) continue;
      float v = m.amount * bus_[m.src];
      switch (m.mode) {
        case GDEST_CHANCE: ch += v; break;
        case GDEST_MIX:    gmix += v; break;
        case GDEST_PITCH:  break;    // a list, not a number to add to
        default:           len += v * 200.0f; break;
      }
    }
    glitch_len_ = len;
    glitch_chance_ = clamp01(ch);
    glitch_mix_ = clamp01(gmix);
    }
    const bool edge = gateEdge(gl.gate_src);
    // How far apart this gate's pulses are, measured rather than told. That is
    // what SYNC follows: one repeat exactly filling the gap between triggers.
    if (edge) {
      if (glitch_gap_ > 0) glitch_period_ = glitch_gap_;
      glitch_gap_ = 0;
    }
    ++glitch_gap_;
    if (edge || params_due_) {
      float len = glitch_len_;
      if (gl.sync && glitch_period_ > 0) {
        // The measured gap, times whatever fraction of it was asked for. One to
        // one is a repeat exactly filling the gate; a half is two repeats in it,
        // and four is a slice that outlasts four triggers.
        len = static_cast<float>(glitch_period_) * 1000.0f * inv_rate_ *
              clockRatioValue(gl.ratio);
      }
      looper_.setGlitchLength(len);
    }
    const bool take = edge && randUnit() < glitch_chance_;
    float wl, wr;
    looper_.glitch(edge, take, &wl, &wr);
    // Only while something is actually being repeated. The looper records a
    // mono sum, and when it is not repeating it hands back that sum -- so
    // crossfading to it at any mix quietly collapsed the stereo and delayed
    // everything by a sample, for an effect that was doing nothing. At CHANCE
    // zero, where the answer is always "no repeat", GLITCH is now bit for bit
    // the signal that went in.
    //
    // It also makes MIX mean the right thing: how much of the *repeat* you
    // hear, not how much of a looper that is mostly echoing its own input.
    if (looper_.glitchArmed()) {
      const float m01 = glitch_mix_;
      *l = *l * (1.0f - m01) + wl * m01;
      *r = *r * (1.0f - m01) + wr * m01;
    }
  }
  if (grain_live_) {
    const GrainState& gr = model_.grain;
    if (params_due_) {
    float size = gr.size_ms, den = gr.density, spr = gr.spread, gmix = gr.mix;
    float pitch_oct = 0.0f;
    for (int i = 0; i < kGrainModRows; ++i) {
      const ModRow& m = gr.mod[i];
      if (!m.active()) continue;
      float v = m.amount * bus_[m.src];
      switch (m.mode) {
        case GRDEST_DENSITY: den += v; break;
        case GRDEST_SPREAD:  spr += v; break;
        case GRDEST_MIX:     gmix += v; break;
        // An interval and a half either way, continuously -- the page's PITCH
        // is a list of named intervals, and this bends between them.
        case GRDEST_PITCH:   pitch_oct += v * 1.5f; break;
        default:             size += v * 100.0f; break;
      }
    }
    looper_.setGrainPitch(grain_ratio_ * fastExp2(pitch_oct));
    float grp = gr.sync.sync ? mainPeriodMs() : 0.0f;
    if (grp > 0.0f) size = grp * clockRatioValue(gr.sync.ratio);
    looper_.setGrainSize(size);
    looper_.setGrainDensity(den);
    looper_.setGrainSpread(spr);
    grain_mix_ = clamp01(gmix);
    }
    float wl, wr;
    looper_.grain(&wl, &wr);
    const float m01 = grain_mix_;
    *l = *l * (1.0f - m01) + wl * m01;
    *r = *r * (1.0f - m01) + wr * m01;
  }
}

PHX_HOT void PhoenixEngine::stageDelay(float* l, float* r) {
  const DelayState& dl = model_.delay;
  const float mono = (*l + *r) * 0.5f;
  if (params_due_) {
  float octaves = 0.0f, feed = dl.feedback, damp = dl.damp, mix = dl.mix;
  for (int i = 0; i < kDelayModRows; ++i) {
    const ModRow& m = dl.mod[i];
    if (!m.active()) continue;
    float v = m.amount * bus_[m.src];
    switch (m.mode) {
      case DDEST_FEED: feed += v; break;
      case DDEST_DAMP: damp += v; break;
      case DDEST_MIX:  mix += v; break;
      // Summed here, exponentiated once below: modulating a delay time is a
      // tape speed change and tape speed is a ratio, but four rows multiplying
      // is four exp2 calls for what one can answer.
      default:         octaves += v; break;
    }
  }
  // Sync scales the whole pattern rather than moving each tap: the taps keep
  // the spacing you gave them and the first one lands on the ratio, which is
  // what a delay pattern is -- a shape, at a tempo.
  float scale = octaves == 0.0f ? 1.0f : fastExp2(octaves);
  float dp = dl.sync.sync ? mainPeriodMs() : 0.0f;
  if (dp > 0.0f && dl.tap[0].time_ms > 1.0f) {
    scale *= dp * clockRatioValue(dl.sync.ratio) * fastRecip(dl.tap[0].time_ms);
  }
  delay_.setTimeScale(scale);
  delay_.setFeedback(feed);
  delay_.setDamp(damp);
  delay_mix_ = clamp01(mix);
  }
  float wl = 0.0f, wr = 0.0f;
  delay_.process(mono, &wl, &wr);
  const float m01 = delay_mix_;
  *l = *l * (1.0f - m01) + wl * m01;
  *r = *r * (1.0f - m01) + wr * m01;
}

PHX_HOT void PhoenixEngine::stageSpace(float* l, float* r) {
  const SpaceState& sp = model_.space;
  if (params_due_) {
  float size = sp.size, decay = sp.decay, damp = sp.damp, mix = sp.mix;
  for (int i = 0; i < kSpaceModRows; ++i) {
    const ModRow& m = sp.mod[i];
    if (!m.active()) continue;
    float v = m.amount * bus_[m.src];
    switch (m.mode) {
      case SPDEST_DECAY: decay += v; break;
      case SPDEST_DAMP:  damp += v; break;
      case SPDEST_MIX:   mix += v; break;
      default:           size += v; break;
    }
  }
  space_.setSize(size);
  space_.setDecay(decay);
  space_.setDamp(damp);
  space_mix_ = clamp01(mix);
  }
  // A gate source is an instant, not a duration, so IRON holds it open for a
  // fixed window -- otherwise the tail would be shut before it started.
  //
  // NONE is not a source that never fires; it is no gate at all, and the tail
  // simply stays open. That turns IRON from a gated reverb into a short bright
  // one, which is a thing worth being able to ask for.
  const bool ungated = sp.gate_src == kGateNone;
  const bool edge = ungated ? false : gateEdge(sp.gate_src);
  float wl = 0.0f, wr = 0.0f;
  space_.process((*l + *r) * 0.5f, ungated || edge || space_gate_hold_ > 0,
                 &wl, &wr);
  if (edge) space_gate_hold_ = gate_hold_samples_;
  else if (space_gate_hold_ > 0) --space_gate_hold_;
  const float m01 = space_mix_;
  *l = *l * (1.0f - m01) + wl * m01;
  *r = *r * (1.0f - m01) + wr * m01;
}

// What the panel says, settled once a block. See the note beside the fields.
PHX_HOT void PhoenixEngine::settleBlock() {
  if (gate_table_mode_ != model_.machine_mode) buildGateTable();
  gap_max_ = static_cast<uint32_t>(sample_rate_) * 30u;

  clocked_ = modeHasClock(model_.machine_mode);
  if (clocked_) {
    float bpm = model_.clock.bpm;
    if (bpm < kBpmMin) bpm = kBpmMin;
    if (bpm > kBpmMax) bpm = kBpmMax;
    clk_inc_ = clockHz(bpm) * inv_rate_;
  } else {
    // BENJOLIN has no clock. Held at rest rather than merely ignored, so
    // switching modes does not resume mid-bar from wherever it was left.
    edges_ &= ~((1u << GATE_CLK) | (1u << GATE_CLK_1) | (1u << GATE_CLK_2));
    clk_phase_ = 0.0f;
    clk_hold_ = 0;
    model_.clock.step = 0;
    for (int i = 0; i < kClockDividers; ++i) clk_div_count_[i] = 0;
  }

  for (int i = 0; i < PhoenixModel::INST_COUNT; ++i) {
    route_[i] = static_cast<uint8_t>(route(i));
  }

  // --- the modulation rows that are doing something ------------------------
  for (int v = 0; v < 2; ++v) {
    const Osc& o = model_.osc[v];
    osc_gain_[v] = o.mute ? 0.0f : o.level * 0.34f;
    int n = 0;
    osc_ac_[v] = 0;
    for (int i = 0; i < kOscModRows; ++i) {
      const ModRow& m = o.mod[i];
      // A bypassed row keeps its amount for when it comes back, so the engine
      // reads through active() rather than the amount alone.
      if (!m.active()) continue;
      osc_rows_[v][n].amount = m.amount;
      osc_rows_[v][n].mode = m.mode;
      osc_rows_[v][n].row = static_cast<uint8_t>(i);
      osc_src_[v][n] = m.src;
      if (m.mode == MOD_FM_AC) osc_ac_[v] |= static_cast<uint8_t>(1u << i);
      ++n;
    }
    osc_count_[v] = n;
  }

  comp_gain_ = model_.comp.mute ? 0.0f : model_.comp.level * 0.22f;
  comp_count_ = 0;
  for (int i = 0; i < kCompModRows; ++i) {
    const ModRow& m = model_.comp.mod[i];
    // active(), not just a non-zero amount: SPACE bypasses a row while
    // keeping its setting, and every other bank in the engine honours that.
    // This one did not, so a switched-off row went on modulating — and in
    // BENJOLIN mode, where its source is hidden, it did so invisibly.
    if (!m.active()) continue;
    comp_rows_[comp_count_++] = {m.amount, static_cast<uint8_t>(m.src), m.mode};
  }

  // Muted, or with the fader down: nothing outside the filter reads it -- not
  // a trace, not a bus source, only the mix at the end -- so there is nothing
  // to compute. Same bargain the effect stages take: the resonant tail is lost
  // on the way in and starts again from the noise seed on the way out, which
  // reaches full amplitude in 95 ms.
  filter_live_ = !model_.filter.mute && model_.filter.level > 0.0f;
#if PHX_NO_FILTER
  filter_live_ = false;
#endif

  seq_gates_ = 0;
  drum_gates_ = 0;
  for (int i = 0; i < kDrumVoices; ++i) {
    drum_gain_[i] = model_.drum[i].mute ? 0.0f : model_.drum[i].level * 0.8f;
#if PHX_NO_DRUMS
    drum_gain_[i] = 0.0f;
#endif
    drum_gates_ |= gateMask(model_.drum[i].trig_src);
  }

  if (clocked_) {
    for (int v = 0; v < 2; ++v) {
      const Seq& s = model_.seq[v];
      seq_gates_ |= gateMask(s.clock_src);
      seq_count_[v] = 0;
      for (int i = 0; i < kSeqModRows; ++i) {
        const ModRow& m = s.mod[i];
        if (m.mode != DEST_CV || !m.active()) continue;
        seq_rows_[v][seq_count_[v]++] = {m.amount, static_cast<uint8_t>(m.src),
                                         m.mode};
      }
    }
    for (int i = 0; i < kFuncGens; ++i) {
      const FuncState& f = model_.func[i];
      func_[i].setShape(f.shape);
      func_[i].setSlope(f.slope);
      func_[i].setSmooth(f.smooth);
      // Locked to the clock when it is a clock that starts it, free
      // otherwise. A shape that is supposed to land with the music should be
      // set in ratios rather than in hertz, and doing the division in your
      // head is not a feature.
      float func_hz = f.rate;
      if (gateIsClock(f.gate_src)) {
        const float gate_hz = clockHz(model_.clock.bpm) /
                              gateSixteenths(f.gate_src, model_.clock.div);
        func_hz = gate_hz / clockRatioValue(f.ratio);
      }
      func_[i].setRate(func_hz);
      func_[i].setMode(f.mode);
      // In CYCLE the gate only restarts the shape -- but a shape asked to last
      // three pulses cannot be restarted every pulse and still be three long.
      // Measured before this: at x3 the generator never once reached its peak.
      // So the restart lands on every ceil(ratio)th pulse, and the shape gets
      // the length it was asked for. Below 1:1 it runs several times per pulse
      // and every pulse realigns it, which is what you want there.
      const int every = static_cast<int>(clockRatioValue(f.ratio) + 0.999f);
      func_every_[i] = every < 1 ? 1 : every;
      // Capture on the audio clock, not the 25-fps screen clock. The phase is
      // chosen so roughly four complete shapes fill the 288-pixel trace.
      func_trace_inc_[i] = func_hz * static_cast<float>(kFuncTraceSamples) *
                           0.25f * inv_rate_;
    }
  }

  // --- the chain -----------------------------------------------------------
  // Nothing audible, nothing computed.
  //
  // Every stage ran at full cost whatever its mix, which on a desktop is
  // invisible and on this part is most of the budget: a reverb nobody can hear
  // was costing exactly as much as one they can. The tail is lost when the mix
  // goes to zero and starts again from silence when it comes back, which is
  // the price and is worth it.
  const auto live = [](float mix, const ModRow* rows, int count, uint8_t dest) {
    return mix > 0.0f || anyModActive(rows, count, dest);
  };
  glitch_live_ = live(model_.glitch.mix, model_.glitch.mod, kGlitchModRows, GDEST_MIX);
  grain_live_ = live(model_.grain.mix, model_.grain.mod, kGrainModRows, GRDEST_MIX);
  stage_live_[ENTRY_DIRT] = live(model_.dirt.mix, model_.dirt.mod, kDirtModRows, DIDEST_MIX);
  stage_live_[ENTRY_FX] = live(model_.fx.mix, model_.fx.mod, kFxModRows, FDEST_MIX);
  stage_live_[ENTRY_GLITCH] = glitch_live_ || grain_live_;
  stage_live_[ENTRY_DELAY] = live(model_.delay.mix, model_.delay.mod, kDelayModRows, DDEST_MIX);
  stage_live_[ENTRY_SPACE] = live(model_.space.mix, model_.space.mod, kSpaceModRows, SPDEST_MIX);
#if PHX_NO_EFFECTS
  for (int i = 0; i < kChainStages; ++i) stage_live_[i] = false;
#endif
  // Every voice joins both channels equally, so the pair stays one signal until
  // something other than DIRT has touched it.
  dirt_mono_in_ = true;
  bool before_dirt = true;
  for (int pos = 0; pos < kChainStages; ++pos) {
    const uint8_t fx = chainAt(pos);
    chain_[pos] = fx;
    if (fx == ENTRY_DIRT) before_dirt = false;
    else if (before_dirt && stage_live_[fx]) dirt_mono_in_ = false;
  }
}

// The readouts. The panel redraws twenty-five times a second and a block is a
// ninetieth of one, so once a block is as live as anyone can see.
PHX_HOT void PhoenixEngine::publishBlock(size_t frames) {
  const int n = static_cast<int>(frames);
  for (int v = 0; v < 2; ++v) {
    model_.osc[v].out = osc_[v].value();
    model_.osc[v].phase = osc_[v].phase();
    Chaos& c = model_.chaos[v];
    for (int o = 0; o < 3; ++o) c.out[o] = chaos_[v].out(o);
    if (c.mode == CHAOS_RUNGLER) c.rung_bits = chaos_[v].registerBits();
  }
  model_.comp.a = comp_a_;
  model_.comp.b = comp_b_;
  model_.comp.a_gt_b = comp_gt_;
  // Nothing has crossed in two seconds: it really is stopped, say so.
  if (edge_gap_ > static_cast<int>(sample_rate_ * 2.0f)) model_.comp_hz = 0.0f;

  // Holds, so single-sample pulses are visible.
  model_.clock.beat = clk_hold_ > 0;
  for (int i = 0; i < kClockDividers; ++i) {
    clk_div_hold_[i] = clk_div_hold_[i] > n ? clk_div_hold_[i] - n : 0;
    model_.clock.div_out[i] = clk_div_hold_[i] > 0;
  }
  for (int i = 0; i < kDrumVoices; ++i) {
    drum_hold_[i] = drum_hold_[i] > n ? drum_hold_[i] - n : 0;
    model_.drum[i].live = drum_hold_[i] > 0;
  }
  if (clocked_) {
    for (int v = 0; v < 2; ++v) {
      // The readout stays normalised, so the bar shows the pattern's shape
      // rather than pinning as soon as RANGE opens up.
      const Seq& s = model_.seq[v];
      model_.seq[v].out =
          clamp1(noteToBus(s.notes()[seq_step_[v] & (kSeqSteps - 1)])) * 0.5f + 0.5f;
    }
  }
  if (glitch_live_) {
    model_.glitch.live_ms = looper_.glitchLengthMs();
    model_.glitch.live = looper_.glitchArmed() && glitch_mix_ > 0.0f;
  }
}

// The function generators. Only where the mode has them.
PHX_HOT void PhoenixEngine::tickFuncs() {
  for (int i = 0; i < kFuncGens; ++i) {
    FuncState& f = model_.func[i];
    // A level, not an edge. AR has to know the gate is still held, not only
    // that it once started -- so the gate sources are held open for a window
    // the same way IRON's is, since every one of them is an instant.
    bool pulse = false;
    if (f.gate_src != kGateNone) {
      pulse = gateEdge(f.gate_src);
      if (pulse) func_hold_[i] = gate_hold_samples_;
      else if (func_hold_[i] > 0) --func_hold_[i];
    } else {
      func_hold_[i] = 0;
    }
    bool pass = func_hold_[i] > 0;
    // See func_every_ in settleBlock for why a pulse does not always restart it.
    if (f.mode == FUNC_CYCLE && f.gate_src != kGateNone) {
      if (pulse) ++func_pulse_[i];
      if (func_every_[i] > 1) pass = pass && (func_pulse_[i] % func_every_[i] == 0);
    }
    func_[i].setGate(pass);
    func_[i].process(1);
    f.out = func_[i].value();
    f.gate = func_hold_[i] > 0;

    func_trace_phase_[i] += func_trace_inc_[i];
    while (func_trace_phase_[i] >= 1.0f) {
      func_trace_phase_[i] -= 1.0f;
      const uint16_t at = f.trace_pos;
      f.trace[at] = f.out;
      f.gate_trace[at] = f.gate ? 1 : 0;
      f.trace_pos = static_cast<uint16_t>(at + 1 >= kFuncTraceSamples ? 0 : at + 1);
    }
  }
}

// What each sequencer is putting on the bus this sample.
PHX_HOT void PhoenixEngine::tickSequencerCv() {
  for (int v = 0; v < 2; ++v) {
    const Seq& s = model_.seq[v];
    const int8_t note = s.notes()[seq_step_[v] & (kSeqSteps - 1)];
    // Bounded by RANGE itself — not by the bus rail, and not by a distant
    // fixed ceiling. RANGE is precisely what this sequencer is allowed to
    // swing, so it is the right limit: at the default 2 it is exactly the
    // old ±1, and a wider setting widens it, which was the point.
    //
    // A far-away ceiling was wrong twice over. SEQ-1 and SEQ-2 modulate each
    // other's CV, so with nothing near to stop it the pair compounds until
    // it pins at the ceiling — which dragged the comparator's B input to
    // -7.7, froze A>B on, and left the machine silent.
    const float span = static_cast<float>(s.range) * (1.0f / kOctavesFullScale);
    float target = note < 0 ? seq_cv_[v] : noteToBus(note) * span;
    // Rows aimed at CV sum straight into the output, which is what makes an
    // audio-rate oscillator on this bank a stepped waveshaper.
    for (int i = 0; i < seq_count_[v]; ++i) {
      target += seq_rows_[v][i].amount * bus_[seq_rows_[v][i].src];
    }
    float cv = seq_slew_[v] > 0.0f
                   ? seq_cv_[v] + (target - seq_cv_[v]) * seq_slew_[v]
                   : target;
    if (cv > span) cv = span;
    if (cv < -span) cv = -span;
    seq_cv_[v] = cv;
  }
}

// The Benjolin runs its PWM through a resonant filter swept by the rungler,
// and that is where its voice comes from. Cutoff and resonance are both CV
// destinations, so the bank decides which each row drives.
PHX_HOT void PhoenixEngine::tickFilter(float* stage) {
  const FilterState& f = model_.filter;
  if (params_due_) {
    float octaves = 0.0f;
    float res_mod = 0.0f;
    float field_mod = 0.0f;
    for (int i = 0; i < kFilterModRows; ++i) {
      const ModRow& m = f.mod[i];
      if (!m.active()) continue;
      if (m.mode == FDEST_RES) res_mod += m.amount * bus_[m.src];
      else if (m.mode == FDEST_MODE) field_mod += m.amount * bus_[m.src];
      else octaves += m.amount * bus_[m.src] * kFilterModOctaves;
    }
    // 20 Hz to about 8 kHz across the knob, then the modulation on top.
    float base = 20.0f * fastExp2(f.freq * 8.6f);
    filter_.setCutoff(base * fastExp2(octaves));
    float res = f.res + res_mod;
    filter_.setResonance(res < 0.0f ? 0.0f : (res > 1.0f ? 1.0f : res));
    // The same dial as a position rather than a frequency. VOWEL travels
    // through five vowels rather than tuning to a pitch, and the modulation
    // has to reach it the same way it reaches the cutoff -- so the octaves
    // are converted back into a fraction of the dial's travel.
    filter_.setTune(f.freq + octaves * (1.0f / 8.6f));
    // The one modulation that lands on a different kind of control
    // depending on which filter is listening: a sweep on MORPH, and a step
    // between four discrete things on the other six. Wrapped rather than
    // clamped, so a slow ramp keeps cycling through the voices instead of
    // parking on the last one.
    if (f.type == FILT_TYPE_MORPH) {
      filter_.setMorph(f.morph + field_mod);
      filter_.setMode(f.mode);
    } else {
      int m = f.mode + static_cast<int>(field_mod * FILT_MODE_COUNT);
      m %= FILT_MODE_COUNT;
      if (m < 0) m += FILT_MODE_COUNT;
      filter_.setMode(static_cast<uint8_t>(m));
    }
  }

  float in = 0.0f;
  switch (f.input) {
    case FILT_IN_OSC1: in = osc_[0].value(); break;
    case FILT_IN_OSC2: in = osc_[1].value(); break;
    case FILT_IN_BOTH: in = (osc_[0].value() + osc_[1].value()) * 0.5f; break;
    // Nothing patched in: with the resonance up the filter is the
    // source, and FREQ plus the mod bank are playing it.
    case FILT_IN_NONE: in = 0.0f; break;
    default:           in = comp_out_; break;
  }
  stage[route_[PhoenixModel::INST_FILTER]] += filter_.process(in) * f.level * 0.5f;
}

PHX_HOT void PhoenixEngine::render(int16_t* out, size_t frames) {
  applyParams();
  settleBlock();

  if (!model_.playing) {
    for (size_t n = 0; n < frames * kChannels; ++n) out[n] = 0;
    return;
  }

  const float master = model_.master;
  const uint8_t comp_shape = model_.comp.shape;
  const float comp_offset = model_.comp.offset;
  const float comp_drive = model_.comp.drive;

  for (size_t n = 0; n < frames; ++n) {
    // Effect coefficients recompute on one sample in kParamStride; see there.
    params_due_ = --param_countdown_ <= 0;
    if (params_due_) param_countdown_ = kParamStride;

#if PHX_TEST_LEVEL == 1
    // One oscillator and the plumbing, nothing else. Measured at 17%, which is
    // what says the rest is worth optimising rather than the part being too
    // small for the job.
    {
      float v = osc_[0].process(nullptr, 0);
      int16_t s16 = static_cast<int16_t>(clamp1(v) * 12000.0f);
      out[n * kChannels] = s16;
      out[n * kChannels + 1] = s16;
      continue;
    }
#endif

    // --- chaos, at a fraction of the sample rate ---------------------------
    if (--chaos_countdown_ <= 0) {
      chaos_countdown_ = kChaosStride;
      for (int i = 0; i < 2; ++i) {
        if (!model_.chaos[i].freeze) chaos_[i].process(kChaosStride);
        // The oscillators' idle rows, on the same slow step.
        for (int k = 0; k < kOscModRows; ++k) {
          if ((osc_ac_[i] >> k) & 1u) continue;
          osc_[i].trackDc(k, bus_[model_.osc[i].mod[k].src], kDcStride);
        }
      }
    }

    // Every gate's period, before anything asks for one.
    measureGates();

#if PHX_TEST_LEVEL != 2 && !PHX_NO_FUNC
    // Before the bus is published, because everything downstream reads them
    // from it this sample rather than the last one.
    if (clocked_) tickFuncs();
#endif

    publishBus();

#if PHX_TEST_LEVEL != 2 && !PHX_NO_SEQ
    if (clocked_) tickSequencerCv();
#endif

    // --- oscillators -------------------------------------------------------
    // Both read the bus published above, so cross-modulation sees the other
    // oscillator delayed by one sample. That one-sample loop is what makes
    // mutual FM stable rather than algebraic.
    // One accumulator per entry point rather than one summed voice. Each
    // stage adds in whatever joins there before it runs, so a voice that
    // joins late skips everything upstream — see FxEntry in model.h for why
    // it is an entry point and not a per-effect mask.
    float stage[ENTRY_COUNT] = {0.0f};
    bool high[2];
    for (int v = 0; v < 2; ++v) {
      ModInput* rows = osc_rows_[v];
      const int count = osc_count_[v];
      for (int i = 0; i < count; ++i) rows[i].value = bus_[osc_src_[v][i]];
      const float s = osc_[v].process(rows, count);
      stage[route_[PhoenixModel::INST_OSC1 + v]] += s * osc_gain_[v];
      // Rising edge of each oscillator's square — the zero crossing, whatever
      // wave is selected, so the trigger does not vanish when you change shape.
      high[v] = s > 0.0f;
      setEdge(static_cast<uint8_t>(GATE_OSC1 + v), high[v] && !osc_prev_[v]);
      osc_prev_[v] = high[v];
    }

    // --- runglers ----------------------------------------------------------
    // Each chaos core in RUNGLER mode is clocked by one oscillator and fed by
    // the other, mirrored, so A and B are different runglers rather than two
    // copies of one. Every sample: an audio-rate clock has edges inside the
    // chaos stride.
    // Cleared every sample: a rungler that is frozen or in another mode has no
    // clock to offer, and a stale edge here would fire a drum forever.
    edges_ &= ~((1u << GATE_RUNG_A) | (1u << GATE_RUNG_B));
    for (int r = 0; r < 2; ++r) {
      const Chaos& c = model_.chaos[r];
      if (c.mode != CHAOS_RUNGLER || c.freeze) continue;
      // Data is always the other oscillator's square. That is the benjolin
      // article and it is not a setting: the register's contents come from the
      // ratio between the two oscillators, which is why a groove you tune in
      // stays tuned in.
      const bool data_high = high[r == 0 ? 1 : 0];
      bool shifted;
      if (c.clk_src == GATE_OSC1 || c.clk_src == GATE_OSC2) {
        // The oscillator path takes a level rather than an edge, because x2
        // clocks on both edges of the square and a one-sample pulse has only
        // one. Everything else has to go through the edge path.
        shifted = chaos_[r].tickRungler(high[c.clk_src == GATE_OSC1 ? 0 : 1],
                                        data_high);
      } else {
        // Its own edges would be a loop with nothing in it, so a rungler
        // cannot clock itself. gateEdge would return last sample's value here
        // and the register would free-run at the sample rate.
        uint8_t src = c.clk_src;
        if (src == (r == 0 ? GATE_RUNG_A : GATE_RUNG_B)) src = GATE_CMP_GT;
        shifted = chaos_[r].tickRunglerEdge(gateEdge(src), data_high);
      }
      if (shifted) setEdge(static_cast<uint8_t>(GATE_RUNG_A + r), true);
    }

    // --- comparator: the only time base ------------------------------------
    float offset = comp_offset;
    float drive = comp_drive;
    for (int i = 0; i < comp_count_; ++i) {
      const LiveRow& m = comp_rows_[i];
      const float v = m.amount * bus_[m.src];
      if (m.mode == CDEST_DRIVE) drive += v;
      else offset += v;
    }
    const float a = osc_[0].value();
    const float b = osc_[1].value() + offset;
    const bool gt = a > b;
    const bool rose = gt && !comp_gt_;
    setEdge(GATE_CMP_GT, rose);
    setEdge(GATE_CMP_LT, !gt && comp_gt_);
    comp_gt_ = gt;
    // The comparison above is untouched by the shaper below, on purpose: those
    // two edges are the whole machine's clock.
    comp_out_ = shapeComp(a, b, comp_shape, drive);
    // The trace on the COMP page draws the threshold from these.
    comp_a_ = a;
    comp_b_ = b;

    if (rose) {
      if (edge_gap_ > 0) {
        const float hz = sample_rate_ * fastRecip(static_cast<float>(edge_gap_));
        // Light smoothing, or the readout is unreadable once the comparator
        // starts flipping irregularly — which is most of the time.
        model_.comp_hz += (hz - model_.comp_hz) * 0.25f;
      }
      edge_gap_ = 0;
      ++model_.step_counter;
    }
    ++edge_gap_;

    // Everything downstream hangs off those two edges -- and, in ADVANCED
    // mode, off the clock as well.
    if (clocked_) {
      tickClock();
      tickSequencers();
      tickDrums();
      if (clk_hold_ > 0) --clk_hold_;
    }

    stage[route_[PhoenixModel::INST_COMP]] += comp_out_ * comp_gain_;

#if PHX_TEST_LEVEL == 2
    // The basic Benjolin and nothing else: two oscillators cross-modulating
    // through the bus, the rungler, and the comparator they clock. No filter,
    // no drums, no effects -- the next floor up from level 1.
    {
      int16_t s16 = static_cast<int16_t>(clamp1(comp_out_) * 12000.0f);
      out[n * kChannels] = s16;
      out[n * kChannels + 1] = s16;
      continue;
    }
#endif

    if (filter_live_) tickFilter(stage);

    if (clocked_) {
      for (int i = 0; i < kDrumVoices; ++i) {
        if (drum_gain_[i] <= 0.0f) continue;
        stage[route_[PhoenixModel::INST_KIK + i]] +=
            drum_[i].process() * drum_gain_[i];
      }
    }

    // --- the effect chain ---------------------------------------------------
    // Walked in the order the panel says rather than written out in one fixed
    // sequence. Each stage takes the running stereo pair and hands it back, and
    // the voices routed to a stage join immediately before it — so a voice
    // still meets the effect it named, wherever that effect has been moved to.
    float l = 0.0f, r = 0.0f;
    bool looper_written = false;
    for (int pos = 0; pos < kChainStages; ++pos) {
      const uint8_t fx = chain_[pos];
      l += stage[fx];
      r += stage[fx];
      if (!stage_live_[fx]) continue;
      switch (fx) {
        case ENTRY_FX:     stageFx(&l, &r); break;
        case ENTRY_GLITCH: stageLoop(&l, &r, &looper_written); break;
        case ENTRY_DELAY:  stageDelay(&l, &r); break;
        case ENTRY_SPACE:  stageSpace(&l, &r); break;
        default:           stageDirt(&l, &r); break;
      }
    }

    // Straight past every effect, joining only at the master.
    const float wet_l = (l + stage[ENTRY_DRY]) * master;
    const float wet_r = (r + stage[ENTRY_DRY]) * master;

    // The comparator is a square sitting on whatever offset it landed on, so
    // the sum carries DC. Block it or the speaker eats the headroom. One
    // blocker per channel, since SPACE makes them differ.
    dc_block_y_ = wet_l - dc_block_x_ + 0.9985f * dc_block_y_;
    dc_block_x_ = wet_l;
    dc_block_yr_ = wet_r - dc_block_xr_ + 0.9985f * dc_block_yr_;
    dc_block_xr_ = wet_r;

    out[n * kChannels] = static_cast<int16_t>(clamp1(dc_block_y_) * 32000.0f);
    out[n * kChannels + 1] = static_cast<int16_t>(clamp1(dc_block_yr_) * 32000.0f);
  }

  publishBlock(frames);
}
