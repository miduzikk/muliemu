// muliemu - an emulator for the PS3 "Mullion" syscon (CXR713F / CXR713120).
//
// This first milestone boots the reference COK-001 v1.0.0_k1 firmware on a
// from-scratch ARM7TDMI interpreter, brings up the NORTi kernel, the RTOS
// tick timer and the debug UART, and exposes the serial console.

#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <string>
#include <thread>
#include <vector>

#include <signal.h>

#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#include <conio.h>
#include <fcntl.h>
#include <io.h>
#ifndef STDIN_FILENO
#define STDIN_FILENO 0
#endif
#define popen _popen
#define pclose _pclose
#else
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>
#endif

#include "bus.hpp"
#include "cpu.hpp"

namespace {

volatile sig_atomic_t g_stop = 0;

void on_sigint(int) { g_stop = 1; }

bool read_file(const std::string& path, std::vector<uint8_t>& out) {
  std::FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return false;
  std::fseek(f, 0, SEEK_END);
  long size = std::ftell(f);
  std::fseek(f, 0, SEEK_SET);
  if (size < 0) {
    std::fclose(f);
    return false;
  }
  out.resize(static_cast<size_t>(size));
  size_t got = std::fread(out.data(), 1, out.size(), f);
  std::fclose(f);
  return got == out.size();
}

std::string find_firmware(const std::string& explicit_path) {
  if (!explicit_path.empty()) return explicit_path;
  const char* candidates[] = {
      "COK-001_v1.0.0_k1.bin",
      "../COK-001_v1.0.0_k1.bin",
      "../../COK-001_v1.0.0_k1.bin",
      "firmware.bin",
  };
  for (const char* c : candidates) {
    std::FILE* f = std::fopen(c, "rb");
    if (f) {
      std::fclose(f);
      return c;
    }
  }
  return "COK-001_v1.0.0_k1.bin";
}

// Build a minimally valid EEPROM/NVS image when the user did not supply one.
// The important byte for this milestone is NVS 0x3961: a zero there selects
// the normal CXRF interactive shell instead of the packet/factory front end.
std::vector<uint8_t> default_eeprom() {
  // Minimal factory-like NVS image: erased log area plus the handful of
  // configuration bytes the reference firmware needs for a normal boot.
  std::vector<uint8_t> data(0x10000, 0xFF);
  data[0x3280] = 0x0A;  // power-button hold threshold 1 (x100 ms)
  data[0x3281] = 0x1E;  // power-button hold threshold 2 (x100 ms)
  data[0x3282] = 0x00;  // power-button mode
  data[0x3900] = 0x00;  // SSM configuration byte
  data[0x3904] = 0xFF;  // LabStation mode disabled
  data[0x3961] = 0x00;  // console mode 0 (interactive shell)
  data[0x3962] = 0x08;  // default line-config table index (115200 8N1)
  return data;
}


// Play the front-panel piezo tone on the host.  The COK-001 buzzer is a clean
// ~2048 Hz tone with a soft envelope; we try PipeWire/PulseAudio/ALSA players
// and fall back silently if none is available.  Called from a detached thread
// so the emulator never blocks on audio.
void play_buzzer_tone(int count) {
  if (count < 1) count = 1;
  if (count > 32) count = 32;
  std::thread([count]() {
#ifdef _WIN32
    for (int i = 0; i < count; ++i) {
      ::Beep(2048, 95);
      if (i + 1 < count) ::Sleep(85);
    }
    return;
#endif
    constexpr int sr = 44100;
    constexpr double pi = 3.14159265358979323846;
    constexpr double freq = 2048.0;
    constexpr double dur = 0.095;
    constexpr double gap = 0.085;
    const int n = static_cast<int>(sr * dur);
    const int g = static_cast<int>(sr * gap);
    const int fade_in = static_cast<int>(sr * 0.004);
    const int fade_out = static_cast<int>(sr * 0.025);
    std::vector<int16_t> pcm;
    pcm.reserve(static_cast<size_t>(n + g) * count);
    for (int b = 0; b < count; ++b) {
      for (int i = 0; i < n; ++i) {
        double env = 1.0;
        if (i < fade_in) env = static_cast<double>(i) / (fade_in ? fade_in : 1);
        else if (i >= n - fade_out)
          env = static_cast<double>(n - i) / (fade_out ? fade_out : 1);
        double t = static_cast<double>(i) / sr;
        double sig = std::sin(2 * pi * freq * t) +
                     0.12 * std::sin(4 * pi * freq * t);
        double v = sig * env * 11000.0;
        if (v > 32767) v = 32767;
        if (v < -32768) v = -32768;
        pcm.push_back(static_cast<int16_t>(v));
      }
      if (b + 1 < count)
        for (int i = 0; i < g; ++i) pcm.push_back(0);
    }
    uint32_t data_bytes = static_cast<uint32_t>(pcm.size() * 2);
    uint32_t riff_size = 36 + data_bytes;
    uint32_t byte_rate = sr * 2;
    unsigned char h[44] = {};
    std::memcpy(h, "RIFF", 4);
    h[4] = riff_size; h[5] = riff_size >> 8; h[6] = riff_size >> 16;
    h[7] = riff_size >> 24;
    std::memcpy(h + 8, "WAVEfmt ", 8);
    h[16] = 16; h[20] = 1; h[22] = 1;
    h[24] = static_cast<unsigned char>(sr);
    h[25] = static_cast<unsigned char>(sr >> 8);
    h[26] = static_cast<unsigned char>(sr >> 16);
    h[27] = static_cast<unsigned char>(sr >> 24);
    h[28] = static_cast<unsigned char>(byte_rate);
    h[29] = static_cast<unsigned char>(byte_rate >> 8);
    h[30] = static_cast<unsigned char>(byte_rate >> 16);
    h[31] = static_cast<unsigned char>(byte_rate >> 24);
    h[32] = 2; h[34] = 16;
    std::memcpy(h + 36, "data", 4);
    h[40] = static_cast<unsigned char>(data_bytes);
    h[41] = static_cast<unsigned char>(data_bytes >> 8);
    h[42] = static_cast<unsigned char>(data_bytes >> 16);
    h[43] = static_cast<unsigned char>(data_bytes >> 24);
    const char* players[] = {"pw-play - 2>/dev/null", "paplay 2>/dev/null",
                             "aplay -q - 2>/dev/null"};
    for (const char* cmd : players) {
      std::FILE* p = ::popen(cmd, "w");
      if (!p) continue;
      std::fwrite(h, 1, sizeof(h), p);
      std::fwrite(pcm.data(), 2, pcm.size(), p);
      if (::pclose(p) == 0) break;
    }
  }).detach();
}

void usage(const char* argv0) {
  std::fprintf(stderr,
               "usage: %s [firmware.bin] [options]\n"
               "  --rom PATH          firmware image (default COK-001_v1.0.0_k1.bin)\n"
               "  --eeprom PATH       NVS/EEPROM image (default: ./eeprom.bin, auto-created)\n"
               "  --save-eeprom PATH  write EEPROM to this file instead of the input path\n"
               "  --max-instructions N\n"
               "  --trace             instruction trace to stderr\n"
               "  --trace-start N --trace-end N\n"
               "  --mmio-trace        log unmapped MMIO accesses\n"
               "  --mmio-all          log every MMIO access\n"
               "  --script PATH       preload serial input from a file\n"
               "  --no-stdin          do not read stdin\n"
               "  --term              raw interactive UART terminal on stdin\n"
               "  --pty               expose the UART as a pseudo-terminal\n"
               "  --pty-link PATH     additionally symlink the PTY to PATH\n"
               "  --dump-tcb          dump task control blocks and stacks\n"
               "  --no-buzzer         disable host audio for the piezo buzzer\n"
               "  --tick-scale N      slow the RTOS tick timer by a factor of N\n"
               "  --unlock-shell      dev bypass: allow authenticated shell/CXR commands\n"
               "  --console-mode N    force console mode 0 (CXRF shell) or 2 (CXR packet)\n"
               "  --cxr               alias for --console-mode 2\n"
               "  --cxrf              alias for --console-mode 0\n"
               "  --dump-mem ADDR:LEN dump emulator memory at exit (hex)\n",
               argv0);
}

}  // namespace

int main(int argc, char** argv) {
  std::string rom_path;
  std::string eeprom_path;
  std::string save_eeprom_path;
  std::string script_path;
  uint64_t max_instructions = 0;
  bool trace = false;
  bool mmio_trace = false;
  bool mmio_all = false;
  bool use_pty = false;
  bool raw_terminal = false;
  std::string pty_link;
  bool no_stdin = false;
  bool dump_tcb = false;
  bool unlock_shell = false;
  bool no_buzzer = false;
  int console_mode = -1;
  std::string dump_mem;
  uint32_t tick_scale = 8;
  uint64_t trace_start = 0;
  uint64_t trace_end = UINT64_MAX;

  for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];
    auto need = [&](const char* what) -> std::string {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "muliemu: %s needs a value\n", what);
        std::exit(2);
      }
      return argv[++i];
    };
    if (arg == "--rom") rom_path = need("--rom");
    else if (arg == "--eeprom") eeprom_path = need("--eeprom");
    else if (arg == "--save-eeprom") save_eeprom_path = need("--save-eeprom");
    else if (arg == "--script") script_path = need("--script");
    else if (arg == "--max-instructions")
      max_instructions = std::strtoull(need("--max-instructions").c_str(),
                                       nullptr, 0);
    else if (arg == "--trace-start")
      trace_start = std::strtoull(need("--trace-start").c_str(), nullptr, 0);
    else if (arg == "--trace-end")
      trace_end = std::strtoull(need("--trace-end").c_str(), nullptr, 0);
    else if (arg == "--trace") trace = true;
    else if (arg == "--mmio-trace") mmio_trace = true;
    else if (arg == "--mmio-all") mmio_all = true;
    else if (arg == "--pty") use_pty = true;
    else if (arg == "--pty-link") {
      pty_link = need("--pty-link");
      use_pty = true;
    } else if (arg == "--term") raw_terminal = true;
    else if (arg == "--no-stdin") no_stdin = true;
    else if (arg == "--dump-tcb") dump_tcb = true;
    else if (arg == "--no-buzzer") no_buzzer = true;
    else if (arg == "--unlock-shell") unlock_shell = true;
    else if (arg == "--console-mode")
      console_mode = static_cast<int>(
          std::strtol(need("--console-mode").c_str(), nullptr, 0));
    else if (arg == "--cxr") console_mode = 2;
    else if (arg == "--cxrf") console_mode = 0;
    else if (arg == "--dump-mem") dump_mem = need("--dump-mem");
    else if (arg == "--tick-scale")
      tick_scale = static_cast<uint32_t>(
          std::strtoul(need("--tick-scale").c_str(), nullptr, 0));
    else if (arg == "-h" || arg == "--help") {
      usage(argv[0]);
      return 0;
    } else if (!arg.empty() && arg[0] != '-' && rom_path.empty()) {
      // Convenience: allow `muliemu firmware.bin` as well as --rom.
      rom_path = arg;
    } else {
      std::fprintf(stderr, "muliemu: unknown option %s\n", arg.c_str());
      usage(argv[0]);
      return 2;
    }
  }

  rom_path = find_firmware(rom_path);
  std::vector<uint8_t> rom;
  if (!read_file(rom_path, rom)) {
    std::fprintf(stderr, "muliemu: cannot read firmware '%s': %s\n",
                 rom_path.c_str(), std::strerror(errno));
    return 1;
  }

  // The NVS EEPROM is a real, persistent file.  If the user did not pass
  // --eeprom, use (and create on first run) "eeprom.bin" in the working
  // directory, then load/save it automatically.
  const std::string eeprom_file = eeprom_path.empty() ? "eeprom.bin" : eeprom_path;
  std::vector<uint8_t> eeprom;
  bool eeprom_created = false;
  if (!read_file(eeprom_file, eeprom)) {
    if (!eeprom_path.empty()) {
      std::fprintf(stderr, "muliemu: cannot read EEPROM '%s': %s\n",
                   eeprom_file.c_str(), std::strerror(errno));
      return 1;
    }
    eeprom = default_eeprom();
    eeprom_created = true;
  }
  if (eeprom.size() < 0x10000) eeprom.resize(0x10000, 0xFF);
  // Preserve the stored console-mode byte: a forced --cxr/--cxrf must not be
  // written back to the EEPROM image.
  const uint8_t eeprom_mode_byte = eeprom[0x3961];

  if (unlock_shell) {
    // Development bypass: rewrite the access word of every shell command so
    // the dispatcher accepts it without scopen authentication.
    for (int i = 0; i < 82; ++i) {
      uint32_t off = 0x3F30C + i * 12 + 8;
      if (off + 4 <= rom.size()) {
        rom[off + 0] = 0xFF;
        rom[off + 1] = 0xFF;
        rom[off + 2] = 0xFF;
        rom[off + 3] = 0xFF;
      }
    }
    // Also bypass the CXR packet dispatcher's authentication condition checks
    // (the two `bl console_is_authed` sites at 0x1C50E and 0x1C51C).  Patch
    // each with `movs r0,#1; nop` so commands whose condition mask requires an
    // authenticated session (EEP GET/SET, R/W, REV SB, ...) are reachable
    // without implementing AUTH1/AUTH2.  Do NOT patch console_is_authed
    // globally: that would also un-gate firmware log output and corrupt the
    // packet stream.
    static const uint8_t auth_bypass[] = {0x01, 0x20, 0x00, 0xBF};
    const uint32_t sites[] = {0x1C50E, 0x1C51C};
    for (uint32_t site : sites) {
      if (site + 4 <= rom.size()) {
        for (int i = 0; i < 4; ++i) rom[site + i] = auth_bypass[i];
      }
    }
    // For dev convenience also turn every condition-mismatch stub into a
    // branch to the dispatch-success path (0x1C582): invalid mode, auth,
    // BootEnable, BE power and OS-boot conditions are then not enforced.
    struct CondBypass { uint32_t at; uint8_t lo, hi; };
    static const CondBypass bypasses[] = {
        {0x1C4F6, 0x44, 0xE0}, {0x1C524, 0x2D, 0xE0},
        {0x1C546, 0x1C, 0xE0}, {0x1C55E, 0x10, 0xE0},
        {0x1C576, 0x04, 0xE0},
    };
    for (const auto& b : bypasses) {
      if (b.at + 2 <= rom.size()) {
        rom[b.at] = b.lo;
        rom[b.at + 1] = b.hi;
      }
    }
  }

  muliemu::Bus bus;
  bus.load_rom(rom);
  bus.load_eeprom(eeprom);

  // The firmware latches the console front end once during SSM startup:
  //   mode 0 = interactive shell (CXRF), mode 1 = hardware debug strap,
  //   mode 2 = packet protocol (CXR, selected by a non-zero NVS 0x3961).
  // Debug modes force line index 7 (57600 8N1); the baud rate is not modelled.
  if (console_mode >= 0) {
    if (console_mode == 1) {
      bus.eeprom()[0x3961] = 0x00;
      bus.write32(0x03101080, bus.read32(0x03101080) | 0x2);
    } else if (console_mode == 2) {
      bus.eeprom()[0x3961] = 0x02;
      bus.write32(0x03101080, bus.read32(0x03101080) & ~0x2u);
    } else {
      bus.eeprom()[0x3961] = 0x00;
      bus.write32(0x03101080, bus.read32(0x03101080) & ~0x2u);
    }
  }

  const std::string persist_eeprom =
      save_eeprom_path.empty() ? eeprom_file : save_eeprom_path;
  auto write_eeprom_file = [&](const std::string& path) {
    if (path.empty()) return;
    uint8_t forced_mode = bus.eeprom()[0x3961];
    bus.eeprom()[0x3961] = eeprom_mode_byte;
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (f) {
      std::fwrite(bus.eeprom().data(), 1, bus.eeprom().size(), f);
      std::fclose(f);
    }
    bus.eeprom()[0x3961] = forced_mode;
  };
  if (eeprom_created) write_eeprom_file(persist_eeprom);

  bus.set_tick_scale(tick_scale);
  bus.trace_unknown = mmio_trace;
  bus.trace_mmio = mmio_all;
  bus.trace_stream = stderr;

  bus.panel().on_change = [](int led1, int led2, bool led_out, bool buzzer) {
    std::fprintf(stderr, "\n[panel] LED1=%d LED2=%d led_out=%s buzzer=%s\n",
                 led1, led2, led_out ? "ON" : "OFF",
                 buzzer ? "ON" : "OFF");
  };
  bus.panel().on_buzzer_ring = [no_buzzer](int mode, int period, int count) {
    std::fprintf(stderr,
                 "\n[buzzer] ring mode=%d period=%d count=%d (2048 Hz)\n",
                 mode, period, count);
    if (!no_buzzer) play_buzzer_tone(count);
  };

  std::setvbuf(stdout, nullptr, _IONBF, 0);

  int pty_master = -1;
  std::string pty_slave;
#ifndef _WIN32
  if (use_pty) {
    pty_master = ::posix_openpt(O_RDWR | O_NOCTTY);
    if (pty_master >= 0 && ::grantpt(pty_master) == 0 &&
        ::unlockpt(pty_master) == 0) {
      char* name = ::ptsname(pty_master);
      if (name) pty_slave = name;
      int flags = ::fcntl(pty_master, F_GETFL, 0);
      ::fcntl(pty_master, F_SETFL, flags | O_NONBLOCK);
      struct termios ptio;
      if (::tcgetattr(pty_master, &ptio) == 0) {
        ::cfmakeraw(&ptio);
        ::tcsetattr(pty_master, TCSANOW, &ptio);
      }
    } else {
      std::fprintf(stderr, "muliemu: could not create PTY\n");
      if (pty_master >= 0) ::close(pty_master);
      pty_master = -1;
    }
  }

  if (!pty_slave.empty()) {
    if (!pty_link.empty()) {
      ::unlink(pty_link.c_str());
      if (::symlink(pty_slave.c_str(), pty_link.c_str()) != 0)
        std::fprintf(stderr, "muliemu: could not create symlink %s\n",
                     pty_link.c_str());
    }
    std::fprintf(stderr, "muliemu: UART PTY ready: %s\n", pty_slave.c_str());
    if (!pty_link.empty())
      std::fprintf(stderr, "muliemu: UART PTY link:  %s\n",
                   pty_link.c_str());
  }
#else
  if (use_pty) {
    std::fprintf(stderr,
                 "muliemu: --pty/--pty-link are not available on Windows; "
                 "use --term\n");
    use_pty = false;
  }
#endif

  bool feed_last_cr = false;
  bool feed_swallow_lf = false;
  auto feed_uart = [&](uint8_t byte, bool terminal) {
    if (feed_swallow_lf) {
      feed_swallow_lf = false;
      if (byte == '\n') return;
    }
    if (terminal && byte == '\r') {
      bus.uart().inject('\r');
      bus.uart().inject('\n');
      feed_swallow_lf = true;
      feed_last_cr = false;
      return;
    }
    if (byte == '\r') {
      bus.uart().inject('\r');
      feed_last_cr = true;
      return;
    }
    if (byte == '\n') {
      if (!feed_last_cr) bus.uart().inject('\r');
      bus.uart().inject('\n');
      feed_last_cr = false;
      return;
    }
    bus.uart().inject(byte);
    feed_last_cr = false;
  };

  bus.uart_tx = [&](uint8_t byte) {
    std::fputc(byte, stdout);
#ifndef _WIN32
    if (pty_master >= 0) {
      (void)::write(pty_master, &byte, 1);
    }
#endif
  };

  muliemu::Cpu cpu(bus);
  cpu.reset();
  cpu.trace = trace;
  cpu.trace_start = trace_start;
  cpu.trace_end = trace_end;

  ::signal(SIGINT, on_sigint);

  // Optionally preload input (useful for reproducible smoke tests).
  if (!script_path.empty()) {
    std::vector<uint8_t> script;
    if (!read_file(script_path, script)) {
      std::fprintf(stderr, "muliemu: cannot read script '%s'\n",
                   script_path.c_str());
      return 1;
    }
    for (uint8_t b : script) feed_uart(b, false);
  }

  std::fprintf(stderr,
               "muliemu: loaded %zu bytes of firmware from %s\n"
               "muliemu: EEPROM %zu bytes %s %s, stored 0x3961=%02X\n",
               rom.size(), rom_path.c_str(), eeprom.size(),
               eeprom_created ? "created" : "loaded", persist_eeprom.c_str(),
               eeprom_mode_byte);

#ifndef _WIN32
  struct termios saved_termios;
#endif
  bool termios_active = false;
  if (raw_terminal) {
    std::fprintf(stderr,
                 "muliemu: UART terminal ready (press Ctrl-C to exit)\n"
                 "muliemu: note: scopen auth is not fully validated yet; use "
                 "--unlock-shell for privileged commands\n");
#ifndef _WIN32
    if (::isatty(STDIN_FILENO) &&
        ::tcgetattr(STDIN_FILENO, &saved_termios) == 0) {
      struct termios raw = saved_termios;
      ::cfmakeraw(&raw);
      if (::tcsetattr(STDIN_FILENO, TCSANOW, &raw) == 0)
        termios_active = true;
    }
#else
    _setmode(_fileno(stdin), _O_BINARY);
#endif
  }

  bool no_irq = std::getenv("MULIEMU_NOIRQ") != nullptr;
  uint8_t stdin_buf[256];
#ifdef _WIN32
  (void)pty_master;
  (void)termios_active;
  (void)stdin_buf;
#endif
  uint64_t poll_counter = 0;
  uint64_t last_eeprom_save = 0;

  while (!g_stop) {
    cpu.set_irq_line(!no_irq && bus.irq_pending());
    cpu.step();
    bus.tick(1);

    // Persist the NVS periodically so a crash or force-quit does not lose
    // writes (the firmware writes via both the flat HLE and the serial
    // controller, so a dirty flag would need to cover several paths).
    if (cpu.icount() - last_eeprom_save >= 20000000) {
      last_eeprom_save = cpu.icount();
      write_eeprom_file(persist_eeprom);
    }

#ifdef _WIN32
    if (!no_stdin && (poll_counter++ & 0xFF) == 0) {
      while (_kbhit()) {
        int ch = _getch();
        if (ch == 0 || ch == 0xE0) {  // special key prefix
          if (_kbhit()) _getch();
          continue;
        }
        feed_uart(static_cast<uint8_t>(ch), false);
      }
    }
#else
    if ((poll_counter++ & 0xFF) == 0) {
      struct pollfd fds[2];
      int nfds = 0;
      int stdin_idx = -1, pty_idx = -1;
      if (!no_stdin) {
        fds[nfds] = {STDIN_FILENO, POLLIN, 0};
        stdin_idx = nfds++;
      }
      if (pty_master >= 0) {
        fds[nfds] = {pty_master, POLLIN, 0};
        pty_idx = nfds++;
      }
      int ready = nfds ? ::poll(fds, nfds, 0) : 0;
      if (ready > 0) {
        if (stdin_idx >= 0 && (fds[stdin_idx].revents & POLLIN)) {
          ssize_t n = ::read(STDIN_FILENO, stdin_buf, sizeof(stdin_buf));
          if (n > 0 && bus.uart().mute_tx) {
            bus.uart().mute_tx = false;
            bus.uart().inject('\r');
            bus.uart().inject('\n');
          }
          for (ssize_t i = 0; i < n; ++i)
            feed_uart(stdin_buf[i], termios_active);
        }
        if (pty_idx >= 0 && (fds[pty_idx].revents & POLLIN)) {
          ssize_t n = ::read(pty_master, stdin_buf, sizeof(stdin_buf));
          if (n > 0 && bus.uart().mute_tx) {
            bus.uart().mute_tx = false;
            bus.uart().inject('\r');
            bus.uart().inject('\n');
          }
          for (ssize_t i = 0; i < n; ++i) feed_uart(stdin_buf[i], false);
        }
      }
    }
#endif

    if (max_instructions && cpu.icount() >= max_instructions) break;
  }

  std::fprintf(stderr,
               "\nmuliemu: stopped at PC=%08X after %" PRIu64 " instructions "
               "(%" PRIu64 " IRQ, %" PRIu64 " SWI, %" PRIu64 " undefined)\n",
               cpu.pc(), cpu.icount(), cpu.stats().irqs, cpu.stats().swis,
               cpu.stats().undefined);
  std::fprintf(stderr, "muliemu: bus unknown reads=%" PRIu64
                       " writes=%" PRIu64 "\n",
               bus.unknown_reads, bus.unknown_writes);
  if (bus.trace_unknown) {
    for (const auto& rec : bus.recent_unknown) {
      std::fprintf(stderr, "  %s%d @ %08X%s%08X\n",
                   rec.write ? "write" : "read", rec.size * 8, rec.addr,
                   rec.write ? " = " : "", rec.value);
    }
  }

  if (!dump_mem.empty()) {
    uint32_t addr = 0, len = 0;
    if (std::sscanf(dump_mem.c_str(), "%x:%x", &addr, &len) == 2) {
      std::fprintf(stderr, "\n[mem] %08X..%08X\n", addr, addr + len);
      for (uint32_t i = 0; i < len; i += 16) {
        std::fprintf(stderr, "  %08X:", addr + i);
        for (uint32_t j = 0; j < 16 && i + j < len; ++j)
          std::fprintf(stderr, " %02X", bus.read8(addr + i + j));
        std::fprintf(stderr, "\n");
      }
    }
  }

  if (dump_tcb) {
    std::fprintf(stderr, "\n[tcb] KCB current=%08X\n", bus.read32(0x02001B78));
    for (int i = 0; i < 25; ++i) {
      uint32_t base = 0x020067FC + i * 48;
      uint32_t sp = bus.read32(base + 8);
      std::fprintf(stderr,
                   "  tcb[%02d] id=%02X prio=%02X stat=%02X wait=%04X "
                   "wdata=%08X wobj=%04X sp=%08X\n",
                   i, bus.read8(base + 0xC), bus.read8(base + 0xD),
                   bus.read8(base + 0xE), bus.read16(base + 0x12),
                   bus.read32(base + 0x14), bus.read16(base + 0x28), sp);
      if (sp >= 0x02000000 && sp < 0x02010000) {
        for (int j = 0; j < 8; ++j) {
          std::fprintf(stderr, "       [%08X] %08X\n", sp + 4 * j,
                       bus.read32(sp + 4 * j));
        }
      }
    }
    std::fprintf(stderr, "\n[irq-handlers]\n");
    for (int i = 0; i < 64; ++i) {
      uint32_t base = 0x020009A0 + i * 8;
      uint32_t h = bus.read32(base);
      uint32_t a = bus.read32(base + 4);
      if (h || a) std::fprintf(stderr, "  irq[%02d] handler=%08X arg=%08X\n", i, h, a);
    }
    std::fprintf(stderr, "\n[eventflags]\n");
    for (int i = 0; i < 16; ++i) {
      uint32_t base = 0x02006EBC + i * 8;
      std::fprintf(stderr, "  flg[%02d] wait=%08X pattern=%08X\n", i,
                   bus.read32(base), bus.read32(base + 4));
    }
  }

#ifndef _WIN32
  if (termios_active) ::tcsetattr(STDIN_FILENO, TCSANOW, &saved_termios);
  if (!pty_link.empty()) ::unlink(pty_link.c_str());
  if (pty_master >= 0) ::close(pty_master);
#endif

  write_eeprom_file(persist_eeprom);

  return 0;
}
