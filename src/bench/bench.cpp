#include "bench.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include "../core/model.h"
#include "../dsp/audio_config.h"
#include "../dsp/chaos_osc.h"
#include "../dsp/delay.h"
#include "../dsp/dirt.h"
#include "../dsp/drum_voices.h"
#include "../dsp/dsp_math.h"
#include "../dsp/filter.h"
#include "../dsp/func_gen.h"
#include "../dsp/fx.h"
#include "../dsp/looper.h"
#include "../dsp/osc.h"
#include "../dsp/phoenix_engine.h"
#include "../dsp/space.h"

#if defined(ARDUINO)
#include <Arduino.h>
#include <esp_cpu.h>
#include <esp_heap_caps.h>
#include <new>
#else
#include <chrono>
#endif

namespace {

// The big units -- a reverb tank, a looper buffer, four delay lines, a whole
// engine -- cannot all exist at once on the device.
//
// This board has no PSRAM: the engine is 272 KB and the internal heap is about
// 330 KB, and the largest free block after the UI is 270 KB, so the firmware's
// own engine already misses by under two kilobytes when anything else is
// added. As statics these overflowed dram0_0_seg by 19808 bytes; allocated and
// held they starved the engine.
//
// So one at a time: each heavy section takes its unit, measures it, and gives
// it back. Peak use is one unit, not all of them.
template <typename T>
T* benchAlloc() {
#if defined(ARDUINO)
  void* m = heap_caps_malloc(sizeof(T), MALLOC_CAP_SPIRAM);
  if (!m) m = heap_caps_malloc(sizeof(T), MALLOC_CAP_INTERNAL);
  return m ? new (m) T() : nullptr;
#else
  return new T();
#endif
}

template <typename T>
void benchFree(T* p) {
  if (!p) return;
#if defined(ARDUINO)
  p->~T();
  heap_caps_free(p);
#else
  delete p;
#endif
}

struct Runner;
// Says so rather than reporting a zero, because a unit that could not be
// allocated and a unit that costs nothing look identical in a table.
bool benchNoRoom(Runner& r, const char* group, const char* name, const void* p);

// The heavy units live here while they are being measured. At file scope
// because the benchmark bodies are captureless lambdas -- which is deliberate:
// a capturing lambda would put an indirection inside the timed loop.
Looper* g_lp = nullptr;
MultiDelay* g_dl = nullptr;
Space* g_sp = nullptr;
PhoenixModel* g_model = nullptr;
PhoenixEngine* g_engine = nullptr;

// Where each run's accumulated result lands, once, at the end. It is volatile
// so nothing measured can be deleted for having no effect.
//
// Once per run rather than once per iteration, which was the first version and
// was wrong: a volatile read-modify-write costs a few nanoseconds, so on a fast
// machine it swamped the thing being measured and every primitive read as
// exactly zero after the overhead was subtracted. Accumulating into a local
// that feeds this at the end keeps the work alive without pricing it.
volatile float g_sink = 0.0f;

// --- the clock --------------------------------------------------------------
//
// Cycles on the device, because that is the unit the answer is wanted in and
// because a cycle counter cannot be rescaled by a governor between two reads.
// Wall clock elsewhere. Both are returned as nanoseconds so one table works.

#if defined(ARDUINO)
inline uint32_t ticks() { return esp_cpu_get_cycle_count(); }
inline double ticksToNs(uint32_t d) {
  return static_cast<double>(d) * 1e9 / static_cast<double>(benchCpuHz());
}
#else
inline uint64_t ticks() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}
inline double ticksToNs(uint64_t d) { return static_cast<double>(d); }
#endif

// --- the runner -------------------------------------------------------------

struct Runner {
  BenchSink sink;
  void* ctx;
  BenchOptions opt;
  double overhead_ns = 0.0;
  char line[160];

  void emit(const char* s) { sink(ctx, s); }

  bool wanted(const char* name) const {
    if (!opt.filter || !opt.filter[0]) return true;
    return std::strncmp(name, opt.filter, std::strlen(opt.filter)) == 0;
  }

  // One measured run: n iterations of f, returned as nanoseconds per
  // iteration. f returns a float, and the sum of those floats is what keeps
  // the loop from being optimised away.
  template <typename F>
  double once(int n, F&& f) {
    float acc = 0.0f;
    auto t0 = ticks();
    for (int i = 0; i < n; ++i) acc += f(i);
    auto t1 = ticks();
    g_sink = acc;
    return ticksToNs(t1 - t0) / static_cast<double>(n);
  }

  // The best of several, not the mean. What is being estimated is a lower
  // bound -- the cost with nothing interfering -- and interference can only
  // ever add. A mean measures the machine's mood; a minimum measures the code.
  template <typename F>
  double measure(F&& f, int samples) {
    double best = 1e30;
    for (int r = 0; r < opt.repeats; ++r) {
      double ns = once(samples, f);
      if (ns < best) best = ns;
      // Between repeats, never inside one. The bench runs in setup(), which is
      // the loop task on core 1, and a run long enough to starve that core's
      // idle task trips the watchdog and reboots -- which is how the engine
      // rows went missing: everything up to the drums printed, then silence.
      // The same rule the audio task already learned.
      yieldToIdle();
    }
    return best;
  }

  static void yieldToIdle() {
#if defined(ARDUINO)
    vTaskDelay(1);
#endif
  }

  // The engine rows render whole blocks, so they are hundreds of times slower
  // per iteration than a single unit and need far fewer to be measured well.
  // Left at the default, one repeat took long enough to trip the watchdog.
  int engineBlocks() const {
    int b = opt.samples / (8 * kBlockSize);
    return b < 4 ? 4 : b;
  }

  void calibrate() {
    // The loop and the counter: what a benchmark pays that is not the thing
    // being benchmarked. It should come out near zero on any real machine; if
    // it does not, the table below is measuring the harness.
    overhead_ns = measure([](int i) { return static_cast<float>(i); }, opt.samples);
  }

  // per: how many samples one call to f covers. Chaos runs on a stride, so its
  // per-call cost has to be divided by it to sit in the same column as the
  // others.
  template <typename F>
  void run(const char* group, const char* name, F&& f, int per = 1,
           int samples = 0) {
    char full[80];
    std::snprintf(full, sizeof(full), "%s/%s", group, name);
    if (!wanted(full)) return;
    double ns = measure(f, samples > 0 ? samples : opt.samples) - overhead_ns;
    if (ns < 0.0) ns = 0.0;
    ns /= static_cast<double>(per);
    // The number that matters: what fraction of one sample's budget this is.
    // A sample lasts 1/rate seconds whatever the machine, so this is
    // comparable between the desktop and the device even though the cycle
    // counts are not.
    double budget_pct = ns * 1e-9 * static_cast<double>(kSampleRate) * 100.0;
    double cycles = ns * 1e-9 * benchCpuHz();
    std::snprintf(line, sizeof(line), "%-28s %10.1f %10.0f %9.2f", full, ns,
                  cycles, budget_pct);
    emit(line);
  }
};

bool benchNoRoom(Runner& r, const char* group, const char* name, const void* p) {
  if (p) return false;
  char line[160];
  std::snprintf(line, sizeof(line), "%-28s %10s %10s %9s",
                (std::string(group) + "/" + name).c_str(), "-", "-", "no room");
  r.emit(line);
  return true;
}

}  // namespace

// The render loop's glue, timed piece by piece.
//
// About 70% of the boot patch is not any DSP unit -- units running at boot sum
// to roughly 2900 cycles against a measured 10386 -- and until now that gap was
// one undifferentiated number. Every guess at what is inside it has been
// wrong at least once, so these are measured instead.
//
// tickSequencers and tickDrums early-out when there is no edge this sample,
// which is what happens on nearly every sample, so what is timed here is the
// path that actually runs rather than the rare one.
struct EngineGlueBench {
  static void run(Runner& r, PhoenixEngine& e) {
    r.run("glue", "publishBus", [](int) { g_engine->publishBus(); return 1.0f; });
    r.run("glue", "measureGates", [](int) { g_engine->measureGates(); return 1.0f; });
    r.run("glue", "tickClock", [](int) { g_engine->tickClock(); return 1.0f; });
    r.run("glue", "tickSequencers", [](int) { g_engine->tickSequencers(); return 1.0f; });
    r.run("glue", "tickDrums", [](int) { g_engine->tickDrums(); return 1.0f; });
    // Once per block, not once per sample, so its cost is spread over
    // kBlockSize -- reported per sample like everything else, or it looks
    // like the biggest item in the loop when it is one of the smallest.
    r.run("glue", "applyParams", [](int) { g_engine->applyParams(); return 1.0f; },
          kBlockSize);
    (void)e;
  }
};

namespace {

// --- the units --------------------------------------------------------------

void benchPrimitives(Runner& r) {
  const char* g = "prim";
  // Read through a volatile so the argument cannot be constant-folded; every
  // one of these has a closed form the compiler is happy to evaluate itself.
  static volatile float vx = 0.7f;
  r.run(g, "sinf", [](int) { return std::sin(vx); });
  r.run(g, "cosf", [](int) { return std::cos(vx); });
  r.run(g, "exp2f", [](int) { return std::exp2(vx); });
  r.run(g, "expf", [](int) { return std::exp(vx); });
  r.run(g, "logf", [](int) { return std::log(vx); });
  r.run(g, "powf", [](int) { return std::pow(vx, 1.7f); });
  r.run(g, "tanf", [](int) { return std::tan(vx); });
  r.run(g, "tanhf", [](int) { return std::tanh(vx); });
  r.run(g, "sqrtf", [](int) { return std::sqrt(vx); });
  r.run(g, "floorf", [](int) { return std::floor(vx); });
  r.run(g, "fmodf", [](int) { return std::fmod(vx, 1.0f); });
  r.run(g, "divide", [](int) { return 1.0f / vx; });
  r.run(g, "multiply", [](int) { return 1.0f * vx; });
  r.run(g, "fastTanh", [](int) { return fastTanh(vx); });
  r.run(g, "fastExp2", [](int) { return fastExp2(vx); });
  // exp2f(0) is a fast path in the library and the oscillator hits it whenever
  // nothing is modulating the pitch, so the honest comparison needs both: the
  // cost of the call that is being replaced is the *non*-zero one.
  static volatile float vz = 0.0f;
  r.run(g, "exp2f(0)", [](int) { return std::exp2(vz); });
}

void benchOsc(Runner& r) {
  static OscVoice osc;
  osc.init(static_cast<float>(kSampleRate));
  osc.setBaseHz(220.0f);
  for (int w = 0; w < WAVE_COUNT; ++w) {
    osc.setWave(static_cast<uint8_t>(w));
    r.run("osc", kWaveLabel[w], [](int) { return osc.process(nullptr, 0); });
  }
  // With a full modulation bank, which is what the machine actually runs: the
  // difference between this and the bare figure is what a mod row costs.
  static ModInput mods[kOscModRows];
  for (int i = 0; i < kOscModRows; ++i) {
    mods[i].value = 0.3f;
    mods[i].amount = 0.2f;
    mods[i].row = static_cast<uint8_t>(i);
    mods[i].mode = static_cast<uint8_t>(i % 8);
  }
  osc.setWave(WAVE_SIN);
  r.run("osc", "SIN+7mods",
        [](int) { return osc.process(mods, kOscModRows); });
  // One row only, which is the boot patch.
  r.run("osc", "SIN+1mod", [](int) { return osc.process(mods, 1); });
}

void benchChaos(Runner& r) {
  static ChaosOsc ch;
  for (int m = 0; m < CHAOS_MODE_COUNT; ++m) {
    ch.init(static_cast<float>(kSampleRate), 0x1234u + m);
    ch.setMode(static_cast<uint8_t>(m));
    ch.setRate(3.0f);
    // Divided by the stride: the engine only calls this once every
    // kChaosStride samples, so the honest column is per sample.
    r.run("chaos", kChaosModeLabel[m], [](int) { ch.process(kChaosStride); return ch.out(0); },
          kChaosStride);
  }
}

void benchFunc(Runner& r) {
  static FuncGen fg;
  fg.init(static_cast<float>(kSampleRate));
  fg.setRate(2.0f);
  fg.setMode(FUNC_CYCLE);
  r.run("func", "CYCLE", [](int) { fg.process(1); return fg.value(); });
  fg.setMode(FUNC_AR);
  fg.setGate(false);
  // Idle is the common case: two generators sit doing nothing in most patches
  // and there is an early-out meant to make that free. This checks it.
  r.run("func", "AR-idle", [](int) { fg.process(1); return fg.value(); });
}

void benchFilter(Runner& r) {
  static Filter f;
  for (int t = 0; t < FILT_TYPE_COUNT; ++t) {
    f.init(static_cast<float>(kSampleRate));
    f.setType(static_cast<uint8_t>(t));
    f.setCutoff(800.0f);
    f.setResonance(0.6f);
    r.run("filter", kFilterTypeLabel[t],
          [](int i) { return f.process((i & 1) ? 0.4f : -0.4f); });
  }
  // The setter on its own, because a modulated cutoff calls it every sample
  // and it was 1.8% of the desktop profile by itself.
  f.setType(FILT_TYPE_SVF);
  static volatile float vhz = 800.0f;
  r.run("filter", "setCutoff", [](int i) {
    f.setCutoff(vhz + static_cast<float>(i & 63));
    return 1.0f;
  });
}

void benchDirt(Runner& r) {
  static Dirt d;
  for (int m = 0; m < 4; ++m) {
    d.init(static_cast<float>(kSampleRate));
    d.setMode(static_cast<uint8_t>(m));
    d.setDrive(0.6f);
    d.setCrush(0.4f);
    d.setDownsample(0.3f);
    d.setMix(1.0f);
    r.run("dirt", kDirtModeLabel[m],
          [](int i) { return d.process((i & 1) ? 0.4f : -0.4f); });
  }
}

void benchFx(Runner& r) {
  static Fx fx;
  for (int m = 0; m < 4; ++m) {
    fx.init(static_cast<float>(kSampleRate));
    fx.setMode(static_cast<uint8_t>(m));
    fx.setRate(0.3f);
    fx.setDepth(0.6f);
    fx.setFeedback(0.4f);
    fx.setMix(1.0f);
    r.run("fx", kFxModeLabel[m], [](int i) {
      float l, rr;
      fx.process((i & 1) ? 0.4f : -0.4f, &l, &rr);
      return l + rr;
    });
  }
}

void benchLooper(Runner& r) {
  g_lp = benchAlloc<Looper>();
  if (benchNoRoom(r, "looper", "all", g_lp)) return;
  Looper& lp = *g_lp;
  lp.init(static_cast<float>(kSampleRate));
  r.run("looper", "write", [](int i) {
    g_lp->write((i & 1) ? 0.4f : -0.4f, 0.2f);
    return 1.0f;
  });
  lp.setGlitchLength(120.0f);
  lp.setGlitchPitch(1.0f);
  r.run("looper", "glitch", [](int i) {
    float l, rr;
    g_lp->glitch((i & 255) == 0, true, &l, &rr);
    return l + rr;
  });
  lp.setGrainSize(80.0f);
  lp.setGrainSpread(0.5f);
  lp.setGrainPitch(1.0f);
  // Density decides how many grains are in the air, so it is the parameter the
  // cost actually follows. Three points, not one.
  const float dens[3] = {0.0f, 0.5f, 1.0f};
  const char* names[3] = {"grain d=0", "grain d=.5", "grain d=1"};
  for (int i = 0; i < 3; ++i) {
    lp.setGrainDensity(dens[i]);
    r.run("looper", names[i], [](int) {
      float l, rr;
      g_lp->grain(&l, &rr);
      return l + rr;
    });
  }
  benchFree(g_lp); g_lp = nullptr;
}

void benchDelay(Runner& r) {
  g_dl = benchAlloc<MultiDelay>();
  if (benchNoRoom(r, "delay", "4 taps", g_dl)) return;
  MultiDelay& dl = *g_dl;
  dl.init(static_cast<float>(kSampleRate));
  for (int i = 0; i < 4; ++i) dl.setTap(i, 80.0f * (i + 1), 0.7f, i * 0.5f - 0.75f);
  dl.setFeedback(0.5f);
  dl.setDamp(0.4f);
  r.run("delay", "4 taps", [](int i) {
    float l, rr;
    g_dl->process((i & 1) ? 0.4f : -0.4f, &l, &rr);
    return l + rr;
  });
  benchFree(g_dl); g_dl = nullptr;
}

void benchSpace(Runner& r) {
  g_sp = benchAlloc<Space>();
  if (benchNoRoom(r, "space", "all", g_sp)) return;
  Space& sp = *g_sp;
  for (int m = 0; m < SPACE_MODE_COUNT; ++m) {
    sp.init(static_cast<float>(kSampleRate));
    sp.setMode(static_cast<uint8_t>(m));
    sp.setSize(0.5f);
    sp.setDecay(0.6f);
    sp.setDamp(0.4f);
    r.run("space", kSpaceModeLabel[m], [](int i) {
      float l, rr;
      g_sp->process((i & 1) ? 0.4f : -0.4f, true, &l, &rr);
      return l + rr;
    });
  }
  benchFree(g_sp); g_sp = nullptr;
}

void benchDrums(Runner& r) {
  static DrumVoice dv;
  static const char* kind[kDrumVoices] = {"KIK", "SNR", "HH", "OH"};
  for (int k = 0; k < kDrumVoices; ++k) {
    dv.init(static_cast<float>(kSampleRate), static_cast<uint8_t>(k), 7u + k);
    dv.setParams(50, 40, 30, 60, 40);
    // Retriggered often, or every voice measures its own silence: an envelope
    // that has finished is nearly free and says nothing about the voice.
    r.run("drum", kind[k], [](int i) {
      if ((i & 1023) == 0) dv.trigger(1.0f);
      return dv.process();
    });
  }
}

// The whole engine, so the parts above can be checked against something. If
// they sum to much less than this, the difference is the render loop's own
// glue -- the modulation gathering, the stage array, the chain walk -- and
// nothing else measures that.
void benchEngine(Runner& r) {
  g_model = benchAlloc<PhoenixModel>();
  if (benchNoRoom(r, "engine", "all", g_model)) return;
  PhoenixModel& model = *g_model;
#if defined(ARDUINO)
  void* m = heap_caps_malloc(sizeof(PhoenixEngine), MALLOC_CAP_INTERNAL);
  if (!m) {
    benchFree(g_model); g_model = nullptr;
    benchNoRoom(r, "engine", "all", nullptr);
    return;
  }
  g_engine = new (m) PhoenixEngine(model, static_cast<float>(kSampleRate));
#else
  g_engine = new PhoenixEngine(model, static_cast<float>(kSampleRate));
#endif
  model.playing = true;
  static int16_t buf[kBlockSize * kChannels];
  r.run("engine", "boot patch",
        [](int) { g_engine->render(buf, kBlockSize); return 1.0f; }, kBlockSize,
        r.engineBlocks());

  // Everything audible, which is what the machine sounds like when it is being
  // played rather than when it has just been switched on.
  model.comp.mute = false;
  model.filter.mute = false;
  r.run("engine", "comp+filter live",
        [](int) { g_engine->render(buf, kBlockSize); return 1.0f; }, kBlockSize,
        r.engineBlocks());

  model.space.mix = 1.0f;
  model.delay.mix = 1.0f;
  model.fx.mix = 1.0f;
  // Before the wet configuration changes what the glue has to do.
  EngineGlueBench::run(r, *g_engine);

  r.run("engine", "all stages wet",
        [](int) { g_engine->render(buf, kBlockSize); return 1.0f; }, kBlockSize,
        r.engineBlocks());
#if defined(ARDUINO)
  g_engine->~PhoenixEngine();
  heap_caps_free(g_engine);
#else
  delete g_engine;
#endif
  g_engine = nullptr;
  benchFree(g_model); g_model = nullptr;
}

}  // namespace

float benchCpuHz() {
#if defined(ARDUINO)
  return static_cast<float>(getCpuFrequencyMhz()) * 1e6f;
#else
  // Unknown and unknowable portably. The cycles column is meaningless on the
  // desktop; the nanoseconds and the budget percentage are not, and those are
  // the two that carry the argument.
  return 1.0f;
#endif
}

void benchRunAll(BenchSink sink, void* ctx, const BenchOptions& opt) {
  Runner r{sink, ctx, opt};
  char head[160];
  std::snprintf(head, sizeof(head),
                "# rate %d Hz, %d samples x %d, budget %.0f ns/sample",
                kSampleRate, opt.samples, opt.repeats,
                1e9 / static_cast<double>(kSampleRate));
  sink(ctx, head);
  std::snprintf(head, sizeof(head), "%-28s %10s %10s %9s", "unit", "ns/samp",
                "cycles", "%budget");
  sink(ctx, head);
  r.calibrate();
  std::snprintf(head, sizeof(head), "# loop overhead %.1f ns, subtracted",
                r.overhead_ns);
  sink(ctx, head);

  benchPrimitives(r);
  benchOsc(r);
  benchChaos(r);
  benchFunc(r);
  benchFilter(r);
  benchDirt(r);
  benchFx(r);
  benchLooper(r);
  benchDelay(r);
  if (opt.heavy) benchSpace(r);
  benchDrums(r);
  if (opt.heavy) benchEngine(r);
}
