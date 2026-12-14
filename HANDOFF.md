# HANDOFF — read this first

This file is for the next AI/developer continuing `muliemu`. It describes the
current (regressed) state, what already works, exact addresses/findings, and the
most promising next steps. The regular `README.md` is partly optimistic: the
interactive shell worked earlier today but is **currently stalled** because of a
kernel wait/timeout regression. Do not trust README blindly; trust this file.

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

No git repository was created. **Run `git init && git add ... && git commit`
immediately before making changes** — there is no backup of the last working
revision.

Build/run:

```sh
cd /home/miduzik/emulateMullion/muliemu
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j

./build/muliemu --no-stdin --max-instructions 300000 --dump-tcb
./build/muliemu --term                    # shell when it works
./build/muliemu --pty --pty-link /tmp/muliemu-uart
```

Useful internal env flags currently in source:

- `MULIEMU_NO_HLE=1` — disables the flat-NVS HLE hooks (boot becomes incomplete).
- `MULIEMU_NOIRQ` was removed; not present now.
- `--tick-scale N` (default 8), `--unlock-shell`, `--dump-mem ADDR:LEN`,
  `--dump-tcb`, `--mmio-all`, `--trace`.

## What works

- From-scratch ARM7TDMI interpreter (ARM+Thumb, modes, banked regs, exceptions,
  LDM/STM, MRS/MSR, SWP, multiply, SWI).
- Memory map: ROM 0x0, SRAM 0x02000000 (64 KiB), flash 0x01000000,
  EEPROM 0x04000000 (64 KiB), MMIO 0x03000000.
- IRQ controller 0x03808000 (ack-on-read of 0x...074), systick 0x03005400
  (IRQ 52), UART 0x03003800.
- NORTi/µITRON bootstrap, `.data/.bss`, kernel arrays, task creation, SSM.
- Serial EEPROM controller model at 0x03003000/0x03003100.
- Flat logical NVS HLE at `0x2B240` (read) / `0x2B26C` (write).
- PTY/terminal plumbing; external `ps3_syscon_uart_script.py` previously got
  `version` -> `v1.0.0_k1` and `revision` -> `0B8E`.
- `--unlock-shell` patches the shell access words (82 records at ROM 0x3F30C,
  12 bytes each, access word at +8).
- `--dump-tcb`, `--dump-mem`, PTY and raw terminal are functional.

## CURRENT REGRESSION (the problem to fix)

The shell no longer starts. At 100M instructions the CPU is idle and the
CONSOLE task is asleep; no `[mullion]$` is printed.

Root chain:

1. CONSOLE task entry `0xDFEC` runs, calls `delay_ms(500)` via `0xDFF2`.
2. It should wake from a timeout, then `console_init` `0xE0AA`, then
   `shell_handler` `0xDDEC`.
3. The timeout delta queue does not advance: CONSOLE TCB
   `timeout_delta` (+0x2C) stays `490` (0x1EA) even after 100M instructions.
4. With the delay patched out (`/tmp/nodelay.bin`), the shell reaches
   `shell_handler` and immediately calls `slp_tsk` at `0xDE0A`; the cyclic
   wake handler `0xE034` runs, but the task is never made ready.
5. Result: both `delay_ms` timeout and `slp_tsk` wake are broken.

Key guest state/findings:

- TCB array base `0x20067FC`, TCB size 48.
- Task 5 (CONSOLE) TCB = `0x20068BC`; `tstat` +0x0E = 0x04 (WAI),
  `wait_factor` +0x12 = 0, `timeout_delta` +0x2C = 490.
- KCB = `0x2001B60`; timeout/delta head `KCB+0x0C` = `0x2001B6C`.
- At 30M, `[KCB+0x0C] = 0x20067FC` (TCB0/SSM). TCB0's timeout_delta is 0,
  but TCB0 is never unlinked. TCB0 is WAI with wait_factor 0.
- The timeout pass is `rtos_tick_handler` `0x60BC`, especially:
  - `0x60E4` loads head delta, `0x6108` is the expire path,
  - `0x6104` branches to `0x61F4` after decrementing a non-expired head.
  `arm_timeout` is `0x1AF48`.
- CONSOLE TCB stack seems near `0x20026F8..0x200327C` (note: config record 5 is
  `size=0x400/base=0x200247C`, record 6 `size=0xA00/base=0x200287C`; task/config
  numbering has been confusing — verify rather than trusting the docs).

Separate/follow-on symptom (periodic reset):

- At icount ~273,354,994 the firmware branches to 0 (`PC=0`) and restarts.
- Exact site: `0x18E5E` Thumb `bx r3`, `r3=0`.
- The saved LR came from `pop {r3}` at `0x18E5C`, address `0x2002704`.
- `0x2002704` was overwritten with 0 by code at `0xFF1E` (`0x20026F8..0x200270C`),
  destroying function `0x18DE4`'s saved LR. Same class of stack/task-state
  corruption as the timeout/wake issue.
- At reset the reported current TCB was `0x20068BC`, id 5 (CONSOLE), but the
  call chain looked like console/message/print code (`0xFEF6`, `0xFF1E`,
  `0x19F44`, `0x1A0xx`, `0x18DE4`).
- This is **not** a hardware watchdog and **not** caused by pressing Enter.

## What was changed during the failed investigation

These changes were added and mostly reverted; verify carefully:

- Added then removed: console cyclic-wake HLE at `0xE034`, BX-to-zero stack
  heuristics, `--no-hdmi`, `--no-commrecv`, `--shell-only`, `--big-stack`,
  graceful reset on invalid PC, reset-output muting, UART `mute_tx` setter
  (note: `mute_tx` field/checks remain, but nothing currently sets it true).
- The NVS HLE is gated by `MULIEMU_NO_HLE` and only active before 20M
  instructions (this gating was an experiment; remove it if it hurts).
- A correct-looking ARM LDM fix was added then reverted:
  do **not** write back the base if the base register is in the register list.
  Re-apply this; it may fix queue/list corruption:
  `if (W && !(list & (1u << rn))) write_reg(rn, new_base);`
- `irq_pending()` was temporarily changed to suppress nested IRQs; current
  source uses the simple `(pending_ & enabled_)` test. Check it.

## Highest-priority next steps

1. `git init` and commit the current source before touching anything.
2. Instrument/verify these kernel paths against the real semantics:
   - `delay_ms` `0x30790` / veneer `0x3078C` (sets WAI, wait_factor 2,
     timeout_delta 490);
   - `slp_tsk` `0x300A4` / veneer `0x300A0`;
   - `iwup_tsk` `0x30350` / veneer `0x3034C`;
   - `arm_timeout` `0x1AF48`, cancel `0x1AED8`;
   - `rtos_tick_handler` `0x60BC`.
3. Re-check ARM/Thumb `LDM`/`STM` edge cases (base in list, writeback, PC/^),
   `STRH/LDRH` immediate/register, and `SWP`. The symptom is corrupted
   task/wait/ready queues. Fixing the queue corruption should fix both the
   stalled shell and the periodic reset.
4. Review the flat-NVS HLE: it returns to `LR` without executing the real
   function prologue; make sure return registers/flags match what callers
   expect (success status 0, Z=1). Try gating/removing it if in doubt.
5. Only after timeout/wake works, re-evaluate the periodic reset at 0x18E5E.
   If it still occurs, the next suspect is a task returning to a null link /
   console stack overflow, not a hardware watchdog.
6. Re-run `scripts/smoke.sh` and a PTY test that asserts
   `version -> v1.0.0_k1` and `revision -> 0B8E`.
7. Keep `--tick-scale 8` for interactive testing; exact 2ms (`--tick-scale 1`)
   previously dropped bytes/crashed. Do not treat that as the primary bug yet.

## Known-good guest values

- Firmware: COK-001 v1.0.0_k1, 393216 bytes.
- Version output: `v1.0.0_k1`
- `revision`: `0B8E`
- `bestat get`: `(PowerOff State)` in the initial state.
- Default EEPROM: 64 KiB, 0xFF-filled, patched:
  - 0x3280=0x0A, 0x3281=0x1E, 0x3282=0x00
  - 0x3900=0x00, 0x3904=0xFF, 0x3961=0x00, 0x3962=0x08
- Console mode cell: 0x2000C24 = 0 (shell/CXRF).
- LabStation flag: 0x2000F80 must be non-zero for `uart_print_blocking`
  to emit anything (0xFF is fine; 0 suppresses UART output).
- Prompt flag: 0x2000C38.

## Useful ROM addresses

- `0xDFEC` console_task_main, `0xDFF2` delay_ms(500) call,
  `0xE0AA` console_init, `0xE034` console cyclic wake,
  `0xDDEC` shell_handler, `0xDE0A` shell slp_tsk,
  `0x17F90` uart_print_blocking, `0x17F46` uart_putc_nb.
- `0x2B240` nvs_read, `0x2B26C` nvs_write.
- `0x300A4` slp_tsk impl, `0x30350` iwup_tsk impl, `0x30790` delay_ms impl.
- `0x60BC` rtos_tick_handler, `0x1AF48` arm_timeout, `0x1AED8` cancel_timeout.
- `0x4194` IRQ entry, `0x426C` ret_int, `0x5C80` timer_tick_isr,
  `0x5C6E` irq_dispatch_from_table.
- `0x18DE4` HDMI/AV-ish register helper whose corrupted return causes reset.
- `0x3F30C` shell command table, `0x3F900` SC class descriptor table.

Read `README.md` for feature descriptions, `TODO.md` for the roadmap, and the
HTML reverse-engineering wiki for authoritative semantics. Good luck — the
project is very close, but the kernel queue/timeout emulation is the current
wall.
