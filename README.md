# muliemu — a Mullion (PS3 syscon) emulator

> [!IMPORTANT]
> Current build is regressed: the interactive shell is stalled by a kernel
> wait/timeout bug. Read `HANDOFF.md` first before continuing development.

`muliemu` is a from-scratch C++ emulator for the PlayStation 3 **Mullion**
syscon (CXR713F / CXR713120-201GB), the ARM7TDMI companion chip that brings a
fat PS3 to life.  It boots the real reference firmware
`COK-001_v1.0.0_k1.bin` and runs the NORTi v4 (µITRON 4.0) kernel that the
firmware is built on.

This is the first milestone of the project.  It is deliberately a small,
readable interpreter rather than a QEMU fork: every ARM7TDMI instruction,
banked register, exception and peripheral is under our control, which matters
for a chip this deeply tied to board power sequencing.

## Build

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

Requires a C++17 compiler and CMake.  No external dependencies.

## Run

Put the firmware next to the binary (or pass `--rom`):

```sh
./build/muliemu --rom ../COK-001_v1.0.0_k1.bin
```

Useful options:

| Option | Meaning |
| --- | --- |
| `--rom PATH` | firmware image (default: `COK-001_v1.0.0_k1.bin`) |
| `--eeprom PATH` | NVS/EEPROM image (default: built-in minimal image) |
| `--save-eeprom PATH` | persist EEPROM on exit |
| `--max-instructions N` | stop after N instructions |
| `--trace` | instruction trace to stderr |
| `--trace-start N --trace-end N` | trace window |
| `--mmio-trace` | log unmapped MMIO accesses |
| `--mmio-all` | log every MMIO access |
| `--dump-tcb` | dump NORTi task control blocks and blocked stacks |
| `--term` | raw interactive UART terminal on stdin |
| `--pty` | expose the UART as a pseudo-terminal |
| `--pty-link PATH` | create a stable symlink to the PTY |
| `--tick-scale N` | RTOS tick period multiplier (default 8) |
| `--unlock-shell` | development bypass: allow authenticated shell commands |
| `--script PATH` | preload bytes into the UART RX FIFO |
| `--no-stdin` | batch mode, no terminal input |

The UART is wired to stdout/stdin and the firmware's `[mullion]$` shell is
reachable.  `--term` puts the local stdin into raw mode so the firmware's own
line editor handles every keystroke; line endings are normalised to the CRLF
pair the shell expects.

Many shell commands are authentication-gated.  `scopen` is only partially
validated, so for development use `--unlock-shell` to make the whole command
table reachable.

For host scripts and tools, `--pty` exposes the emulated UART as a regular
raw pseudo-terminal:

```sh
./build/muliemu --pty --pty-link /tmp/muliemu-uart &
python3 /path/to/ps3_syscon_uart_script.py /tmp/muliemu-uart CXRF
```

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

The link exists for the lifetime of the emulator and is removed on exit.  The
same emulator instance can also be driven from its own terminal (stdin).

The default tick scale is 8.  At the exact 2 ms tick cadence a remaining
IRQ/timing bug in the line editor can drop input bytes; scale 8 keeps the shell
reliable while still advancing RTOS time.  Use `--tick-scale 1` if you want to
investigate that bug.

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

## Current bring-up status

The serial NVS/EEPROM controller at `0x03003000`/`0x03003100` is modelled for
the firmware's physical command streams (`0x03`, `0xA8`, `0xA9`, `0x01`,
`0xA3`, ...), and the logical NVS read/write entry points are handled with a
flat EEPROM image.  This bypasses the firmware's log-structured store layer and
lets the shell use the same NVS offsets the old simulator documented.

`--unlock-shell` rewrites the access word of every shell command at load time
so authenticated commands can be exercised without implementing `scopen`.  This
is a development aid, not a faithful security model.

Because no Cell/AV hardware is attached, some syscon services eventually time
out and request a syscon reset (roughly every few minutes of emulated time).
The emulator lets the reset happen, but mutes UART output until the next input
and prints one warning line, so the terminal is not flooded with repeated
prompts.  Typing anything resumes the shell immediately.

The interactive shell works and external scripts can drive it.  The NVS
secure-store master key at offset 0x130 is also emulated (it matches the
published SC2TB/TB2SC keys), although the full `scopen` handshake has not been
validated yet.  Remaining work is tracked in `TODO.md`: the exact 2 ms tick
cadence still exposes an IRQ/line-editor timing bug (default `--tick-scale 8`
avoids it), the NVS log-structured store is bypassed with a flat image, and the
front-panel devices are not wired up yet.

## Layout

```
src/cpu.hpp/.cpp    ARM7TDMI interpreter core
src/bus.hpp/.cpp    memory map, IRQ controller, systick, UART, generic MMIO
src/main.cpp        machine loop, firmware/EEPROM loading, console plumbing
```

## References

* `SysconFirmwareReverseEngineeringPS3DeveloperWiki.html` (PS3 Developer wiki)
* `CXR713120-201GB_mullionPinout.html`
* `mullionSimulator.py` (UART-level behaviour reference, e.g. buzzer/fan)

The firmware and reverse-engineering notes are not part of this emulator; they
live in the parent directory.
