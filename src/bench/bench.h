// The measuring bench. Temporary.
//
// The panel's load number says *whether* the machine is too slow. It cannot
// say what is slow, and every attempt to find out by reasoning about the code
// has been wrong at least once -- the muted filter was 37% of the device and
// nobody would have guessed it, and the desktop profiler under-reports the one
// thing that matters most here (transcendentals) by an order of magnitude.
//
// So: measure every part, on the part, in one unit that means something.
//
// That unit is **cycles per sample**. At 240 MHz and 22050 Hz one sample is
// 10884 cycles, and that is the entire budget for everything the machine does.
// A unit costing 500 cycles is 4.6% of it. Numbers in this shape add up, can
// be compared against the whole, and survive a change of sample rate.
//
// The same table runs on the desktop (`phoenixomatic bench`) and on the device
// (`-DPHX_BENCH=1`). The desktop is for iterating; the device is the authority.
//
// Delete `src/bench/`, the `bench` argv branch in sdl_main.cpp, and the
// PHX_BENCH block in phoenixocore.ino once this has done its job.
#pragma once

#include <cstddef>

// Where a line of results goes. The desktop writes a file, the device writes
// the serial port, and neither needs to know which it is.
using BenchSink = void (*)(void* ctx, const char* line);

struct BenchOptions {
  // Samples per measured run. Long enough to swamp the timer's resolution,
  // short enough that a reverb at 22050 does not take a minute on the device.
  int samples = 20000;
  // Unit tests report the best repeat. Whole-engine rows always measure
  // 256 blocks after warmup and report mean, p95 and maximum load.
  int repeats = 3;
  // Skip the units that allocate large buffers. The device has them already;
  // this exists for a quick pass.
  bool heavy = true;
  // Only run benchmarks whose name starts with this. Empty runs everything.
  const char* filter = "";
};

// Runs the whole table, emitting one line per benchmark through the sink.
void benchRunAll(BenchSink sink, void* ctx, const BenchOptions& opt);

// The machine this is running on, for the header line.
float benchCpuHz();
