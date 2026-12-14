#include "bus.hpp"

#include <algorithm>
#include <cstring>

namespace muliemu {
extern uint64_t g_debug_icount;

// ---------------------------------------------------------------------------
// IrqController
// ---------------------------------------------------------------------------
void IrqController::reset() {
  enabled_ = 0;
  pending_ = 0;
  active_ = -1;
}

int IrqController::take_active() {
  uint64_t ready = pending_ & enabled_;
  if (!ready) {
    active_ = -1;
    return -1;
  }
  int best = 63;
  while (best >= 0 && !(ready & (1ull << best))) --best;
  active_ = best;
  return active_;
}

void IrqController::eoi() {
  if (active_ >= 0 && active_ < 64) pending_ &= ~(1ull << active_);
  active_ = -1;
}

bool IrqController::read(uint32_t off, uint32_t& value) {
  switch (off) {
    case 0x010:
      value = static_cast<uint32_t>(enabled_);
      return true;
    case 0x014:
      value = static_cast<uint32_t>(enabled_ >> 32);
      return true;
    case 0x018:
      value = static_cast<uint32_t>(~enabled_);
      return true;
    case 0x01C:
      value = static_cast<uint32_t>(~enabled_ >> 32);
      return true;
    case 0x060:
      value = 0;
      return true;
    case 0x064:
      value = 0x0000000F;  // master enable, written by irq_controller_init
      return true;
    case 0x070:
      value = 0;
      return true;
    case 0x074:
      take_active();
      // Acknowledge-on-read: latching the active source removes it from the
      // pending set.  The firmware reads this register in the dispatcher and
      // may re-enable IRQs inside the handler before the EOI write.
      if (active_ >= 0 && active_ < 64) pending_ &= ~(1ull << active_);
      value = (active_ < 0) ? 0 : static_cast<uint32_t>(active_);
      return true;
    case 0x078:
      value = 0;
      return true;
    default:
      return false;
  }
}

bool IrqController::write(uint32_t off, uint32_t value) {
  switch (off) {
    case 0x010:
      enabled_ |= value;
      return true;
    case 0x014:
      enabled_ |= static_cast<uint64_t>(value) << 32;
      return true;
    case 0x018:
      enabled_ &= ~static_cast<uint64_t>(value);
      return true;
    case 0x01C:
      enabled_ &= ~(static_cast<uint64_t>(value) << 32);
      return true;
    case 0x064:
    case 0x070:
      return true;
    case 0x078:
      eoi();
      return true;
    default:
      return false;
  }
}

// ---------------------------------------------------------------------------
// Systick
// ---------------------------------------------------------------------------
int Systick::tick(uint64_t cycles, IrqController& irq) {
  if (control_ == 0 || reload_ == 0) return 0;
  const uint64_t period = static_cast<uint64_t>(reload_) * scale_;
  if (period == 0) return 0;
  int fired = 0;
  if (counter_ == 0) counter_ = static_cast<uint32_t>(period);
  while (cycles >= counter_) {
    cycles -= counter_;
    counter_ = static_cast<uint32_t>(period);
    irq.raise(52);
    ++fired;
  }
  if (cycles) counter_ -= static_cast<uint32_t>(cycles);
  return fired;
}

bool Systick::read(uint32_t off, uint32_t& value) {
  switch (off) {
    case 0x000:
      value = control_;
      return true;
    case 0x004:
      value = reload_;
      return true;
    case 0x008:
      value = counter_;
      return true;
    default:
      return false;
  }
}

bool Systick::write(uint32_t off, uint32_t value) {
  switch (off) {
    case 0x000:
      control_ = value;
      return true;
    case 0x004:
      reload_ = value;
      counter_ = value;
      return true;
    case 0x008:
      counter_ = value;
      return true;
    default:
      return false;
  }
}

// ---------------------------------------------------------------------------
// Uart
// ---------------------------------------------------------------------------
bool Uart::read(uint32_t off, uint32_t& value) {
  switch (off) {
    case kStatus:
      value = 0x20;  // TX ready
      if (rx_latched || !rx.empty()) value |= 0x200;
      if (!rx.empty()) value |= 0x1;  // RX data available
      break;
    case kRxData:
      if (!rx.empty()) {
        value = rx.front();
        rx.pop_front();
      } else {
        value = 0;
      }
      if (rx.empty()) rx_latched = false;
      break;
    case kRxLevel:
      value = static_cast<uint32_t>(rx.size()) & 0x1F;
      break;
    default:
      value = regs_[off];
      break;
  }
  return true;
}

bool Uart::write(uint32_t off, uint32_t value) {
  switch (off) {
    case kTxData:
      if (tx && !mute_tx) tx(static_cast<uint8_t>(value & 0xFF));
      regs_[off] = value & 0xFF;
      return true;
    case kStatus:
      // Write-one-to-clear of the RX event bit.
      if (value & 0x200) rx_latched = false;
      regs_[off] = value;
      return true;
    default:
      regs_[off] = value;
      return true;
  }
}

// ---------------------------------------------------------------------------
// Bus
// ---------------------------------------------------------------------------
Bus::Bus() {
  rom_.assign(kRomSize, 0);
  sram_.assign(kSramSize, 0);
  flash_.assign(kFlashSize, 0x00);
  eeprom_.assign(kEepromSize, 0xFF);
  reset();
}

void Bus::reset() {
  std::fill(sram_.begin(), sram_.end(), 0);
  std::fill(flash_.begin(), flash_.end(), 0x00);
  mmio_.clear();
  irq_.reset();
  systick_.reset();
  uart_.reset();
  uart_.tx = [this](uint8_t b) {
    if (uart_tx) uart_tx(b);
  };
  unknown_reads = 0;
  unknown_writes = 0;
  recent_unknown.clear();
}

void Bus::load_rom(const std::vector<uint8_t>& data) {
  std::fill(rom_.begin(), rom_.end(), 0x00);
  std::copy_n(data.begin(), std::min(data.size(), rom_.size()), rom_.begin());
}

void Bus::load_eeprom(const std::vector<uint8_t>& data) {
  eeprom_.assign(kEepromSize, 0xFF);
  std::copy_n(data.begin(), std::min(data.size(), eeprom_.size()),
              eeprom_.begin());
}

void Bus::ring_buzzer(int mode, int period, int count) {
  if (mode == 0 || count <= 0 || count > 0x20) return;
  panel_.ring_buzzer(mode, period, count);
  panel_.set_buzzer_hw(true, panel_.buzzer_period, panel_.buzzer_freq);
  buzzer_off_cycles_ = static_cast<uint64_t>(count) * 1150000ULL;
}

void Bus::panel_tick(uint64_t cycles) {
  if (!panel_.buzzer_on || buzzer_off_cycles_ == 0) return;
  if (buzzer_off_cycles_ > cycles) {
    buzzer_off_cycles_ -= cycles;
  } else {
    buzzer_off_cycles_ = 0;
    panel_.set_buzzer_hw(false, panel_.buzzer_period, panel_.buzzer_freq);
  }
}

void Bus::eeprom_controller_start() {
  constexpr uint32_t kFifo = 0x03003100;
  constexpr uint32_t kLen = 0x03003008;
  auto fifo_set = [&](unsigned i, uint8_t v) {
    uint32_t reg = kFifo + (i / 2) * 4;
    uint32_t shift = (i & 1) * 8;
    uint32_t& word = mmio_[reg];
    word = (word & ~(0xFFu << shift)) | (static_cast<uint32_t>(v) << shift);
  };

  auto it = mmio_.find(kLen);
  unsigned count = ((it == mmio_.end()) ? 0 : (it->second & 0xFF)) + 1;
  if (count > 64) count = 64;

  std::vector<uint8_t> seq = fifo_bytes_;
  fifo_bytes_.clear();
  if (seq.empty()) return;

  uint8_t cmd = seq[0];
  uint32_t addr = 0;
  unsigned addr_bytes = 0;
  switch (cmd) {
    case 0x03: addr_bytes = 3; break;  // READ, 24-bit address
    case 0xA9: addr_bytes = 3; break;  // observed read opcode
    case 0xA8: addr_bytes = 2; break;  // observed short read opcode
    case 0x01: addr_bytes = 2; break;  // observed short read opcode
    default: addr_bytes = 0; break;
  }
  // The NVS transport encodes the address big-endian in the bytes following
  // the command (see the 0xA8 command builder at ROM 0x2A5FA).
  for (unsigned i = 0; i < addr_bytes && (1 + i) < seq.size(); ++i)
    addr = (addr << 8) | seq[1 + i];

  bool is_read = (cmd == 0x03 || cmd == 0xA9 || cmd == 0xA8 || cmd == 0x01);
  if (trace_mmio && trace_stream) {
    std::fprintf(trace_stream,
                 "[eeprom] icount=%llu cmd=%02X addr=%06X len=%u seq=",
                 (unsigned long long)g_debug_icount, cmd, addr, count);
    for (unsigned i = 0; i < seq.size() && i < 12; ++i)
      std::fprintf(trace_stream, "%02X", seq[i]);
    std::fprintf(trace_stream, "\n");
  }

  if (is_read) {
    for (unsigned i = 0; i < count; ++i) {
      uint32_t off = addr + i;
      uint8_t value = (off < eeprom_.size()) ? eeprom_[off] : 0xFF;
      fifo_set(i, value);
    }
  } else {
    // Write command: bytes after the command/address are the payload.
    unsigned data_off = 1 + addr_bytes;
    for (unsigned i = data_off; i < seq.size() && (i - data_off) < count; ++i) {
      uint32_t off = addr + (i - data_off);
      if (off < eeprom_.size()) eeprom_[off] = seq[i];
    }
  }

  // Post the completion eventflag directly (the serial IRQ path normally sets
  // eventflag 3 bit 6).  This runs from the task that is about to wait.
  if (0x02006ED0u >= kSramBase &&
      0x02006ED0u + 4 <= kSramBase + kSramSize) {
    sram_[0x02006ED0u - kSramBase] |= 0x40;
  }
}

void Bus::record_unknown(bool write, uint32_t addr, uint32_t size,
                         uint32_t value) {
  if (write) {
    ++unknown_writes;
  } else {
    ++unknown_reads;
  }
  if (recent_unknown.size() >= 32) recent_unknown.pop_front();
  recent_unknown.push_back({write, addr, size, value});
  if (trace_unknown && trace_stream) {
    std::fprintf(trace_stream, "[bus] unknown %s%d @ %08X%s%08X\n",
                 write ? "write" : "read", static_cast<int>(size * 8), addr,
                 write ? " = " : "", value);
  }
}

uint32_t Bus::mmio_read(uint32_t addr, uint32_t& value) {
  auto log = [&]() {
    if (trace_mmio && trace_stream)
      std::fprintf(trace_stream, "[mmio] read  %08X = %08X\n", addr, value);
  };
  if (addr >= Uart::kBase && addr < Uart::kBase + 0x100) {
    uart_.read(addr - Uart::kBase, value);
    log();
    return 1;
  }
  if (addr >= 0x03005400 && addr < 0x03005400 + 0x100) {
    systick_.read(addr - 0x03005400, value);
    log();
    return 1;
  }
  if (addr >= 0x03808000 && addr < 0x03808100) {
    irq_.read(addr - 0x03808000, value);
    log();
    return 1;
  }
  auto it = mmio_.find(addr);
  value = (it == mmio_.end()) ? 0 : it->second;
  // Front-panel switch inputs are active-low and pulled up on the board.  The
  // GPIO DATA registers are also written with 0 by the firmware, which would
  // read back as "pressed forever" and drive UISW into a phantom long-long
  // power press (SSM: "Do nothing. (PowerOff State)" / "(Fatal)").  Model the
  // idle (released) level of the power/eject switch pins.
  if (addr == 0x03101040u) value |= 0x000000C0u;  // power + eject
  else if (addr == 0x031010B0u) value |= 0x00000010u;
  else if (addr == 0x03101050u) value |= 0x00000001u;
  log();
  return 1;
}

bool Bus::mmio_write(uint32_t addr, uint32_t value) {
  if (trace_mmio && trace_stream)
    std::fprintf(trace_stream, "[mmio] write %08X = %08X\n", addr, value);
  if (addr >= Uart::kBase && addr < Uart::kBase + 0x100) {
    uart_.write(addr - Uart::kBase, value);
    return true;
  }
  if (addr >= 0x03005400 && addr < 0x03005400 + 0x100) {
    systick_.write(addr - 0x03005400, value);
    return true;
  }
  if (addr >= 0x03808000 && addr < 0x03808100) {
    irq_.write(addr - 0x03808000, value);
    return true;
  }
  mmio_[addr] = value;
  // Front-panel PWM/LED block (device window at 0x3007100).
  if (addr == 0x03007124u) {
    panel_.buzzer_period = value;
  } else if (addr == 0x03007128u) {
    panel_.buzzer_freq = value;
  } else if (addr == 0x03007120u) {
    bool on = (value & 0x0Cu) != 0;
    panel_.set_buzzer_hw(on, panel_.buzzer_period, panel_.buzzer_freq);
    if (on) {
      // The real PWM block is one-shot; model ~90 ms per requested beep.
      int count = panel_.last_ring_count > 0 ? panel_.last_ring_count : 1;
      buzzer_off_cycles_ = static_cast<uint64_t>(count) * 1150000ULL;
    } else {
      buzzer_off_cycles_ = 0;
    }
  } else if (addr == 0x03007130u) {
    panel_.set_led_out((value & 0x04u) != 0);
  }
  return true;
}

uint8_t Bus::read8(uint32_t addr) {
  if (trace_mmio && trace_stream && addr >= 0x03003000 && addr < 0x03003200) {
    uint32_t v = 0; mmio_read(addr & ~3u, v);
    std::fprintf(trace_stream, "[fifo] icount=%llu read8  %08X = %02X\n", (unsigned long long)g_debug_icount, addr, (v >> ((addr&3)*8)) & 0xFF);
  }
  if (addr >= kRomBase && addr < kRomBase + kRomSize)
    return rom_[addr - kRomBase];
  if (addr >= kSramBase && addr < kSramBase + kSramSize)
    return sram_[addr - kSramBase];
  if (addr >= kFlashBase && addr < kFlashBase + kFlashSize)
    return flash_[addr - kFlashBase];
  if (addr >= kEepromBase && addr < kEepromBase + kEepromSize)
    return eeprom_[addr - kEepromBase];
  if (addr >= 0x03000000 && addr < 0x04000000) {
    uint32_t value = 0;
    mmio_read(addr & ~3u, value);
    return static_cast<uint8_t>(value >> ((addr & 3) * 8));
  }
  record_unknown(false, addr, 1, 0);
  return 0;
}

uint16_t Bus::read16(uint32_t addr) {
  if (addr >= kRomBase && addr + 1 < kRomBase + kRomSize) {
    uint32_t i = addr - kRomBase;
    return static_cast<uint16_t>(rom_[i] | (rom_[i + 1] << 8));
  }
  if (addr >= kSramBase && addr + 1 < kSramBase + kSramSize) {
    uint32_t i = addr - kSramBase;
    return static_cast<uint16_t>(sram_[i] | (sram_[i + 1] << 8));
  }
  if (addr >= kFlashBase && addr + 1 < kFlashBase + kFlashSize) {
    uint32_t i = addr - kFlashBase;
    return static_cast<uint16_t>(flash_[i] | (flash_[i + 1] << 8));
  }
  if (addr >= kEepromBase && addr + 1 < kEepromBase + kEepromSize) {
    uint32_t i = addr - kEepromBase;
    return static_cast<uint16_t>(eeprom_[i] | (eeprom_[i + 1] << 8));
  }
  if (addr >= 0x03000000 && addr < 0x04000000) {
    uint32_t value = 0;
    mmio_read(addr & ~3u, value);
    return static_cast<uint16_t>(value >> ((addr & 2) * 8));
  }
  record_unknown(false, addr, 2, 0);
  return 0;
}

uint32_t Bus::read32(uint32_t addr) {
  if (addr >= kRomBase && addr + 3 < kRomBase + kRomSize) {
    uint32_t i = addr - kRomBase;
    return static_cast<uint32_t>(rom_[i]) |
           (static_cast<uint32_t>(rom_[i + 1]) << 8) |
           (static_cast<uint32_t>(rom_[i + 2]) << 16) |
           (static_cast<uint32_t>(rom_[i + 3]) << 24);
  }
  if (addr >= kSramBase && addr + 3 < kSramBase + kSramSize) {
    uint32_t i = addr - kSramBase;
    return static_cast<uint32_t>(sram_[i]) |
           (static_cast<uint32_t>(sram_[i + 1]) << 8) |
           (static_cast<uint32_t>(sram_[i + 2]) << 16) |
           (static_cast<uint32_t>(sram_[i + 3]) << 24);
  }
  if (addr >= kFlashBase && addr + 3 < kFlashBase + kFlashSize) {
    uint32_t i = addr - kFlashBase;
    return static_cast<uint32_t>(flash_[i]) |
           (static_cast<uint32_t>(flash_[i + 1]) << 8) |
           (static_cast<uint32_t>(flash_[i + 2]) << 16) |
           (static_cast<uint32_t>(flash_[i + 3]) << 24);
  }
  if (addr >= kEepromBase && addr + 3 < kEepromBase + kEepromSize) {
    uint32_t i = addr - kEepromBase;
    return static_cast<uint32_t>(eeprom_[i]) |
           (static_cast<uint32_t>(eeprom_[i + 1]) << 8) |
           (static_cast<uint32_t>(eeprom_[i + 2]) << 16) |
           (static_cast<uint32_t>(eeprom_[i + 3]) << 24);
  }
  if (addr >= 0x03000000 && addr < 0x04000000) {
    uint32_t value = 0;
    mmio_read(addr & ~3u, value);
    return value;
  }
  record_unknown(false, addr, 4, 0);
  return 0;
}

void Bus::write8(uint32_t addr, uint8_t value) {
  if (addr >= kSramBase && addr < kSramBase + kSramSize) {
    sram_[addr - kSramBase] = value;
    if (addr == 0x02000C73u) panel_.set_led_mode(1, value);
    else if (addr == 0x02000C74u) panel_.set_led_mode(2, value);
    return;
  }
  if (addr >= kFlashBase && addr < kFlashBase + kFlashSize) {
    flash_[addr - kFlashBase] = value;
    return;
  }
  if (addr >= kEepromBase && addr < kEepromBase + kEepromSize) {
    eeprom_[addr - kEepromBase] = value;
    return;
  }
  if (addr >= 0x03000000 && addr < 0x04000000) {
    // The IRQ controller's active-source register is acknowledge-on-read and
    // has no writable state.  The firmware writes the latched source number
    // back (strb); doing a read-modify-write here would acknowledge a second
    // pending source as a side effect.
    if (addr >= 0x03808000 && addr < 0x03808100) {
      uint32_t reg = addr & ~3u;
      if (reg == 0x03808078u) irq_.eoi();
      return;
    }
    if (addr >= 0x03003100u && addr < 0x03003140u &&
        fifo_bytes_.size() < 128) {
      fifo_bytes_.push_back(value);
    }
    uint32_t old = 0;
    mmio_read(addr & ~3u, old);
    uint32_t shift = (addr & 3) * 8;
    old = (old & ~(0xFFu << shift)) | (static_cast<uint32_t>(value) << shift);
    mmio_write(addr & ~3u, old);
    if ((addr & ~3u) == 0x03003010u && (value & 0x80)) {
      eeprom_controller_start();
    }
    return;
  }
  record_unknown(true, addr, 1, value);
}

void Bus::write16(uint32_t addr, uint16_t value) {
  if (addr >= kSramBase && addr + 1 < kSramBase + kSramSize) {
    uint32_t i = addr - kSramBase;
    sram_[i] = static_cast<uint8_t>(value);
    sram_[i + 1] = static_cast<uint8_t>(value >> 8);
    return;
  }
  if (addr >= kFlashBase && addr + 1 < kFlashBase + kFlashSize) {
    uint32_t i = addr - kFlashBase;
    flash_[i] = static_cast<uint8_t>(value);
    flash_[i + 1] = static_cast<uint8_t>(value >> 8);
    return;
  }
  if (addr >= kEepromBase && addr + 1 < kEepromBase + kEepromSize) {
    uint32_t i = addr - kEepromBase;
    eeprom_[i] = static_cast<uint8_t>(value);
    eeprom_[i + 1] = static_cast<uint8_t>(value >> 8);
    return;
  }
  if (addr >= 0x03000000 && addr < 0x04000000) {
    uint32_t old = 0;
    mmio_read(addr & ~3u, old);
    uint32_t shift = (addr & 2) * 8;
    old = (old & ~(0xFFFFu << shift)) |
          (static_cast<uint32_t>(value) << shift);
    mmio_write(addr & ~3u, old);
    return;
  }
  record_unknown(true, addr, 2, value);
}

void Bus::write32(uint32_t addr, uint32_t value) {
  if (addr >= kSramBase && addr + 3 < kSramBase + kSramSize) {
    uint32_t i = addr - kSramBase;
    sram_[i] = static_cast<uint8_t>(value);
    sram_[i + 1] = static_cast<uint8_t>(value >> 8);
    sram_[i + 2] = static_cast<uint8_t>(value >> 16);
    sram_[i + 3] = static_cast<uint8_t>(value >> 24);
    return;
  }
  if (addr >= kFlashBase && addr + 3 < kFlashBase + kFlashSize) {
    uint32_t i = addr - kFlashBase;
    flash_[i] = static_cast<uint8_t>(value);
    flash_[i + 1] = static_cast<uint8_t>(value >> 8);
    flash_[i + 2] = static_cast<uint8_t>(value >> 16);
    flash_[i + 3] = static_cast<uint8_t>(value >> 24);
    return;
  }
  if (addr >= kEepromBase && addr + 3 < kEepromBase + kEepromSize) {
    uint32_t i = addr - kEepromBase;
    eeprom_[i] = static_cast<uint8_t>(value);
    eeprom_[i + 1] = static_cast<uint8_t>(value >> 8);
    eeprom_[i + 2] = static_cast<uint8_t>(value >> 16);
    eeprom_[i + 3] = static_cast<uint8_t>(value >> 24);
    return;
  }
  if (addr >= 0x03000000 && addr < 0x04000000) {
    mmio_write(addr & ~3u, value);
    return;
  }
  record_unknown(true, addr, 4, value);
}

}  // namespace muliemu
