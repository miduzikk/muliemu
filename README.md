# muliemu — a Mullion (PS3 syscon) emulator

`muliemu` is a from-scratch C++ emulator for the PlayStation 3 **Mullion**
syscon (CXR713F / CXR713120-201GB), the ARM7TDMI companion chip that brings a
fat PS3 to life.  It boots the real reference firmware
`COK-001_v1.0.0_k1.bin` and runs the NORTi v4 (µITRON 4.0) kernel that the
firmware is built on.

This is the first milestone of the project.  It is deliberately a small,
readable interpreter rather than a QEMU fork: every ARM7TDMI instruction,
banked register, exception and peripheral is under our control, which matters
for a chip this deeply tied to board power sequencing.

> **Firmware is not included.**  You must supply your own dump from hardware
> you legally own.  See [Legal](#legal) and `NOTICE`.

**Status at a glance**

| Area | State |
| --- | --- |
| ARM7TDMI core | ARM + Thumb, exceptions, banked registers, LDM/STM/SWP |
| Reference firmware | `COK-001 v1.0.0_k1` boots to the interactive shell |
| Console | CXRF shell + CXR factory packet protocol |
| Kernel | NORTi/µITRON scheduler, tasks, timeout queue, cyclic handlers |
| Storage | Persistent `eeprom.bin`, CXR `EEP GET/SET`, flat NVS HLE |
| Time | RTC `getrtc` from host local time; 2 ms RTOS tick |
| Front panel | LED modes/output and buzzer logged; piezo tone played on host |
| Platforms | Linux (PTY/terminal/audio), Windows `.exe` (MSVC/MinGW/Zig) |
| Newer firmware | `v1.5.1_k2` / `COK-002 v1.1.3_k1` boot the kernel, shell not yet |

## Quick start

```sh
git clone https://github.com/miduzikk/muliemu
cd muliemu

cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j

# supply your own firmware dump, e.g. COK-001_v1.0.0_k1.bin
./build/muliemu /path/to/COK-001_v1.0.0_k1.bin --term
```

A persistent `eeprom.bin` is created in the working directory on first run.

## Build

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

Requires a C++17 compiler and CMake.  No external dependencies for the native
build.  Windows cross-builds can use MinGW-w64 or Zig (see
[Windows build](#windows-build)).

## Run

Put the firmware next to the binary (or pass `--rom` / a positional path):

```sh
./build/muliemu --rom ../COK-001_v1.0.0_k1.bin
./build/muliemu ../COK-001_v1.0.0_k1.bin --term
```

Useful options:

| Option | Meaning |
| --- | --- |
| `--rom PATH` / positional | firmware image (default: `COK-001_v1.0.0_k1.bin`) |
| `--eeprom PATH` | NVS/EEPROM image (default: `./eeprom.bin`, auto-created) |
| `--save-eeprom PATH` | persist to this file instead of the input path |
| `--max-instructions N` | stop after N instructions |
| `--trace` | instruction trace to stderr |
| `--trace-start N --trace-end N` | trace window |
| `--mmio-trace` | log unmapped MMIO accesses |
| `--mmio-all` | log every MMIO access |
| `--dump-tcb` | dump NORTi task control blocks and blocked stacks |
| `--no-buzzer` | disable host audio for the front-panel piezo buzzer |
| `--term` | raw interactive UART terminal on stdin |
| `--pty` | expose the UART as a pseudo-terminal |
| `--pty-link PATH` | create a stable symlink to the PTY |
| `--tick-scale N` | RTOS tick period multiplier (default 8) |
| `--unlock-shell` | bypass shell access and CXR authentication conditions |
| `--console-mode N` | force console mode 0 (CXRF) or 2 (CXR packet) |
| `--cxr` / `--cxrf` | aliases for `--console-mode 2` / `--console-mode 0` |
| `--script PATH` | preload bytes into the UART RX FIFO |
| `--no-stdin` | batch mode, no terminal input |

The NVS EEPROM is persistent: on first run the emulator creates
`./eeprom.bin` from its minimal built-in image, loads it on later runs, and
writes it back on exit and every 20M instructions.  `--eeprom PATH` selects a
different image; a forced `--cxr`/`--cxrf` console mode is not written back to
the file.

The front panel is partially modelled.  Requested LED modes
(`0x2000C73/74`), the LED output pin (`0x3007130` bit 2) and the piezo buzzer
PWM block (`0x3007120..28`) are logged to stderr as `[panel] ...` / `[buzzer]
...` lines.  Each `buzzer_ring` call (`0x114A8`) is also played on the host as
a ~2048 Hz PS3-style tone; `--no-buzzer` disables only the audio, not the log.
Note that v1.0.0_k1's own LED hardware hooks are empty stubs, so the firmware
records LED modes but rarely drives the physical LED pin.

The UART is wired to stdout/stdin and the firmware's `[mullion]$` shell is
reachable.  `--term` puts the local stdin into raw mode so the firmware's own
line editor handles every keystroke; line endings are normalised to the CRLF
pair the shell expects.

Many shell commands are authentication-gated.  `scopen` is only partially
validated, so for development use `--unlock-shell` to make the whole command
table reachable.

For host scripts and tools, `--pty` exposes the emulated UART as a regular
raw pseudo-terminal.

**CXRF** (interactive shell, console mode 0, the default):

```sh
./build/muliemu --pty --pty-link /tmp/muliemu-uart &
python3 /path/to/ps3_syscon_uart_script.py /tmp/muliemu-uart CXRF
```

**CXR** (factory packet protocol, console mode 2).  The firmware latches its
front end during SSM startup, so the mode must be selected when the emulator
starts:

```sh
./build/muliemu --cxr --pty-link /tmp/muliemu-uart &
python3 /path/to/ps3_syscon_uart_script.py /tmp/muliemu-uart CXR
```

CXR uses a different command set: `VER`, `REV SB`, `AUTH1`/`AUTH2`,
`EEP GET`/`EEP SET`, `R8`/`R16`/`R32`, etc.  The CXRF names such as `version`
and `revision` do not exist there.  `EEP GET`/`EEP SET` and `REV SB` require an
authenticated session; `--unlock-shell` bypasses that condition, e.g.
`EEP GET 3961 01` / `EEP SET 3A00 01 AA`.  Mode 2 is a bare debug monitor: SSM skips
`system_bringup_create_tasks`, so no power/thermal/fan services run and it
cannot spontaneously move to a `(PowerOff State)`/`(Fatal)` path.

A real session against the reference firmware:

```text
[mullion]$ version
v1.0.0_k1
[mullion]$ revision
0B8E
[mullion]$ bestat get
(PowerOff State)
[mullion]$ powerstate
ATA Power          : OFF
PCI Power          : OFF
RSX Power          : OFF
...
```

### Firmware selection and compatibility

The firmware path can be given as `--rom PATH` or as the first positional
argument:

```sh
./build/muliemu ../v1.5.1_k2.bin --no-stdin --max-instructions 300000
./build/muliemu --rom "../COK-002_v1.1.3_k1 (0C16).bin"
```

Reference `COK-001 v1.0.0_k1` is fully booted: kernel, SSM, CONSOLE and the
shell/CXR front ends all work.  The provided `v1.5.1_k2` and
`COK-002 v1.1.3_k1 (0C16)` images boot through the kernel and timer interrupts
to the scheduler idle loop, but do **not** reach the shell yet: the emulator's
HLE hooks and task-config offsets are still tied to the v1.0.0 layout.  Making
other revisions first-class needs a per-image symbol/config map (or fully
version-agnostic hooks) rather than more hardcoded addresses.

The link exists for the lifetime of the emulator and is removed on exit.  The
same emulator instance can also be driven from its own terminal (stdin).

The default tick scale is 8.  The exact 2 ms tick cadence
(`--tick-scale 1`) now also works: the IRQ return-link bug that used to drop
input bytes and corrupt task stacks has been fixed, so either cadence is
usable.

## What works

* ARM7TDMI interpreter: ARM + Thumb, condition codes, all multiply forms,
  load/store word/byte/halfword/signed, `LDM`/`STM` addressing modes and `^`
  exception return, `MRS`/`MSR`, `SWP`, `BX`, `SWI`, banked registers for all
  seven processor modes.
* Exceptions: reset, SWI, IRQ and undefined-instruction entry/return with
  SPSR/CPSR handling.  Mixed ARM/Thumb task ↔ kernel veneers work.
* Memory map: ROM `0x00000000`, SRAM `0x02000000` (64 KiB), program flash
  `0x01000000`, EEPROM `0x04000000`, and the MMIO window at `0x03000000`.
* Peripherals: the interrupt controller (`0x03808000`), the 2 ms RTOS tick
  timer (`0x03005400`, IRQ 52) and the polled debug UART (`0x03003800`).
* Boot chain: vector table → `early_mmio_init` → `.data`/`.bss` setup →
  `rtos_init_and_start`, including all kernel object arrays and the task
  configuration table.
* `SSM` (task 1) is dispatched and completes enough bring-up to start the
  `CONSOLE` task.
* The interactive `[mullion]$` shell is reachable over raw stdin (`--term`),
  plain piped stdin, or a PTY.  Both the `--term` path and the reference
  `ps3_syscon_uart_script.py` (CXRF mode) have been verified with
  `version`/`revision`.
* `--dump-tcb` shows the kernel state, task states and wait factors.
* RTC: `getrtc` reads host local time through the emulated battery-backed RTC
  device and prints date, weekday and time; the tick-to-second "Clock" value is
  computed by the firmware itself.
* Front-panel LED modes / output pin and buzzer ring/enable are logged, and the
  buzzer tone is played on the host (PipeWire/PulseAudio/ALSA).

## Current bring-up status

The serial NVS/EEPROM controller at `0x03003000`/`0x03003100` is modelled for
the firmware's physical command streams (`0x03`, `0xA8`, `0xA9`, `0x01`,
`0xA3`, ...), and the logical NVS read/write entry points are handled with a
flat EEPROM image.  This bypasses the firmware's log-structured store layer and
lets the shell use the same NVS offsets the old simulator documented.

`--unlock-shell` rewrites the shell command access words and patches the CXR
packet dispatcher's authentication condition checks, so authenticated commands
can be exercised without implementing `scopen` / `AUTH1`/`AUTH2`.  This is a
development aid, not a faithful security model.

Because no Cell/AV hardware is attached, some syscon services still time out
while waiting on board events.  The earlier reset/hang at roughly 150M–273M
instructions was an IRQ return-link bug (fixed; see `HANDOFF.md`), and the
spurious power-button event was an unmodelled GPIO input (also fixed).  What
remains in console mode 0 is the real Cell/AV watchdog: after roughly 600M
instructions SSM transitions to `(PowerOff State) (Fatal)`.  It is not a CPU or
shell bug.  Use `--cxr` (console mode 2) for long-running sessions because mode
2 does not create SSM or any power/thermal service.

The interactive shell works and external scripts can drive it.  The NVS
secure-store master key at offset 0x130 is not yet emulated (it is read through
the hardware doorbell path in `nvs_read_secure`), so the full `scopen` and
`AUTH1`/`AUTH2` handshakes are not validated; use `--unlock-shell` for
authenticated commands.  Remaining work is tracked in `TODO.md`: the NVS log-structured
store is bypassed with a flat image, the Cell/AV power events are not modelled,
and the front-panel devices are not fully wired up yet (the power/eject
switch inputs are modelled at their idle/released level, which removes the
spurious `(PowerOff State)`/`(Fatal)` transitions).

## Layout

```
src/cpu.hpp/.cpp    ARM7TDMI interpreter core
src/bus.hpp/.cpp    memory map, IRQ controller, systick, UART, generic MMIO
src/main.cpp        machine loop, firmware/EEPROM loading, console plumbing
```

## Windows build

The emulator is portable across Linux and Windows.  PTY mode is POSIX-only;
on Windows use `--term` (or plain stdin/stdout).  Buzzer audio uses `Beep()` on
Windows and a PipeWire/PulseAudio/ALSA WAV on Linux.

Native Windows build (MSVC or MinGW):

```bat
cmake -S . -B build -A x64
cmake --build build --config Release
build\Release\muliemu.exe --term
```

Cross-build from Linux with MinGW-w64 or Zig:

```sh
./scripts/build-windows.sh          # uses mingw-w64 if installed
ZIG=/path/to/zig ./scripts/build-windows.sh   # or Zig
```

CI builds both Linux and Windows binaries (see `.github/workflows/build.yml`).

## Legal

`muliemu` is an independent clean-room emulator.  It is not affiliated with or
endorsed by Sony.  This repository contains **no firmware, keys, bootloader or
other proprietary binaries**; `*.bin` and local EEPROM images are gitignored.
You must supply a firmware dump from hardware you legally own.  See `NOTICE`.
The project is MIT-licensed (`LICENSE`).

## References

* `SysconFirmwareReverseEngineeringPS3DeveloperWiki.html` (PS3 Developer wiki)
* `CXR713120-201GB_mullionPinout.html`
* `mullionSimulator.py` (UART-level behaviour reference, e.g. buzzer/fan)

The firmware and those reverse-engineering notes are **not** part of this
repository.  Keep your own local copies outside the tree; `*.bin` and EEPROM
images are gitignored.
