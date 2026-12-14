#!/bin/sh
# Boot the reference firmware long enough to reach the SSM task and verify
# that the RTOS/TCB state looks sane.  Run from the muliemu directory.
set -eu

ROM="${1:-../COK-001_v1.0.0_k1.bin}"
BIN="./build/muliemu"

if [ ! -x "$BIN" ]; then
  cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
  cmake --build build -j
fi

"$BIN" --rom "$ROM" --no-stdin --max-instructions 300000 --dump-tcb \
  >/dev/null 2>smoke.log

# The kernel should have executed interrupts and reached the SSM task.
grep -q "IRQ" smoke.log
grep -q "tcb\[00\] id=01" smoke.log
grep -q "stat=04" smoke.log

echo "smoke: ok (RTOS boot, SSM dispatched, timer IRQs active; see smoke.log)"
