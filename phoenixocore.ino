// phoenixomatic — M5Stack Cardputer ADV entry point.
//
// Same UI and engine code as the desktop and web builds; only the display
// backend, the keyboard translation and the audio task live here.
#include <M5Cardputer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>

// PHX_TEST_LEVEL is the temporary floor measurement; see audio_config.h. It
// has to come from the command line, not from here: a define in the .ino
// reaches only the .ino, and every other file is its own translation unit, so
// putting it here builds the whole machine and looks like it worked.
#include <new>

// M5Cardputer exposes these HID values as global macros. The UI uses the same
// names for its platform-neutral key enum, so release the macros after the
// library has built its keyboard tables and before ui_core.h is included.
#undef KEY_BACKSPACE
#undef KEY_TAB
#undef KEY_ENTER

#include "cardputer_display.h"
#include "src/bench/bench.h"
#include "src/core/model.h"
#include "src/dsp/audio_config.h"
#include "src/dsp/phoenix_engine.h"
#include "src/ui/phoenix_display.h"

namespace {

CardputerDisplay g_display;
PhoenixModel g_model;
PhoenixDisplay* g_ui = nullptr;
PhoenixEngine* g_engine = nullptr;
TaskHandle_t g_audio_task = nullptr;
// Three: one playing, one queued, one being written. Two is enough in theory
// and leaves nothing for a late render.
constexpr int kAudioBuffers = 3;

// Keep the timing and count for a block in the same reporting interval.
// The UI reads these on the other core. Only the counters need the lock.
struct RenderStats {
  int64_t total_us = 0;
  uint32_t blocks = 0;
  uint32_t peak_us = 0;
  uint32_t over_budget = 0;
  uint32_t retries = 0;
};
portMUX_TYPE g_stats_lock = portMUX_INITIALIZER_UNLOCKED;
RenderStats g_stats;
unsigned long g_stats_ms = 0;
constexpr uint32_t kBlockBudgetUs = kBlockSize * 1000000ULL / kSampleRate;

unsigned long g_last_ms = 0;

// The Cardputer puts the arrows on ; . , / — these are their HID codes.
constexpr uint8_t kHidUp = 0x33;
constexpr uint8_t kHidDown = 0x37;
constexpr uint8_t kHidLeft = 0x36;
constexpr uint8_t kHidRight = 0x38;
constexpr uint8_t kHidEnter = 0x28;
constexpr uint8_t kHidEnter2 = 0x58;
constexpr uint8_t kHidA = 0x04;
constexpr uint8_t kHidZ = 0x1D;

constexpr unsigned long kRepeatDelayMs = 320;
constexpr unsigned long kRepeatRateMs = 55;

void dispatch(const UIEvent& ev) {
  if (g_ui) g_ui->handleKey(ev);
}

// Returns true if anything was sent, so the caller knows to arm key repeat.
bool processKeys(const Keyboard_Class::KeysState& ks) {
  bool sent = false;

  for (auto hid : ks.hid_keys) {
    UIEvent ev;
    ev.ctrl = ks.ctrl;
    ev.shift = ks.shift;
    ev.alt = ks.alt;
    bool send = true;
    switch (hid) {
      case kHidUp:     ev.code = KEY_UP; break;
      case kHidDown:   ev.code = KEY_DOWN; break;
      case kHidLeft:   ev.code = KEY_LEFT; break;
      case kHidRight:  ev.code = KEY_RIGHT; break;
      case kHidEnter:
      case kHidEnter2: ev.code = KEY_ENTER; break;
      default:
        // Modified letters still need to reach the UI, since the character
        // stream suppresses them.
        if ((ks.ctrl || ks.alt) && hid >= kHidA && hid <= kHidZ) {
          ev.key = static_cast<char>('a' + (hid - kHidA));
        } else {
          send = false;
        }
        break;
    }
    if (send) {
      dispatch(ev);
      sent = true;
    }
  }

  if (ks.tab) {
    UIEvent ev;
    ev.code = KEY_TAB;
    ev.shift = ks.shift;
    dispatch(ev);
    sent = true;
  }
  if (ks.del) {
    UIEvent ev;
    ev.code = KEY_BACKSPACE;
    dispatch(ev);
    sent = true;
  }

  // Plain characters. Skipped when a modifier is held so a modified key does
  // not arrive twice.
  if (!ks.ctrl && !ks.alt) {
    for (auto c : ks.word) {
      UIEvent ev;
      ev.shift = ks.shift;
      ev.key = c;
      if (c == '`' || c == '~') ev.code = KEY_ESC;
      dispatch(ev);
      sent = true;
    }
  }
  return sent;
}

void pollKeyboard() {
  static Keyboard_Class::KeysState held{};
  static bool has_held = false;
  static unsigned long next_repeat = 0;

  M5Cardputer.update();
  bool changed = M5Cardputer.Keyboard.isChange();
  bool pressed = M5Cardputer.Keyboard.isPressed();

  if (changed && pressed) {
    Keyboard_Class::KeysState ks = M5Cardputer.Keyboard.keysState();
    if (processKeys(ks)) {
      held = ks;
      has_held = true;
      next_repeat = millis() + kRepeatDelayMs;
    }
  } else if (!pressed) {
    has_held = false;
  } else if (has_held && millis() >= next_repeat) {
    // Holding an arrow should keep sweeping an attenuverter.
    processKeys(held);
    next_repeat = millis() + kRepeatRateMs;
  }
}

// Audio runs on its own core so a slow panel repaint cannot stall the sound.
// Three buffers in rotation, and the next one is rendered while the last is
// still playing.
//
// This waited for the speaker to fall silent, then rendered, then queued --
// so the DAC ran dry for however long a render takes, every single block.
// At 256 frames that is a hole punched in the sound eighty-six times a
// second, which is audible as a buzz over everything and is not something you
// can mix your way out of. It also handed playRaw one buffer over and over,
// and playRaw does not copy: it plays from the pointer you gave it, so the
// next render was overwriting audio that had not been played yet.
#if !PHX_BENCH
void audioTask(void*) {
  static int16_t bufs[kAudioBuffers][kBlockSize * kChannels];
  int slot = 0;
  for (;;) {
    if (!g_engine) {
      vTaskDelay(5 / portTICK_PERIOD_MS);
      continue;
    }
    int64_t t0 = esp_timer_get_time();
    g_engine->render(bufs[slot], kBlockSize);
    const uint32_t us = static_cast<uint32_t>(esp_timer_get_time() - t0);
    uint32_t retries = 0;

    // playRaw counts samples, not frames, and the fourth argument is stereo.
    // Channel 0 explicitly, so blocks play in the order they were made rather
    // than on whichever voice happens to be free.
    while (!M5Cardputer.Speaker.playRaw(bufs[slot], kBlockSize * kChannels,
                                        kSampleRate, kChannels == 2, 1, 0,
                                        false)) {
      // playRaw can wait internally. Count only explicit retries here.
      ++retries;
      vTaskDelay(1);
    }
    slot = (slot + 1) % kAudioBuffers;

    portENTER_CRITICAL(&g_stats_lock);
    ++g_stats.blocks;
    g_stats.total_us += us;
    if (us > g_stats.peak_us) g_stats.peak_us = us;
    if (us > kBlockBudgetUs) ++g_stats.over_budget;
    g_stats.retries += retries;
    portEXIT_CRITICAL(&g_stats_lock);

    // Always, not only when the queue is full.
    //
    // Waiting solely on a full queue is a loop that never yields the moment
    // the engine stops keeping up -- and that is exactly when it must, because
    // then it is spinning flat out on core 0, the idle task never runs, and
    // the task watchdog panics about ten seconds in. Which is what it did.
    //
    // One tick is a millisecond and a block is eleven, so this leaves an order
    // of magnitude more room than the audio needs while guaranteeing the yield.
    vTaskDelay(1);
  }
}
#endif  // !PHX_BENCH -- the audio task is the instrument, not the bench

}  // namespace

// Says what it managed before it stopped. Without this the device is silent
// whether it booted or died, and silence is the one answer that tells you
// nothing: setup() allocates a quarter of a megabyte in two goes, and on a
// part with 320 KB of internal RAM either of them can come back empty.
static void boot(const char* what) {
  Serial.printf("[phx] %-22s heap %7u  largest %7u  psram %7u\n", what,
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
  Serial.flush();
}

#if PHX_BENCH
// Temporary; see src/bench/bench.h. The DSP table is shared with the desktop,
// and the two benches below are device-only because a panel and a redraw only
// exist here -- and because the load number in the header measures render()
// alone, so anything the drawing costs has been invisible until now.
static void benchLine(void*, const char* line) {
  Serial.println(line);
  Serial.flush();
}

static void benchUi() {
  if (!g_ui) return;
  char line[160];
  // A frame is drawn at most every 40 ms (25 fps), so the fair comparison is
  // against that, not against a sample: a draw costing 8 ms is a fifth of the
  // frame period and a fifth of a core, whatever the audio is doing.
  // Walked with nextPage rather than indexed, because that is the only way in
  // and because it skips the pages the current machine mode hides -- which are
  // exactly the pages that would otherwise be benchmarked and never drawn.
  const char* first = g_ui->pageTitle();
  for (int n = 0; n < 40; ++n) {
    if (n) {
      g_ui->nextPage();
      if (strcmp(g_ui->pageTitle(), first) == 0) break;
    }
    g_ui->update(0.04f);              // once, so the first-draw cost is not counted
    uint32_t best = 0xFFFFFFFFu;
    for (int r = 0; r < 5; ++r) {
      g_ui->invalidate();             // a full redraw, which is the worst case
      uint32_t t0 = esp_cpu_get_cycle_count();
      g_ui->update(0.04f);
      uint32_t d = esp_cpu_get_cycle_count() - t0;
      if (d < best) best = d;
    }
    double ms = static_cast<double>(best) / (getCpuFrequencyMhz() * 1000.0);
    snprintf(line, sizeof(line), "%-28s %10.3f %10u %9.2f",
             g_ui->pageTitle(), ms, static_cast<unsigned>(best),
             ms / 40.0 * 100.0);
    benchLine(nullptr, line);
  }
}

static void runBench() {
  // The port re-enumerates across a reset, so a host capture takes a couple of
  // seconds to reattach and the first rows are printed into nothing. Measured
  // it happening: a run came back starting at fx/PHASER with every primitive
  // missing. Waiting here costs nothing and makes the file complete.
  delay(4000);
  Serial.println("");
  Serial.printf("# phoenixocore bench -- %u MHz, %d Hz\n",
                (unsigned)getCpuFrequencyMhz(), kSampleRate);
  BenchOptions opt;
  benchRunAll(benchLine, nullptr, opt);
  // The DSP bench has released its engine, so the UI gets a fresh heap.
  g_ui = new PhoenixDisplay(g_display, g_model);
  Serial.println("");
  Serial.println("# UI, full redraw. ms and cycles per frame, %% of a 40 ms frame");
  Serial.printf("%-28s %10s %10s %9s\n", "page", "ms/frame", "cycles", "%frame");
  benchUi();
  Serial.println("# bench done");
  Serial.flush();
}
#endif

void setup() {
  Serial.begin(115200);
  // The host has to enumerate the CDC endpoint before anything sent to it is
  // kept, so a line printed immediately is a line nobody ever sees.
  for (int i = 0; i < 40 && !Serial; ++i) delay(50);
  delay(200);
  boot("start");

  auto cfg = M5.config();
  M5Cardputer.begin(cfg);
  boot("M5Cardputer.begin");

  g_display.begin();
  g_display.clear(IGfxColor(0x0A0B0D));
  boot("display");

#if PHX_BENCH
  // runBench builds the UI after the DSP table to keep peak memory down.
  runBench();
  while (true) delay(1000);
#endif

  g_ui = new PhoenixDisplay(g_display, g_model);
  boot(g_ui ? "ui" : "ui FAILED");

#if !PHX_BENCH
  // The engine needs one contiguous allocation of about 185 KB.
  void* mem = heap_caps_malloc(sizeof(PhoenixEngine), MALLOC_CAP_SPIRAM);
  if (!mem) mem = heap_caps_malloc(sizeof(PhoenixEngine), MALLOC_CAP_INTERNAL);
  Serial.printf("[phx] engine wants %u bytes, got %p\n",
                (unsigned)sizeof(PhoenixEngine), mem);
  Serial.flush();
  if (!mem) {
    Serial.println("[phx] no room for the engine -- stopping here");
    Serial.flush();
    return;
  }
  g_engine = new (mem) PhoenixEngine(g_model, static_cast<float>(kSampleRate));
  boot("engine");

  {
    // Told once, here, rather than inferred from each playRaw: the rate and
    // the channel count do not change, and a DMA chain sized for the block we
    // actually produce is what stops the queue running dry between them.
    auto sc = M5Cardputer.Speaker.config();
    sc.sample_rate = kSampleRate;
    sc.stereo = (kChannels == 2);
    sc.dma_buf_len = kBlockSize;
    sc.dma_buf_count = 8;
    sc.task_priority = 3;      // above the render task, so it is never starved
    M5Cardputer.Speaker.config(sc);
  }
  M5Cardputer.Speaker.begin();
  M5Cardputer.Speaker.setVolume(160);
  g_stats_ms = millis();
  xTaskCreatePinnedToCore(audioTask, "phx_audio", 8192, nullptr, 2,
                          &g_audio_task, 0);
#endif  // PHX_BENCH

  g_last_ms = millis();
}

// The one measurement that settles whether the sound is a plumbing problem or
// a speed problem: how much of real time the render is taking. Over 100% and
// no amount of buffering will help.
static void reportLoad() {
  const unsigned long now = millis();
  const unsigned long elapsed_ms = now - g_stats_ms;
  if (elapsed_ms < 1000) return;
  g_stats_ms = now;
  portENTER_CRITICAL(&g_stats_lock);
  const RenderStats stats = g_stats;
  g_stats = {};
  portEXIT_CRITICAL(&g_stats_lock);
  // A block is kBlockSize frames, so its real duration is that over the rate.
  const double made_s = static_cast<double>(stats.blocks) * kBlockSize / kSampleRate;
  const double load = made_s > 0.0 ? (stats.total_us / 1e6) / made_s * 100.0 : 0.0;
  // On the panel as well as the console: this device's USB console has been
  // unreliable, and a number you cannot read is not a measurement.
  g_model.cpu_load = static_cast<float>(load);
  Serial.printf("[phx] %.1f blocks/s (%.2fx real time)  render %5.1f%%"
                "  peak %u us  over budget %u/%u  retries %u  heap %6u\n",
                stats.blocks * 1000.0 / elapsed_ms, made_s * 1000.0 / elapsed_ms,
                load, (unsigned)stats.peak_us, (unsigned)stats.over_budget,
                (unsigned)stats.blocks, (unsigned)stats.retries,
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
  Serial.flush();
}

void loop() {
  reportLoad();
  pollKeyboard();

  unsigned long now = millis();
  // ~25 fps is plenty for a 240x135 panel and leaves headroom for the DSP.
  if (now - g_last_ms < 40) {
    delay(2);
    return;
  }
  float dt = static_cast<float>(now - g_last_ms) / 1000.0f;
  g_last_ms = now;

  if (g_ui) g_ui->update(dt);
}
