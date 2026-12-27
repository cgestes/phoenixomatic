#!/bin/zsh
# Build and flash the Cardputer.
#
# This existed for one line: `-O2`.
#
# The esp32 core builds everything at -Os. For a UI that is the right choice
# and for a per-sample DSP loop it is not: measured on the device, the same
# firmware went from 146% of real time to 74% with no source change at all.
# `build_opt.h` beside the sketch now asks for it too: the core appends that
# file to its own flags, so a build from the IDE gets -O2 as well and a
# forgotten command line no longer costs half the machine. It holds nothing but
# flags -- the compiler reads it as arguments, so it cannot hold a comment
# saying so. What is left here is the port check and the build directory.
#
#   ./flash.sh                 build and upload the instrument
#   ./flash.sh --build         build only
#   ./flash.sh --bench         the measuring bench instead (src/bench/bench.h)
#   ./flash.sh -DPHX_NO_EFFECTS=1 ...   extra defines, passed through
#
# After uploading: the USB console only appears after a *manual* reset, and
# never flash while something is reading the serial port -- esptool fails with
# "Serial data stream stopped" and, if you are not watching, the device quietly
# keeps running the previous firmware.
set -e

FQBN=esp32:esp32:m5stack_cardputer
OUT=build/cardputer

BUILD_ONLY=0
DEFINES=()
for a in "$@"; do
  case $a in
    --build) BUILD_ONLY=1 ;;
    --bench) DEFINES+=(-DPHX_BENCH=1); OUT=build/cardputer-bench ;;
    *) DEFINES+=($a) ;;
  esac
done

OUT=${PHX_BUILD_DIR:-$OUT}
# zsh keeps a space inside a parameter expansion in the same argument.
# Pass the option and its value as two arguments, even with several defines.
OPTIONS=(--build-property "compiler.optimization_flags=-O2")
if (( ${#DEFINES} )); then
  OPTIONS+=(--build-property "compiler.cpp.extra_flags=${(j: :)DEFINES}")
fi

echo "==> building into $OUT"
arduino-cli compile --fqbn "$FQBN" "${OPTIONS[@]}" --output-dir "$OUT"

if (( BUILD_ONLY )); then exit 0; fi

ports=(/dev/cu.usbmodem*(N))
PORT=${PHX_PORT:-${ports[1]}}
if [[ -z "$PORT" ]]; then
  echo "no /dev/cu.usbmodem* found -- set PHX_PORT" >&2
  exit 1
fi

# Anything holding the port makes the upload fail, and the failure is easy to
# miss. Say so rather than producing a confusing esptool error.
if /usr/sbin/lsof "$PORT" >/dev/null 2>&1; then
  echo "$PORT is open in another process -- close it first" >&2
  /usr/sbin/lsof "$PORT" >&2
  exit 1
fi

echo "==> uploading to $PORT"
arduino-cli upload -p "$PORT" --fqbn "$FQBN" --input-dir "$OUT"
echo "==> done. Press RESET on the device for the USB console."
