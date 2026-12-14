#pragma once
// System bus and on-die peripherals for the Mullion (CXR713F) syscon.

#include <cstdint>
#include <cstdio>
#include <deque>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace muliemu {

class Bus;

// ---------------------------------------------------------------------------
// Interrupt controller (MMIO 0x03808000).  Two 32-bit enable-set registers
// give 64 sources.  The active source is read from 0x...074 and the EOI is a
// write to 0x...078 (see the firmware reverse-engineering notes).
// ---------------------------------------------------------------------------
class IrqController {
 public:
  void reset();
  void raise(int source) { pending_ |= (1ull << (source & 63)); }
  void clear(int source) { pending_ &= ~(1ull << (source & 63)); }
  bool irq_pending() const { return (pending_ & enabled_) != 0; }
  int take_active();      // latch and return the highest pending source
  void eoi();

  bool read(uint32_t off, uint32_t& value);
  bool write(uint32_t off, uint32_t value);

 private:
  uint64_t enabled_ = 0;
  uint64_t pending_ = 0;
  int active_ = -1;
};

// ---------------------------------------------------------------------------
// Free-running RTOS tick timer (MMIO 0x03005400).  The firmware programs a
// reload value of 3175 and a control word of 0x0C, then unmasks IRQ source 52.
// We model one CPU instruction as one timer clock; the exact prescaler is not
// decoded in the reference image.
// ---------------------------------------------------------------------------
class Systick {
 public:
  void reset() {
    control_ = 0;
    reload_ = 0;
    counter_ = 0;
  }
  // Returns the number of timer rollovers that happened during this slice.
  int tick(uint64_t cycles, IrqController& irq);
  bool read(uint32_t off, uint32_t& value);
  bool write(uint32_t off, uint32_t value);
  void set_scale(uint32_t scale) { scale_ = scale ? scale : 1; }

 private:
  uint32_t control_ = 0;
  uint32_t scale_ = 1;
  uint32_t reload_ = 0;
  uint32_t counter_ = 0;
};

// ---------------------------------------------------------------------------
// Debug UART (MMIO 0x03003800).  RX is polled by cyclic handler 2, TX is a
// blocking, unbuffered byte stream.
// ---------------------------------------------------------------------------
class Uart {
 public:
  std::deque<uint8_t> rx;
  bool rx_latched = false;
  bool mute_tx = false;
  std::function<void(uint8_t)> tx;

  void reset() {
    rx.clear();
    rx_latched = false;
    regs_.clear();
    regs_[kStatus] = 0x20;  // TX ready
  }

  void inject(uint8_t byte) {
    rx.push_back(byte);
    rx_latched = true;
  }

  static constexpr uint32_t kBase = 0x03003800;
  static constexpr uint32_t kLineControl = 0x004;
  static constexpr uint32_t kBaudDiv = 0x008;
  static constexpr uint32_t kBaudPre = 0x00C;
  static constexpr uint32_t kControl = 0x010;
  static constexpr uint32_t kTxData = 0x014;
  static constexpr uint32_t kStatus = 0x01C;
  static constexpr uint32_t kRxData = 0x020;
  static constexpr uint32_t kFifoConfig = 0x024;
  static constexpr uint32_t kRxLevel = 0x028;

  bool read(uint32_t off, uint32_t& value);
  bool write(uint32_t off, uint32_t value);

 private:
  std::unordered_map<uint32_t, uint32_t> regs_;
};

// ---------------------------------------------------------------------------
// Front panel (power/eject switches, LEDs and piezo buzzer).  The firmware
// drives the LEDs through a GPIO output bit and sounds the buzzer through a
// small PWM block; the requested LED modes live in the UI state block.  This
// class collects those events so the frontend can log them and play the tone.
// ---------------------------------------------------------------------------
class FrontPanel {
 public:
  int led1_mode = 0;
  int led2_mode = 1;
  bool led_out = false;       // physical LED output pin (LED blink)
  bool buzzer_on = false;
  uint32_t buzzer_period = 0;
  uint32_t buzzer_freq = 0;
  int last_ring_count = 1;

  std::function<void(int, int, bool, bool)> on_change;
  std::function<void(int, int, int)> on_buzzer_ring;

  void set_led_mode(int which, int value) {
    if (value == 0xFF) return;  // API sentinel: leave unchanged
    if (which == 1) {
      if (led1_mode == value) return;
      led1_mode = value;
    } else if (which == 2) {
      if (led2_mode == value) return;
      led2_mode = value;
    } else {
      return;
    }
    notify();
  }

  void set_led_out(bool on) {
    if (led_out == on) return;
    led_out = on;
    notify();
  }

  void ring_buzzer(int mode, int period, int count) {
    if (count > 0) last_ring_count = count;
    if (on_buzzer_ring) on_buzzer_ring(mode, period, count);
  }

  void set_buzzer_hw(bool on, uint32_t period, uint32_t freq) {
    buzzer_period = period;
    buzzer_freq = freq;
    if (buzzer_on == on) return;
    buzzer_on = on;
    notify();
  }

  void notify() {
    if (on_change) on_change(led1_mode, led2_mode, led_out, buzzer_on);
  }
};

// ---------------------------------------------------------------------------
// The Bus.  It exposes byte-addressable memory and routes the peripheral
// windows to the small device models above.  Everything else in the MMIO
// space is a generic 32-bit register file so that read-modify-write bit
// operations in the power/clock code behave correctly.
// ---------------------------------------------------------------------------
class Bus {
 public:
  Bus();

  void reset();
  void load_rom(const std::vector<uint8_t>& data);
  void load_eeprom(const std::vector<uint8_t>& data);
  std::vector<uint8_t>& eeprom() { return eeprom_; }

  uint8_t read8(uint32_t addr);
  uint16_t read16(uint32_t addr);
  uint32_t read32(uint32_t addr);
  void write8(uint32_t addr, uint8_t value);
  void write16(uint32_t addr, uint16_t value);
  void write32(uint32_t addr, uint32_t value);

  void tick(uint64_t cycles) { systick_.tick(cycles, irq_); panel_tick(cycles); }
  void ring_buzzer(int mode, int period, int count);
  void set_tick_scale(uint32_t scale) { systick_.set_scale(scale); }
  IrqController& irq() { return irq_; }
  bool irq_pending() const { return irq_.irq_pending(); }

  Uart& uart() { return uart_; }
  FrontPanel& panel() { return panel_; }

  // Diagnostics.
  bool trace_mmio = false;
  bool trace_unknown = false;
  std::FILE* trace_stream = nullptr;
  uint64_t unknown_reads = 0;
  uint64_t unknown_writes = 0;

  // Snapshot of the last few unknown accesses for the fault reporter.
  struct AccessRecord {
    bool write;
    uint32_t addr;
    uint32_t size;
    uint32_t value;
  };
  std::deque<AccessRecord> recent_unknown;

  // Called by the frontend when a byte is emitted by the UART.
  std::function<void(uint8_t)> uart_tx;

 private:
  static constexpr uint32_t kRomBase = 0x00000000;
  static constexpr uint32_t kRomSize = 0x00060000;   // 384 KiB, entire image
  static constexpr uint32_t kSramBase = 0x02000000;
  static constexpr uint32_t kSramSize = 0x00010000;  // 64 KiB
  static constexpr uint32_t kFlashBase = 0x01000000;
  static constexpr uint32_t kFlashSize = 0x00080000;  // 512 KiB program store
  static constexpr uint32_t kEepromBase = 0x04000000;
  static constexpr uint32_t kEepromSize = 0x00010000;  // 64 KiB NVS EEPROM

  std::vector<uint8_t> rom_;
  std::vector<uint8_t> sram_;
  std::vector<uint8_t> flash_;
  std::vector<uint8_t> eeprom_;

  IrqController irq_;
  Systick systick_;
  Uart uart_;
  FrontPanel panel_;
  uint64_t buzzer_off_cycles_ = 0;

  std::unordered_map<uint32_t, uint32_t> mmio_;
  std::vector<uint8_t> fifo_bytes_;

  void panel_tick(uint64_t cycles);
  void eeprom_controller_start();
  uint32_t mmio_read(uint32_t addr, uint32_t& value);
  bool mmio_write(uint32_t addr, uint32_t value);
  void record_unknown(bool write, uint32_t addr, uint32_t size,
                      uint32_t value);
};

}  // namespace muliemu
