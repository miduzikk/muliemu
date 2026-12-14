# HANDOFF — read this first

This file is for the next AI/developer continuing `muliemu`. It describes the
current state, the exact bug that stalled the shell (now fixed), the remaining
follow-ups and the most useful addresses.

The interactive shell works again and no longer dies after ~18 s. `README.md`
is now accurate; this file adds the engineering detail.

## Where things are

```
/home/miduzik/emulateMullion/
  COK-001_v1.0.0_k1.bin                      reference firmware
  SysconFirmwareReverseEngineeringPS3DeveloperWiki.html
  CXR713120-201GB_mullionPinout.html
  mullionSimulator.py                        old UART-level simulator
  muliemu/                                   this project
    src/cpu.*  src/bus.*  src/main.cpp
    README.md  TODO.md  HANDOFF.md
    scripts/smoke.sh  scripts/ptytest.py
```

There is now a git repository with the fixed state committed.

Build/run:

```sh
cd /home/miduzik/emulateMullion/muliemu
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j

./build/muliemu --no-stdin --max-instructions 300000 --dump-tcb
./build/muliemu --term
./build/muliemu --pty --pty-link /tmp/muliemu-uart
```

Useful env flags: `MULIEMU_NO_HLE=1` (disables the flat-NVS HLE hooks),
`MULIEMU_NOIRQ` (disables the IRQ line; debug only). CLI: `--tick-scale N`
(default 8), `--unlock-shell`, `--dump-mem ADDR:LEN`, `--dump-tcb`,
`--mmio-all`, `--trace`.

## The bug that was fixed (root cause)

Three independent problems were masking each other:

1. **`Bus::write16` had no SRAM branch.** Every halfword store to SRAM was
   silently dropped (`record_unknown`). The NORTi kernel stores
   `wait_factor` (`strh`), `tstat`, `wupcnt`, timer links and many other
   halfwords, so the timeout/delta queue became permanently inconsistent: the
   head TCB ended up `WAI` with `wait_factor=0`, and `rtos_tick_handler`'s
   expire pass (`0x6108` -> `0x1BA0C`) cannot classify it, so it skipped the
   whole queue forever. `delay_ms(500)` never timed out and the shell never
   started. Fix: added the SRAM case to `Bus::write16`.

2. **IRQ return link was one instruction too far.** `Cpu::step()` samples the
   IRQ line *before* executing the instruction at `r_[15]`, but built the link
   as `next + 4`. The firmware IRQ entry (`0x17C`) does `sub lr, lr, #4`, so
   execution resumed at the *following* instruction: every IRQ silently skipped
   one instruction (a halfword in Thumb). This corrupted task stacks over time
   and produced the periodic hang/reset (previously at `0x18E5E`, later a bogus
   SWI into ROM data around `0x4203C`, first seen at ~150M instructions). Fix:
   link is `r_[15] + 4` for both ARM and Thumb, so `sub #4` resumes at the
   interrupted instruction.

3. **Instruction bugs found while auditing the queue corruption:**
   - `MLA` used `Rd` instead of `Rn` as the accumulator (fixed to `rd_lo`).
   - `Thumb NEG` computed `0 - Rd` instead of `0 - Rs` (fixed to `b`).
   - ARM `LDM` writeback clobbered the base when the base was in the register
     list (fixed: suppress writeback when `list & (1<<rn)`).

With these fixes the shell boots, `version`/`revision`/`bestat get`/`powerstate`
work, the shell survives 50+ s of repeated commands, and `--tick-scale 1`
(real 2 ms tick) is now reliable instead of dropping bytes.

## Verified behaviour

- `scripts/smoke.sh` passes.
- `scripts/ptytest.py` passes (`version -> v1.0.0_k1`).
- Repeated-command stress: 20/20 successful over 50 s of real time.
- Long no-input run: 400M instructions, 0 SWI, 0 undefined, no reset.
- `--tick-scale 1`: `version`/`revision` and a 10-iteration stress all pass.
- `bestat get -> (PowerOff State)`, `powerstate` prints the power table
  (use `--unlock-shell` for gated commands).
- CXR packet mode works via `--cxr` (console mode 2): raw frames
  `C:<cs>:<cmd>\r\n` get `R:<cs>:OK <status> [data]` / `E:<cs>:...` replies.
  Verified `VER -> R:..:OK 00000000` and `REV SB -> R:..:OK 00000000 0B8E`.
  In mode 2 SSM skips `system_bringup_create_tasks`, so no power/thermal
  services exist and the `PowerOff State`/`Fatal` path cannot trigger.
- RTC: `getrtc` is served from host local time.  The firmware reads an external
  RTC through device context `0x42050`: `0x2A79C` returns 8 BCD bytes
  (control/sec/min/hour/weekday/day/month/year) and `0x2A772` returns a status
  byte (bit5 running, bits6-7 clear).  Both are HLE'd in `Cpu::step`.
- The NVS EEPROM is persistent now: default file `./eeprom.bin` (created on
  first run, loaded later, saved on exit and every 20M instructions).  A forced
  console mode is not written back.  CXR `EEP GET`/`EEP SET` work with
  `--unlock-shell`; e.g. `EEP SET 3A00 01 AA` persists to the file.
- The phantom `Do nothing. (PowerOff State)` / `(Fatal)` in mode 0 was UISW
  misreading the front-panel switch GPIOs: the firmware writes 0 to the DATA
  registers at `0x3101040`/`0x31010B0`, and with no board the active-low
  input bits read back as "pressed forever", eventually producing a long-long
  power press (`0x12010140`). The emulator now models those switch inputs as
  pulled up/released in `Bus::mmio_read`; a 450M-instruction idle run stays
  silent.

## Front panel (LED / buzzer)

- `Cpu::step` observes `buzzer_ring` (`0x114A8`) and forwards the args to
  `Bus::ring_buzzer`.  The real hardware path is the small PWM block at
  `0x3007120..28` (device window `0x3007100`, device 2), which the Bus watches;
  the LED output is bit 2 of `0x3007130`, and requested LED modes are the bytes
  at `0x2000C73/0x2000C74`.
- `[panel] LED1=.. LED2=.. led_out=.. buzzer=..` and
  `[buzzer] ring mode=.. period=.. count=.. (2048 Hz)` are printed to stderr.
- `main.cpp` synthesises the ~2048 Hz piezo tone (0.095 s beep, 0.085 s gap,
  soft envelope) and pipes a WAV to `pw-play`, `paplay` or `aplay` in a
  detached thread.  `--no-buzzer` disables audio only.
- The PWM enable is treated as one-shot: `Bus::panel_tick` auto-clears it after
  ~90 ms per requested beep, so the log shows ON then OFF.
- v1.0.0_k1's UILED hardware-driver hooks are stubs, so LED mode writes and the
  pin toggles are logged but the firmware itself rarely animates the LEDs.

## Platform support

- Linux: full build (PTY, raw terminal, PipeWire/PulseAudio/ALSA buzzer).
- Windows: CMake/MSVC and MinGW/Zig cross builds; `--term`/stdin only (no PTY),
  buzzer via `Beep()`.  `scripts/build-windows.sh` cross-builds from Linux;
  `.github/workflows/build.yml` produces Linux and Windows artifacts.
- Firmware may be passed as `--rom PATH` or as the first positional argument.
  v1.0.0_k1 is the supported reference.  v1.5.1_k2 and COK-002 v1.1.3_k1 boot
  the kernel/timer/scheduler but do not reach the shell yet because HLE hooks
  and task offsets are v1.0.0-specific.

## What still works / what is still missing

Works: ARM7TDMI ARM+Thumb interpreter, banked registers, exceptions, LDM/STM,
SWP, multiply, SWI; ROM/SRAM/flash/EEPROM/MMIO map; IRQ controller
(`0x03808000`), 2 ms systick (`0x03005400`, IRQ 52), UART (`0x03003800`);
NORTi bootstrap, TCB/object arrays, scheduler, timeout/delta queue, cyclic
handlers; serial EEPROM controller; flat-NVS HLE before 20M instructions;
PTY/terminal plumbing; `--unlock-shell`.

Missing / next steps:

1. Model a real logical NVS image (SCEISYS1 header, r1/r2 blobs, checksums) so
   `nvs_config_load` succeeds instead of relying on erased `0xFF` data. The
   SVC `0xF0-0xF3` table lives in the r1 blob at `0x200F068`; it is currently
   HLE'd in `Cpu` (0xF0/0xF1 pass the NVS address through, 0xF1 copies it from
   r5 because the EEP GET handler keeps it there across `log_printf`).
2. Model the full log-structured NVS store instead of the flat-image HLE.
3. Model the Cell/AV/power board events (sb/CELL attention, power-good, VRM,
   XDR) so SSM can advance past its early hardware wait and the thermal/service
   watchdog does not time out.  This is the remaining ~600M-instruction
   `(PowerOff State) (Fatal)` transition in mode 0; mode 2 avoids it because
   SSM is not created.
4. Complete the front panel: real LED animation (v1.0.0_k1 hooks are stubs),
   host-side power/eject injection, buzzer PWM fidelity, fan/thermal.
5. Consider implementing `LDM^`/`STM^` without PC (user-bank transfer) and
   completing the exception-return edge cases; they are not hit by the current
   boot path but are the remaining ARMv4T gaps.
6. Re-run `scripts/smoke.sh` and `scripts/ptytest.py` after every change.
   CXR regression: `--cxr --unlock-shell` then `VER`, `EEP GET 3961 01`,
   `EEP SET 3A00 01 AA`, `EEP GET 3A00 01` (reply `R:..:OK 00000000 AA`,
   persisted in `eeprom.bin`).

## Known-good guest values

- Firmware COK-001 v1.0.0_k1, 393216 bytes.
- `version` -> `v1.0.0_k1`, `revision` -> `0B8E`.
- `bestat get` -> `(PowerOff State)`.
- Default EEPROM 64 KiB `0xFF`, patched at 0x3280=0x0A, 0x3281=0x1E,
  0x3282=0x00, 0x3900=0x00, 0x3904=0xFF, 0x3961=0x00, 0x3962=0x08.
- LabStation flag `0x2000F80` must be non-zero for `uart_print_blocking`.
- Console mode cell `0x2000C24 = 0`; prompt flag `0x2000C38`.

## Useful ROM addresses

- `0xDFEC` console_task_main, `0xDFF2` delay_ms(500) call,
  `0xE0AA` console_init, `0xE034` console cyclic wake,
  `0xDDEC` shell_handler, `0xDE0A` shell slp_tsk.
- `0x17F90` uart_print_blocking, `0x17F46` uart_putc_nb.
- `0x300A4` slp_tsk impl, `0x30350` iwup_tsk impl, `0x30790` delay_ms impl.
- `0x60BC` rtos_tick_handler, `0x6108` timeout-expire path,
  `0x1AF48` arm_timeout, `0x1AED8` cancel_timeout, `0x1BA0C` expiry classifier.
- `0x4194` IRQ dispatcher entry, `0x17C` vec_irq, `0x426C` ret_int,
  `0x5C80` timer_tick_isr, `0x437C` exception dispatcher.
- `0x3F30C` shell command table (82 records, 12 bytes, access word at +8).
- `0x452F0` task-config table (28-byte records, entry at +0x14).

Read `README.md` for feature descriptions, `TODO.md` for the roadmap, and the
HTML reverse-engineering wiki for authoritative semantics.
