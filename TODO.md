# muliemu TODO

Status legend: `[x]` done, `[~]` in progress, `[ ]` pending.

## Foundation

- [x] Read the syscon firmware reverse-engineering wiki end to end and extract
      the CPU, RTOS, task, UART and POWERSEQ contracts.
- [x] Study the CXR713120-201GB pinout and the old UART simulator for
      front-panel behaviour.
- [x] Scaffold the C++/CMake project.

## CPU core

- [x] ARMv4T ARM-state interpreter (data processing, shifter, multiply/long
      multiply, load/store, LDM/STM, MRS/MSR, SWP, B/BL/BX, SWI).
- [x] Thumb-state interpreter (all 19 Thumb-1 formats, BL pair, BX).
- [x] Banked registers for USR/SYS/FIQ/IRQ/SVC/ABT/UND.
- [x] CPSR/SPSR, SWI/IRQ/undefined exception entry, exception return via
      `LDM {...,pc}^` and `MOVS pc,lr`.
- [x] Interrupt sampling at instruction boundaries and nesting via the
      firmware's own nesting counter.
- [ ] Add unit tests for individual instruction groups (currently validated by
      booting the real firmware).
- [ ] Audit remaining unpredictable/edge cases (PC writes, writeback aliasing,
      unaligned halfword accesses).

## Memory and devices

- [x] ROM `0x00000000` (384 KiB image), SRAM `0x02000000` (64 KiB),
      flash `0x01000000`, EEPROM `0x04000000`.
- [x] Generic 32-bit MMIO register file for clock/power/GPIO blocks.
- [x] Interrupt controller `0x03808000` (64 sources, active/EIO, ack-on-read).
- [x] 2 ms systick timer `0x03005400`, IRQ source 52.
- [x] Polled UART `0x03003800` with RX FIFO and TX byte stream.
- [x] Model the serial NVS/EEPROM controller at `0x03003000/0x03003100`:
      command parsing (`0x03`/`0xA8`/`0xA9`/`0x01`/`0xA3`), record reads,
      writes, and the completion eventflag.
- [x] Add a high-level logical NVS read/write path over a flat EEPROM image,
      bypassing the firmware's log-structured store for now.
- [x] RTC: serve `getrtc` from host local time via the RTC device context
      (8-byte BCD date block + status register).
- [x] Post the NVS completion event directly from the controller (the IRQ 22
      route still exposes a timing bug).
- [x] Fix the IRQ/line-editor timing bug so the shell is reliable at the exact
      2 ms tick period (`--tick-scale 1`).  Root cause was the IRQ return link
      and a missing halfword-SRAM store; see `HANDOFF.md`.
- [ ] Build a valid full NVS image (SCEISYS1 header, r1/r2 config blobs,
      record checksums) so SSM does not depend on erased/zero data.
- [ ] Model the full NVS log-structured store (record mapping/log replay)
      instead of the flat-image HLE path.
- [ ] Model the power/clock board events that set eventflag 3 during bring-up
      (SB/CELL attention, power-good, VRM, XDR, etc.).
- [x] Persist the NVS EEPROM to `eeprom.bin` (auto-create, load, periodic and
      exit save; forced console mode is not persisted).
- [x] Diagnose the periodic reset/hang: it was an IRQ return-link bug plus a
      dropped halfword store to SRAM, not a watchdog.  Fixed; long runs no
      longer reset.
- [ ] Model the Cell/AV watchdog / power events so services that wait on the
      board do not time out at all.  Mode 0 still reaches
      `(PowerOff State) (Fatal)` after ~600M instructions; mode 2 avoids it.
- [ ] Flash command set for FIRMUD, with a real backing store.

## Boot / RTOS

- [x] Boot `rtos_init_and_start`, kernel control block, TCB/semaphore/
      eventflag/data-queue/mutex/alarm/cyclic arrays.
- [x] Task configuration table from copied `.data`.
- [x] Dispatch `SSM` (task 1), run timer ticks, observe blocking states via
      `--dump-tcb`.
- [ ] Complete SSM early bring-up so it calls
      `system_bringup_create_tasks` and `sta_tsk(CONSOLE)`.
- [ ] Verify CONSOLE, UILED, UISW, POWERSEQ and IDLE tasks are scheduled.

## Console

- [x] Raw terminal mode (`--term`) and virtual UART PTY (`--pty`,
      `--pty-link`) for external host scripts; both verified end-to-end.
- [x] Reach the interactive `[mullion]$` shell.
- [x] Wire the line editor to stdin/stdout and normalise CRLF line endings.
- [~] `scopen` authentication: the secure-store master key at offset 0x130 is
      now returned by the emulator and reproduces the published session keys.
      The full challenge/response still needs to be validated against the host
      tooling.  Unauthenticated commands (version, revision, csum, errlog, ...)
      work.
- [~] Command coverage tests: `version`, `revision`, `bestat get` and
      `powerstate` verified; `--unlock-shell` allows authenticated commands to
      be exercised.  `bringup`/`powersw` still do not advance SSM because it is
      parked in an early hardware wait.
- [x] CXR factory packet protocol (console mode 2) via `--cxr`; verified
      `VER` and `REV SB` frames with `ps3_syscon_uart_script.py ... CXR`.
- [x] CXR EEP GET/SET over the flat NVS (with `--unlock-shell` for the auth
      condition); values persist to `eeprom.bin`.
- [ ] Full CXR command coverage (R/W windows, AUTH1/AUTH2).

## Front panel / virtual PS3

- [x] LED1/LED2 requested-mode logging and LED output-pin logging.
- [x] Buzzer hook using the simulator's 2048 Hz envelope (host audio + log).
- [ ] Fan duty/fantbl policy and thermal-zone hooks.
- [ ] UISW power/eject switch injection (idle/released level is now modelled).
- [ ] Drive POWERSEQ so the emulated syscon can attempt a full virtual PS3
      power-on and report boot-step progress (BCD markers / 0x80 running).

## Polish

- [x] Save/load EEPROM and scripted regression runs (`--save-eeprom`,
      `scripts/smoke.sh`, `scripts/ptytest.py`; ptytest verifies the shell
      banner).
- [x] CI-style smoke test: boot N instructions and assert SSM/TCB state.
- [x] End-to-end PTY test against the real `ps3_syscon_uart_script.py`
      (CXRF mode, version/revision).
- [x] Portable build: Linux + Windows (MSVC/MinGW/Zig), Windows cross-build
      script and GitHub Actions for both platforms.
- [x] Firmware selection via `--rom` or positional argument.
- [ ] Add per-firmware symbol/config maps so newer images (v1.5.1_k2,
      COK-002 v1.1.3_k1) reach the shell instead of only the kernel idle loop.
- [ ] Keep this TODO updated as each milestone lands.
