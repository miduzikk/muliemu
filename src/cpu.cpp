#include "cpu.hpp"
#include <cstdlib>
#include <cstring>
#include <ctime>

#include "bus.hpp"

namespace muliemu {

uint64_t g_debug_icount = 0;

namespace {

inline uint32_t ror32(uint32_t value, unsigned amount) {
  amount &= 31;
  if (amount == 0) return value;
  return (value >> amount) | (value << (32 - amount));
}

inline int32_t sign_extend(uint32_t value, unsigned bits) {
  uint32_t sign = 1u << (bits - 1);
  return static_cast<int32_t>((value ^ sign) - sign);
}

inline int popcount16(uint32_t value) {
  // Portable 16-bit population count (MSVC has no __builtin_popcount).
  value &= 0xFFFFu;
  value = value - ((value >> 1) & 0x5555u);
  value = (value & 0x3333u) + ((value >> 2) & 0x3333u);
  value = (value + (value >> 4)) & 0x0F0Fu;
  return static_cast<int>((value * 0x0101u) >> 8);
}

// SVC immediates 0xF0-0xF3 are an application-level supervisor hook whose
// target pointers live in the NVS r1 configuration blob.  With a flat/absent
// NVS image those pointers are not valid, so emulate the hook as a successful
// no-op (the EEP GET/SET handlers use it only around the NVS access).
inline bool svc_hle_enabled() {
  static bool enabled = std::getenv("MULIEMU_NO_HLE") == nullptr;
  return enabled;
}

}  // namespace

Cpu::Cpu(Bus& bus) : bus_(bus) { reset(); }

void Cpu::reset() {
  for (auto& v : r_) v = 0;
  for (auto& v : spsr_) v = 0;
  for (auto& v : bank_r13_) v = 0;
  for (auto& v : bank_r14_) v = 0;
  for (auto& v : fiq_r8_12_) v = 0;
  cpsr_ = MODE_SVC | FLAG_I | FLAG_F;
  irq_line_ = false;
  branched_ = false;
  cur_pc_ = 0;
  thumb_bl_pending_ = false;
  stats_ = CpuStats{};
}

void Cpu::switch_mode(uint32_t new_mode) {
  uint32_t old_mode = cpsr_ & 0x1F;
  uint32_t old_bank = bank_index(old_mode);
  uint32_t new_bank = bank_index(new_mode);
  if (old_bank != new_bank) {
    bank_r13_[old_bank] = r_[13];
    bank_r14_[old_bank] = r_[14];
    r_[13] = bank_r13_[new_bank];
    r_[14] = bank_r14_[new_bank];
    if (old_mode == MODE_FIQ) {
      for (int i = 0; i < 5; ++i) fiq_r8_12_[i] = r_[8 + i];
    }
    if (new_mode == MODE_FIQ) {
      for (int i = 0; i < 5; ++i) r_[8 + i] = fiq_r8_12_[i];
    }
  }
  cpsr_ = (cpsr_ & ~0x1Fu) | (new_mode & 0x1F);
}

void Cpu::set_cpsr(uint32_t value) {
  uint32_t old_mode = cpsr_ & 0x1F;
  uint32_t new_mode = value & 0x1F;
  if (new_mode != old_mode) switch_mode(new_mode);
  cpsr_ = value;
}

void Cpu::exception(uint32_t vector, uint32_t lr, uint32_t new_mode) {
  uint32_t old_cpsr = cpsr_;
  spsr_[bank_index(new_mode)] = old_cpsr;
  switch_mode(new_mode);  // saves the outgoing bank
  uint32_t value = old_cpsr & ~(0x1Fu | FLAG_T);
  value |= (new_mode & 0x1F) | FLAG_I;
  if (new_mode == MODE_FIQ) value |= FLAG_F;
  cpsr_ = value;
  r_[14] = lr;
  r_[15] = vector;
  branched_ = true;
}

uint32_t Cpu::reg(int n) const {
  if (n == 15) return r_[15] + (thumb() ? 4u : 8u);
  return r_[n & 15];
}

void Cpu::write_reg(int n, uint32_t value) {
  if (n == 15) {
    r_[15] = value & ~1u;
    branched_ = true;
  } else {
    r_[n & 15] = value;
  }
}

bool Cpu::cond_passed(uint32_t cond) const {
  bool n = (cpsr_ & FLAG_N) != 0;
  bool z = (cpsr_ & FLAG_Z) != 0;
  bool c = (cpsr_ & FLAG_C) != 0;
  bool v = (cpsr_ & FLAG_V) != 0;
  switch (cond) {
    case 0x0: return z;
    case 0x1: return !z;
    case 0x2: return c;
    case 0x3: return !c;
    case 0x4: return n;
    case 0x5: return !n;
    case 0x6: return v;
    case 0x7: return !v;
    case 0x8: return c && !z;
    case 0x9: return !c || z;
    case 0xA: return n == v;
    case 0xB: return n != v;
    case 0xC: return !z && (n == v);
    case 0xD: return z || (n != v);
    case 0xE: return true;
    default: return false;  // 0xF: never (unpredictable)
  }
}

void Cpu::set_nz(uint32_t result) {
  cpsr_ = (cpsr_ & ~(FLAG_N | FLAG_Z)) | (result & FLAG_N);
  if (result == 0) cpsr_ |= FLAG_Z;
}

void Cpu::set_nzcv_add(uint32_t a, uint32_t b, uint32_t result,
                       bool carry_in) {
  uint64_t wide = static_cast<uint64_t>(a) + b + (carry_in ? 1 : 0);
  uint32_t flags = 0;
  if (result & 0x80000000u) flags |= FLAG_N;
  if (result == 0) flags |= FLAG_Z;
  if (wide >> 32) flags |= FLAG_C;
  if ((~(a ^ b) & (a ^ result)) & 0x80000000u) flags |= FLAG_V;
  cpsr_ = (cpsr_ & ~(FLAG_N | FLAG_Z | FLAG_C | FLAG_V)) | flags;
}

void Cpu::set_nzcv_sub(uint32_t a, uint32_t b, uint32_t result,
                       bool carry_in) {
  uint64_t subtrahend = static_cast<uint64_t>(b) + (carry_in ? 0 : 1);
  uint32_t flags = 0;
  if (result & 0x80000000u) flags |= FLAG_N;
  if (result == 0) flags |= FLAG_Z;
  if (static_cast<uint64_t>(a) >= subtrahend) flags |= FLAG_C;
  if (((a ^ b) & (a ^ result)) & 0x80000000u) flags |= FLAG_V;
  cpsr_ = (cpsr_ & ~(FLAG_N | FLAG_Z | FLAG_C | FLAG_V)) | flags;
}

uint32_t Cpu::shift_c(uint32_t value, int type, uint32_t amount,
                      uint32_t carry_in, bool& carry_out) const {
  carry_out = (carry_in & FLAG_C) != 0;
  switch (type) {
    case 0:  // LSL
      if (amount == 0) {
        carry_out = (carry_in & FLAG_C) != 0;
        return value;
      }
      if (amount < 32) {
        carry_out = ((value >> (32 - amount)) & 1) != 0;
        return value << amount;
      }
      if (amount == 32) carry_out = (value & 1) != 0;
      else carry_out = false;
      return 0;
    case 1:  // LSR
      if (amount == 0) amount = 32;
      if (amount < 32) {
        carry_out = ((value >> (amount - 1)) & 1) != 0;
        return value >> amount;
      }
      if (amount == 32) carry_out = ((value >> 31) & 1) != 0;
      else carry_out = false;
      return 0;
    case 2:  // ASR
      if (amount == 0) amount = 32;
      if (amount < 32) {
        carry_out = ((value >> (amount - 1)) & 1) != 0;
        return static_cast<uint32_t>(
            static_cast<int32_t>(value) >> amount);
      }
      carry_out = ((value >> 31) & 1) != 0;
      return (value & 0x80000000u) ? 0xFFFFFFFFu : 0;
    default:  // ROR
      if (amount == 0) {
        carry_out = (value & 1) != 0;
        return ((carry_in & FLAG_C) ? 0x80000000u : 0) | (value >> 1);
      }
      amount &= 31;
      if (amount == 0) {
        carry_out = ((value >> 31) & 1) != 0;
        return value;
      }
      carry_out = ((value >> (amount - 1)) & 1) != 0;
      return ror32(value, amount);
  }
}

uint32_t Cpu::arm_operand2(uint32_t opcode, bool& carry_out) const {
  if (opcode & (1u << 25)) {
    uint32_t imm = opcode & 0xFF;
    uint32_t rot = ((opcode >> 8) & 0xF) * 2;
    uint32_t value = ror32(imm, rot);
    carry_out = (rot == 0) ? ((cpsr_ & FLAG_C) != 0)
                           : ((value >> 31) & 1) != 0;
    return value;
  }
  int rm = opcode & 0xF;
  int type = (opcode >> 5) & 3;
  uint32_t amount;
  if (opcode & (1u << 4)) {
    amount = reg((opcode >> 8) & 0xF) & 0xFF;
  } else {
    amount = (opcode >> 7) & 0x1F;
  }
  return shift_c(reg(rm), type, amount, cpsr_, carry_out);
}

// ---------------------------------------------------------------------------
// ARM execution
// ---------------------------------------------------------------------------
void Cpu::record_history(uint32_t op) {
  History& h = history_[history_pos_++ & 63];
  h.pc = cur_pc_;
  h.opcode = op;
  h.cpsr = cpsr_;
  h.r0 = r_[0]; h.r1 = r_[1]; h.r2 = r_[2]; h.r3 = r_[3];
  h.r4 = r_[4]; h.sp = r_[13]; h.lr = r_[14];
}

void Cpu::report_bad_pc(uint32_t pc) {
  std::fprintf(stderr,
               "[cpu] instruction fetch from unmapped address %08X at icount "
               "%llu; last instructions:\n", pc,
               (unsigned long long)stats_.instructions);
  for (uint32_t i = 0; i < 64; ++i) {
    const History& h = history_[(history_pos_ + i) & 63];
    if (h.pc == 0 && h.opcode == 0) continue;
    std::fprintf(stderr,
                 "  pc=%08X op=%08X cpsr=%08X r0=%08X r1=%08X r2=%08X "
                 "r3=%08X r4=%08X sp=%08X lr=%08X\n",
                 h.pc, h.opcode, h.cpsr, h.r0, h.r1, h.r2, h.r3, h.r4, h.sp,
                 h.lr);
  }
  dump(stderr);
}

void Cpu::step() {
  if (irq_line_ && !(cpsr_ & FLAG_I)) {
    ++stats_.irqs;
    // The IRQ is sampled before the instruction at cur_pc_ executes, so it
    // must be resumed there.  The firmware's IRQ entry does `sub lr, lr, #4`
    // (ARM and Thumb alike) before saving LR, therefore the link we hand over
    // has to be cur_pc_ + 4.  Using "next + 4" skips one instruction (one
    // halfword in Thumb) on every IRQ and eventually corrupts task stacks.
    exception(0x18, r_[15] + 4, MODE_IRQ);
    return;
  }

  branched_ = false;
  cur_pc_ = r_[15];
  g_debug_icount = stats_.instructions;
  uint32_t fetch_pc = cur_pc_;
  bool code_ok = (fetch_pc < 0x00060000u);
  if (!code_ok) {
    report_bad_pc(fetch_pc);
    std::abort();
  }

  static bool hle_enabled = std::getenv("MULIEMU_NO_HLE") == nullptr;
  // Observe the front-panel buzzer API (buzzer_ring, 0x114A8) without changing
  // its behaviour.  The actual PWM enable is captured from MMIO by the Bus.
  if (hle_enabled && thumb() && fetch_pc == 0x000114A8u) {
    bus_.ring_buzzer(static_cast<int>(r_[0]), static_cast<int>(r_[1]),
                     static_cast<int>(r_[2]));
  }
  // RTC: the firmware reads an external battery-backed RTC through the device
  // context at 0x42050.  0x2A79C reads 8 BCD bytes (control, sec, min, hour,
  // weekday, day, month, year), 0x2A772 reads a 1-byte status register.
  // With no RTC part attached those transfers return zeros, so getrtc printed
  // 00/00/00.  Serve host local time instead.
  if (hle_enabled && thumb() && r_[0] == 0x00042050u) {
    auto rtc_return = [&](uint32_t value) {
      r_[0] = value;
      uint32_t target = r_[14];
      if (target & 1) cpsr_ |= FLAG_T; else cpsr_ &= ~FLAG_T;
      r_[15] = target & ~1u;
      branched_ = true;
    };
    auto bcd = [](int v) { return static_cast<uint8_t>(((v / 10) << 4) | (v % 10)); };
    if (fetch_pc == 0x0002A79Cu) {
      std::time_t now = std::time(nullptr);
      std::tm tm{};
      if (const std::tm* lt = std::localtime(&now)) tm = *lt;
      uint32_t buf = r_[1];
      bus_.write8(buf + 0, 0x00);
      bus_.write8(buf + 1, bcd(tm.tm_sec));
      bus_.write8(buf + 2, bcd(tm.tm_min));
      bus_.write8(buf + 3, bcd(tm.tm_hour));
      bus_.write8(buf + 4, bcd(tm.tm_wday));
      bus_.write8(buf + 5, bcd(tm.tm_mday));
      bus_.write8(buf + 6, bcd(tm.tm_mon + 1));
      bus_.write8(buf + 7, bcd((tm.tm_year + 1900) % 100));
      rtc_return(0);
      return;
    }
    if (fetch_pc == 0x0002A772u) {
      // bit5 = clock running / data valid; bits 6-7 must be clear.
      bus_.write8(r_[1], 0x20);
      rtc_return(0);
      return;
    }
  }
  // High-level emulation of the NVS logical read/write entry points.  The
  // firmware normally resolves these through a log-structured store layered
  // on the serial EEPROM; for the emulator a flat logical NVS image is both
  // faithful enough and far faster.  nvs_read/write are at 0x2B240/0x2B26C.
  if (hle_enabled && thumb() &&
      (fetch_pc == 0x0002B240u || fetch_pc == 0x0002B26Cu)) {
    uint32_t addr = r_[0];
    uint32_t buf = r_[1];
    uint32_t len = r_[2];
    auto& nvs = bus_.eeprom();
    if (fetch_pc == 0x0002B240u) {
      for (uint32_t i = 0; i < len; ++i) {
        uint8_t v = (addr + i < nvs.size()) ? nvs[addr + i] : 0xFF;
        bus_.write8(buf + i, v);
      }
    } else {
      for (uint32_t i = 0; i < len; ++i) {
        if (addr + i < nvs.size()) nvs[addr + i] = bus_.read8(buf + i);
      }
    }
    r_[0] = 0;
    // Return with the flags a successful status comparison would leave.
    cpsr_ = (cpsr_ & ~(FLAG_N | FLAG_Z | FLAG_C)) | FLAG_Z | FLAG_C;
    uint32_t target = r_[14];
    if (target & 1) cpsr_ |= FLAG_T; else cpsr_ &= ~FLAG_T;
    r_[15] = target & ~1u;
    branched_ = true;
    return;
  }

  ++stats_.instructions;
  if (trace && stats_.instructions >= trace_start &&
      stats_.instructions <= trace_end) {
    std::fprintf(stderr, "[cpu] %08X %c %08X r0=%08X r1=%08X r2=%08X "
                         "r3=%08X r4=%08X sp=%08X lr=%08X cpsr=%08X\n",
                 cur_pc_, thumb() ? 'T' : 'A',
                 thumb() ? bus_.read16(cur_pc_) : bus_.read32(cur_pc_),
                 r_[0], r_[1], r_[2], r_[3], r_[4], r_[13], r_[14], cpsr_);
  }

  if (thumb()) {
    ++stats_.thumb_instructions;
    uint16_t op = static_cast<uint16_t>(read16(cur_pc_));
    record_history(op);
    execute_thumb(op);
    if (!branched_) r_[15] = cur_pc_ + 2;
  } else {
    ++stats_.arm_instructions;
    uint32_t op = read32(cur_pc_);
    opcode_ = op;
    record_history(op);
    if (cond_passed(op >> 28)) execute_arm(op);
    if (!branched_) r_[15] = cur_pc_ + 4;
  }
}

void Cpu::execute_arm(uint32_t op) {
  uint32_t cls = (op >> 25) & 0x7;
  if ((op & 0x0FFFFFF0) == 0x012FFF10) {
    arm_bx(op);
    return;
  }

  // MRS/MSR can appear in both "class 0" (register form) and "class 1"
  // (immediate form) because bit 25 is set for the immediate encoding.
  bool is_mrs = (op & 0x0FBF0FFF) == 0x010F0000;
  bool is_msr = ((((op >> 23) & 0x1F) == 0x2 ||
                  ((op >> 23) & 0x1F) == 0x6) &&
                 ((op >> 20) & 3) == 2 && ((op >> 12) & 0xF) == 0xF);
  if (is_mrs || is_msr) {
    arm_mrs_msr(op);
    return;
  }

  switch (cls) {
    case 0:
      if ((op & 0x0E000090) == 0x00000090 && (op & 0x60) != 0) {
        arm_ldrh_strh(op);
      } else if ((op & 0x0F0000F0) == 0x01000090) {
        arm_swp(op);
      } else if ((op & 0x0F0000F0) == 0x00000090) {
        arm_mul(op);
      } else {
        arm_dp(op);
      }
      break;
    case 1:
      arm_dp(op);
      break;
    case 2:
      arm_ldr_str(op);
      break;
    case 3:
      arm_ldr_str(op);
      break;
    case 4:
      arm_ldm_stm(op);
      break;
    case 5:
      arm_branch(op);
      break;
    case 7:
      if (op & (1u << 24)) {
        arm_swi(op);
      } else {
        ++stats_.undefined;
        exception(0x4, cur_pc_ + 4, MODE_UND);
      }
      break;
    default:
      ++stats_.undefined;
      exception(0x4, cur_pc_ + 4, MODE_UND);
      break;
  }
}

void Cpu::arm_dp(uint32_t op) {
  int opcode = (op >> 21) & 0xF;
  bool S = (op & (1u << 20)) != 0;
  int rn = (op >> 16) & 0xF;
  int rd = (op >> 12) & 0xF;
  bool shifter_carry = false;
  uint32_t op2 = arm_operand2(op, shifter_carry);
  uint32_t a = reg(rn);
  uint32_t result = 0;
  bool write_result = true;
  bool logical = false;

  switch (opcode) {
    case 0x0: result = a & op2; logical = true; break;         // AND
    case 0x1: result = a ^ op2; logical = true; break;         // EOR
    case 0x2:                                                   // SUB
      result = a - op2;
      if (S) set_nzcv_sub(a, op2, result, true);
      break;
    case 0x3:                                                   // RSB
      result = op2 - a;
      if (S) set_nzcv_sub(op2, a, result, true);
      break;
    case 0x4:                                                   // ADD
      result = a + op2;
      if (S) set_nzcv_add(a, op2, result, false);
      break;
    case 0x5:                                                   // ADC
      result = a + op2 + ((cpsr_ & FLAG_C) ? 1 : 0);
      if (S) set_nzcv_add(a, op2, result, (cpsr_ & FLAG_C) != 0);
      break;
    case 0x6:                                                   // SBC
      result = a - op2 - ((cpsr_ & FLAG_C) ? 0 : 1);
      if (S) set_nzcv_sub(a, op2, result, (cpsr_ & FLAG_C) != 0);
      break;
    case 0x7:                                                   // RSC
      result = op2 - a - ((cpsr_ & FLAG_C) ? 0 : 1);
      if (S) set_nzcv_sub(op2, a, result, (cpsr_ & FLAG_C) != 0);
      break;
    case 0x8: result = a & op2; logical = true; write_result = false; break;
    case 0x9: result = a ^ op2; logical = true; write_result = false; break;
    case 0xA:
      result = a - op2;
      set_nzcv_sub(a, op2, result, true);
      write_result = false;
      break;
    case 0xB:
      result = a + op2;
      set_nzcv_add(a, op2, result, false);
      write_result = false;
      break;
    case 0xC: result = a | op2; logical = true; break;         // ORR
    case 0xD: result = op2; logical = true; break;             // MOV
    case 0xE: result = a & ~op2; logical = true; break;        // BIC
    case 0xF: result = ~op2; logical = true; break;            // MVN
  }

  if (logical) {
    // Logical ops (including ALU on register operands) set N/Z and the
    // shifter carry, but leave V alone.  TST/TEQ do the same.
    if (S || !write_result) {
      cpsr_ = (cpsr_ & ~(FLAG_N | FLAG_Z | FLAG_C)) |
              (result & FLAG_N) |
              (result == 0 ? FLAG_Z : 0) |
              (shifter_carry ? FLAG_C : 0);
    }
  }

  if (!write_result) return;

  if (rd == 15) {
    if (S) {
      uint32_t saved = spsr_[bank_index(cpsr_ & 0x1F)];
      set_cpsr(saved);
      r_[15] = result & ~1u;
      branched_ = true;
    } else {
      write_reg(15, result);
    }
  } else {
    write_reg(rd, result);
  }
}

void Cpu::arm_mul(uint32_t op) {
  int code = (op >> 21) & 0x7;
  bool S = (op & (1u << 20)) != 0;
  int rd_hi = (op >> 16) & 0xF;
  int rd_lo = (op >> 12) & 0xF;
  int rs = (op >> 8) & 0xF;
  int rm = op & 0xF;
  uint32_t a = reg(rm);
  uint32_t b = reg(rs);

  switch (code) {
    case 0: {  // MUL
      uint32_t result = a * b;
      write_reg(rd_hi, result);
      if (S) set_nz(result);
      break;
    }
    case 1: {  // MLA
      uint32_t result = a * b + reg(rd_lo);
      write_reg(rd_hi, result);
      if (S) set_nz(result);
      break;
    }
    case 4: {  // UMULL
      uint64_t result = static_cast<uint64_t>(a) * b;
      write_reg(rd_lo, static_cast<uint32_t>(result));
      write_reg(rd_hi, static_cast<uint32_t>(result >> 32));
      if (S) {
        cpsr_ = (cpsr_ & ~(FLAG_N | FLAG_Z)) |
                ((result >> 63) ? FLAG_N : 0) |
                (result == 0 ? FLAG_Z : 0);
      }
      break;
    }
    case 5: {  // UMLAL
      uint64_t acc = (static_cast<uint64_t>(reg(rd_hi)) << 32) | reg(rd_lo);
      uint64_t result = static_cast<uint64_t>(a) * b + acc;
      write_reg(rd_lo, static_cast<uint32_t>(result));
      write_reg(rd_hi, static_cast<uint32_t>(result >> 32));
      if (S) {
        cpsr_ = (cpsr_ & ~(FLAG_N | FLAG_Z)) |
                ((result >> 63) ? FLAG_N : 0) |
                (result == 0 ? FLAG_Z : 0);
      }
      break;
    }
    case 6: {  // SMULL
      int64_t result = static_cast<int64_t>(static_cast<int32_t>(a)) *
                       static_cast<int64_t>(static_cast<int32_t>(b));
      uint64_t ures = static_cast<uint64_t>(result);
      write_reg(rd_lo, static_cast<uint32_t>(ures));
      write_reg(rd_hi, static_cast<uint32_t>(ures >> 32));
      if (S) {
        cpsr_ = (cpsr_ & ~(FLAG_N | FLAG_Z)) |
                ((ures >> 63) ? FLAG_N : 0) |
                (ures == 0 ? FLAG_Z : 0);
      }
      break;
    }
    default: {  // SMLAL
      int64_t acc = static_cast<int64_t>(
          (static_cast<uint64_t>(reg(rd_hi)) << 32) | reg(rd_lo));
      int64_t result = static_cast<int64_t>(static_cast<int32_t>(a)) *
                           static_cast<int64_t>(static_cast<int32_t>(b)) +
                       acc;
      uint64_t ures = static_cast<uint64_t>(result);
      write_reg(rd_lo, static_cast<uint32_t>(ures));
      write_reg(rd_hi, static_cast<uint32_t>(ures >> 32));
      if (S) {
        cpsr_ = (cpsr_ & ~(FLAG_N | FLAG_Z)) |
                ((ures >> 63) ? FLAG_N : 0) |
                (ures == 0 ? FLAG_Z : 0);
      }
      break;
    }
  }
}

void Cpu::arm_mrs_msr(uint32_t op) {
  // MRS: 00010 R 00 1111 Rd 000000000000
  if ((op & 0x0FBF0FFF) == 0x010F0000) {
    int rd = (op >> 12) & 0xF;
    bool use_spsr = (op & (1u << 22)) != 0;
    uint32_t value = use_spsr ? spsr_[bank_index(cpsr_ & 0x1F)] : cpsr_;
    write_reg(rd, value);
    return;
  }

  // MSR: 00010 R 10 fieldmask 1111 ... Rm / immediate
  bool use_spsr = (op & (1u << 22)) != 0;
  uint32_t mask = (op >> 16) & 0xF;
  uint32_t operand;
  if (op & (1u << 25)) {
    uint32_t imm = op & 0xFF;
    uint32_t rot = ((op >> 8) & 0xF) * 2;
    operand = ror32(imm, rot);
  } else {
    operand = reg(op & 0xF);
  }
  uint32_t current = use_spsr ? spsr_[bank_index(cpsr_ & 0x1F)] : cpsr_;
  uint32_t value = current;
  if (mask & 1) value = (value & 0xFFFFFF00u) | (operand & 0xFF);
  if (mask & 2) value = (value & 0xFFFF00FFu) | (operand & 0xFF00);
  if (mask & 4) value = (value & 0xFF00FFFFu) | (operand & 0x00FF0000u);
  if (mask & 8) value = (value & 0x00FFFFFFu) | (operand & 0xFF000000u);
  if (use_spsr) {
    spsr_[bank_index(cpsr_ & 0x1F)] = value;
  } else {
    set_cpsr(value);
  }
}

void Cpu::arm_ldr_str(uint32_t op) {
  bool I = (op & (1u << 25)) != 0;
  bool P = (op & (1u << 24)) != 0;
  bool U = (op & (1u << 23)) != 0;
  bool B = (op & (1u << 22)) != 0;
  bool W = (op & (1u << 21)) != 0;
  bool L = (op & (1u << 20)) != 0;
  int rn = (op >> 16) & 0xF;
  int rd = (op >> 12) & 0xF;

  uint32_t offset;
  if (I) {
    int rm = op & 0xF;
    int type = (op >> 5) & 3;
    uint32_t amount = (op >> 7) & 0x1F;
    bool carry;
    offset = shift_c(reg(rm), type, amount, cpsr_, carry);
  } else {
    offset = op & 0xFFF;
  }

  uint32_t base = reg(rn);
  uint32_t addr;
  uint32_t writeback = base;
  if (P) {
    addr = U ? base + offset : base - offset;
    if (W) writeback = addr;
  } else {
    addr = base;
    writeback = U ? base + offset : base - offset;
  }

  if (L) {
    if (B) {
      write_reg(rd, read8(addr));
    } else {
      uint32_t value = read32(addr & ~3u);
      if (addr & 3) value = ror32(value, (addr & 3) * 8);
      write_reg(rd, value);
    }
  } else {
    if (B) {
      write8(addr, static_cast<uint8_t>(reg(rd) & 0xFF));
    } else {
      write32(addr & ~3u, reg(rd));
    }
  }
  if (!P || W) write_reg(rn, writeback);
}

void Cpu::arm_ldrh_strh(uint32_t op) {
  bool P = (op & (1u << 24)) != 0;
  bool U = (op & (1u << 23)) != 0;
  bool I = (op & (1u << 22)) != 0;
  bool W = (op & (1u << 21)) != 0;
  bool L = (op & (1u << 20)) != 0;
  int rn = (op >> 16) & 0xF;
  int rd = (op >> 12) & 0xF;
  int H = (op >> 5) & 1;
  int S = (op >> 6) & 1;

  uint32_t offset;
  if (I) {
    // Bit 22 set selects the immediate form for the extra load/store class.
    offset = (op & 0xF) | ((op >> 4) & 0xF0);
  } else {
    offset = reg(op & 0xF);
  }

  uint32_t base = reg(rn);
  uint32_t addr;
  uint32_t writeback = base;
  if (P) {
    addr = U ? base + offset : base - offset;
    if (W) writeback = addr;
  } else {
    addr = base;
    writeback = U ? base + offset : base - offset;
  }

  if (L) {
    if (H) {
      write_reg(rd, read16(addr & ~1u));
    } else if (S) {
      write_reg(rd, static_cast<uint32_t>(
                         static_cast<int32_t>(static_cast<int8_t>(
                             read8(addr)))));
    } else {
      write_reg(rd, 0);  // LDRD / reserved
    }
  } else {
    if (H) write16(addr & ~1u, static_cast<uint16_t>(reg(rd)));
  }
  if (!P || W) write_reg(rn, writeback);
}

void Cpu::arm_ldm_stm(uint32_t op) {
  bool P = (op & (1u << 24)) != 0;
  bool U = (op & (1u << 23)) != 0;
  bool S = (op & (1u << 22)) != 0;
  bool W = (op & (1u << 21)) != 0;
  bool L = (op & (1u << 20)) != 0;
  int rn = (op >> 16) & 0xF;
  uint32_t list = op & 0xFFFF;
  int count = popcount16(list);
  if (count == 0) {
    ++stats_.undefined;
    return;
  }

  uint32_t base = reg(rn);
  uint32_t addr;
  if (U) {
    addr = P ? base + 4 : base;
  } else {
    addr = P ? base - 4u * count : base - 4u * count + 4;
  }
  uint32_t new_base = U ? base + 4u * count : base - 4u * count;

  if (L) {
    uint32_t loaded_pc = 0;
    bool has_pc = (list & (1u << 15)) != 0;
    for (int i = 0; i < 16; ++i) {
      if (!(list & (1u << i))) continue;
      uint32_t value = read32(addr);
      addr += 4;
      if (i == 15) {
        loaded_pc = value;
      } else {
        r_[i] = value;
      }
    }
    // With LDM, if the base register is in the register list, the loaded value
    // takes precedence over writeback (ARM ARM).  Writing the base back would
    // clobber a value that was just loaded from the list.
    if (W && !(list & (1u << rn))) write_reg(rn, new_base);
    if (has_pc) {
      if (S) {
        uint32_t saved = spsr_[bank_index(cpsr_ & 0x1F)];
        set_cpsr(saved);
      }
      r_[15] = loaded_pc & ~1u;
      branched_ = true;
    }
  } else {
    for (int i = 0; i < 16; ++i) {
      if (!(list & (1u << i))) continue;
      write32(addr, (i == 15) ? (cur_pc_ + 8) : r_[i]);
      addr += 4;
    }
    if (W) write_reg(rn, new_base);
  }
}

void Cpu::arm_swp(uint32_t op) {
  bool B = (op & (1u << 22)) != 0;
  int rn = (op >> 16) & 0xF;
  int rd = (op >> 12) & 0xF;
  int rm = op & 0xF;
  uint32_t addr = reg(rn);
  if (B) {
    uint8_t value = read8(addr);
    write8(addr, static_cast<uint8_t>(reg(rm)));
    write_reg(rd, value);
  } else {
    uint32_t value = read32(addr & ~3u);
    write32(addr & ~3u, reg(rm));
    write_reg(rd, value);
  }
}

void Cpu::arm_branch(uint32_t op) {
  int32_t offset = sign_extend(op & 0xFFFFFF, 24) << 2;
  bool link = (op & (1u << 24)) != 0;
  uint32_t target = reg(15) + offset;
  if (link) r_[14] = cur_pc_ + 4;
  write_reg(15, target);
}

void Cpu::arm_bx(uint32_t op) {
  int rm = op & 0xF;
  uint32_t target = reg(rm);
  uint32_t new_t = target & 1u;
  if (new_t) cpsr_ |= FLAG_T;
  else cpsr_ &= ~FLAG_T;
  r_[15] = target & ~1u;
  branched_ = true;
}

void Cpu::arm_swi(uint32_t op) {
  uint8_t imm = static_cast<uint8_t>(op & 0xFF);
  if (svc_hle_enabled() && imm >= 0xF0 && imm <= 0xF3) {
    // SVC 0xF0/0xF1 bracket an NVS write/read.  The real target is a
    // per-console NVS trampoline; with a flat logical NVS the useful behaviour
    // is to pass the address through.  SET has it in r0 already (preserve),
    // GET keeps it in r5 because log_printf clobbered r0, so copy it back.
    if (imm == 0xF1) r_[0] = r_[5];
    return;
  }
  ++stats_.swis;
  exception(0x8, cur_pc_ + 4, MODE_SVC);
}

// ---------------------------------------------------------------------------
// Thumb execution
// ---------------------------------------------------------------------------
void Cpu::execute_thumb(uint16_t op) {
  uint16_t top = op >> 12;
  if (top <= 0x1) {
    if ((op & 0x1800) == 0x1800) thumb_add_sub(op);
    else thumb_shift_imm(op);
  } else if (top <= 0x3) {
    thumb_mov_cmp_add_sub_imm(op);
  } else if (top <= 0x5) {
    if ((op & 0xFC00) == 0x4000) {
      thumb_alu(op);
    } else if ((op & 0xFC00) == 0x4400) {
      thumb_hi_reg(op);
    } else if ((op & 0xF800) == 0x4800) {
      thumb_pc_load(op);
    } else if ((op & 0x0200) == 0) {
      thumb_ldr_str_reg(op);
    } else {
      thumb_ldr_str_half(op);
    }
  } else if (top <= 0x7) {
    thumb_ldr_str_imm(op);
  } else if (top == 0x8) {
    thumb_ldr_str_half_imm(op);
  } else if (top == 0x9) {
    thumb_sp_rel(op);
  } else if (top == 0xA) {
    thumb_addr(op);
  } else if (top == 0xB) {
    if ((op & 0xFF00) == 0xB000) thumb_adjust_sp(op);
    else thumb_push_pop(op);
  } else if (top == 0xC) {
    thumb_ldm_stm(op);
  } else if (top == 0xD) {
    thumb_cond_branch(op);
  } else if ((op & 0xF800) == 0xE000) {
    thumb_uncond_branch(op);
  } else {
    thumb_bl(op);
  }
}

void Cpu::thumb_shift_imm(uint16_t op) {
  int type = (op >> 11) & 3;
  uint32_t amount = (op >> 6) & 0x1F;
  int rs = (op >> 3) & 7;
  int rd = op & 7;
  bool carry;
  uint32_t result = shift_c(reg(rs), type, amount, cpsr_, carry);
  r_[rd] = result;
  cpsr_ = (cpsr_ & ~(FLAG_N | FLAG_Z | FLAG_C)) |
          (result & FLAG_N) | (result == 0 ? FLAG_Z : 0) |
          (carry ? FLAG_C : 0);
}

void Cpu::thumb_add_sub(uint16_t op) {
  bool immediate = (op & (1u << 10)) != 0;
  bool sub = (op & (1u << 9)) != 0;
  uint32_t operand = immediate ? ((op >> 6) & 7) : reg((op >> 6) & 7);
  uint32_t a = reg((op >> 3) & 7);
  int rd = op & 7;
  uint32_t result;
  if (sub) {
    result = a - operand;
    set_nzcv_sub(a, operand, result, true);
  } else {
    result = a + operand;
    set_nzcv_add(a, operand, result, false);
  }
  r_[rd] = result;
}

void Cpu::thumb_mov_cmp_add_sub_imm(uint16_t op) {
  int which = (op >> 11) & 3;
  int rd = (op >> 8) & 7;
  uint32_t imm = op & 0xFF;
  uint32_t a = r_[rd];
  uint32_t result;
  switch (which) {
    case 0:
      r_[rd] = imm;
      set_nz(imm);
      break;
    case 1:
      result = a - imm;
      set_nzcv_sub(a, imm, result, true);
      break;
    case 2:
      result = a + imm;
      set_nzcv_add(a, imm, result, false);
      r_[rd] = result;
      break;
    default:
      result = a - imm;
      set_nzcv_sub(a, imm, result, true);
      r_[rd] = result;
      break;
  }
}

void Cpu::thumb_alu(uint16_t op) {
  int opc = (op >> 6) & 0xF;
  int rs = (op >> 3) & 7;
  int rd = op & 7;
  uint32_t a = r_[rd];
  uint32_t b = r_[rs];
  bool carry = (cpsr_ & FLAG_C) != 0;
  uint32_t result = 0;

  switch (opc) {
    case 0x0:  // AND
      result = a & b;
      r_[rd] = result;
      set_nz(result);
      break;
    case 0x1:  // EOR
      result = a ^ b;
      r_[rd] = result;
      set_nz(result);
      break;
    case 0x2: {  // LSL
      bool c;
      result = shift_c(a, 0, b & 0xFF, cpsr_, c);
      r_[rd] = result;
      cpsr_ = (cpsr_ & ~(FLAG_N | FLAG_Z | FLAG_C)) |
              (result & FLAG_N) | (result == 0 ? FLAG_Z : 0) |
              (c ? FLAG_C : 0);
      break;
    }
    case 0x3: {  // LSR
      bool c;
      result = shift_c(a, 1, b & 0xFF, cpsr_, c);
      r_[rd] = result;
      cpsr_ = (cpsr_ & ~(FLAG_N | FLAG_Z | FLAG_C)) |
              (result & FLAG_N) | (result == 0 ? FLAG_Z : 0) |
              (c ? FLAG_C : 0);
      break;
    }
    case 0x4: {  // ASR
      bool c;
      result = shift_c(a, 2, b & 0xFF, cpsr_, c);
      r_[rd] = result;
      cpsr_ = (cpsr_ & ~(FLAG_N | FLAG_Z | FLAG_C)) |
              (result & FLAG_N) | (result == 0 ? FLAG_Z : 0) |
              (c ? FLAG_C : 0);
      break;
    }
    case 0x5:  // ADC
      result = a + b + (carry ? 1 : 0);
      set_nzcv_add(a, b, result, carry);
      r_[rd] = result;
      break;
    case 0x6:  // SBC
      result = a - b - (carry ? 0 : 1);
      set_nzcv_sub(a, b, result, carry);
      r_[rd] = result;
      break;
    case 0x7: {  // ROR
      bool c;
      result = shift_c(a, 3, b & 0xFF, cpsr_, c);
      r_[rd] = result;
      cpsr_ = (cpsr_ & ~(FLAG_N | FLAG_Z | FLAG_C)) |
              (result & FLAG_N) | (result == 0 ? FLAG_Z : 0) |
              (c ? FLAG_C : 0);
      break;
    }
    case 0x8:  // TST
      result = a & b;
      set_nz(result);
      break;
    case 0x9:  // NEG (Rd = 0 - Rs)
      result = 0 - b;
      set_nzcv_sub(0, b, result, true);
      r_[rd] = result;
      break;
    case 0xA:  // CMP
      result = a - b;
      set_nzcv_sub(a, b, result, true);
      break;
    case 0xB:  // CMN
      result = a + b;
      set_nzcv_add(a, b, result, false);
      break;
    case 0xC:  // ORR
      result = a | b;
      r_[rd] = result;
      set_nz(result);
      break;
    case 0xD:  // MUL
      result = a * b;
      r_[rd] = result;
      set_nz(result);
      break;
    case 0xE:  // BIC
      result = a & ~b;
      r_[rd] = result;
      set_nz(result);
      break;
    default:  // MVN
      result = ~a;
      r_[rd] = result;
      set_nz(result);
      break;
  }
}

void Cpu::thumb_hi_reg(uint16_t op) {
  if ((op & 0xFF87) == 0x4700) {
    int rm = (op >> 3) & 0xF;
    uint32_t target = reg(rm);
    if (target & 1) cpsr_ |= FLAG_T;
    else cpsr_ &= ~FLAG_T;
    r_[15] = target & ~1u;
    branched_ = true;
    return;
  }

  int sub = (op >> 8) & 3;
  int h1 = (op >> 7) & 1;
  int h2 = (op >> 6) & 1;
  int rs = ((op >> 3) & 7) | (h2 << 3);
  int rd = (op & 7) | (h1 << 3);
  uint32_t a = reg(rd);
  uint32_t b = reg(rs);

  switch (sub) {
    case 0:  // ADD (no flags)
      write_reg(rd, a + b);
      break;
    case 1: {  // CMP
      uint32_t result = a - b;
      set_nzcv_sub(a, b, result, true);
      break;
    }
    case 2:  // MOV (no flags)
      write_reg(rd, b);
      break;
    default:
      break;
  }
}

void Cpu::thumb_pc_load(uint16_t op) {
  int rd = (op >> 8) & 7;
  uint32_t addr = (reg(15) & ~3u) + ((op & 0xFF) << 2);
  r_[rd] = read32(addr & ~3u);
}

void Cpu::thumb_ldr_str_reg(uint16_t op) {
  bool L = (op & (1u << 11)) != 0;
  bool B = (op & (1u << 10)) != 0;
  int ro = (op >> 6) & 7;
  int rb = (op >> 3) & 7;
  int rd = op & 7;
  uint32_t addr = reg(rb) + reg(ro);
  if (L) {
    if (B) r_[rd] = read8(addr);
    else r_[rd] = read32(addr & ~3u);
  } else {
    if (B) write8(addr, static_cast<uint8_t>(r_[rd] & 0xFF));
    else write32(addr & ~3u, r_[rd]);
  }
}

void Cpu::thumb_ldr_str_imm(uint16_t op) {
  bool B = (op & (1u << 12)) != 0;
  bool L = (op & (1u << 11)) != 0;
  uint32_t imm = (op >> 6) & 0x1F;
  int rb = (op >> 3) & 7;
  int rd = op & 7;
  uint32_t addr = reg(rb) + (imm << (B ? 0 : 2));
  if (L) {
    if (B) r_[rd] = read8(addr);
    else r_[rd] = read32(addr & ~3u);
  } else {
    if (B) write8(addr, static_cast<uint8_t>(r_[rd] & 0xFF));
    else write32(addr & ~3u, r_[rd]);
  }
}

void Cpu::thumb_ldr_str_half(uint16_t op) {
  int opc = (op >> 9) & 7;
  int ro = (op >> 6) & 7;
  int rb = (op >> 3) & 7;
  int rd = op & 7;
  uint32_t addr = reg(rb) + reg(ro);
  switch (opc) {
    case 1:  // STRH
      write16(addr & ~1u, static_cast<uint16_t>(r_[rd]));
      break;
    case 3:  // LDRSB
      r_[rd] = static_cast<uint32_t>(
          static_cast<int32_t>(static_cast<int8_t>(read8(addr))));
      break;
    case 5:  // LDRH
      r_[rd] = read16(addr & ~1u);
      break;
    case 7:  // LDRSH
      r_[rd] = static_cast<uint32_t>(
          static_cast<int32_t>(static_cast<int16_t>(
              read16(addr & ~1u))));
      break;
    default:
      break;
  }
}

void Cpu::thumb_ldr_str_half_imm(uint16_t op) {
  if ((op & 0xF000) != 0x8000) return;
  bool L = (op & (1u << 11)) != 0;
  uint32_t imm = (op >> 6) & 0x1F;
  int rb = (op >> 3) & 7;
  int rd = op & 7;
  uint32_t addr = reg(rb) + (imm << 1);
  if (L) r_[rd] = read16(addr & ~1u);
  else write16(addr & ~1u, static_cast<uint16_t>(r_[rd]));
}

void Cpu::thumb_sp_rel(uint16_t op) {
  bool L = (op & (1u << 11)) != 0;
  int rd = (op >> 8) & 7;
  uint32_t addr = r_[13] + ((op & 0xFF) << 2);
  if (L) r_[rd] = read32(addr & ~3u);
  else write32(addr & ~3u, r_[rd]);
}

void Cpu::thumb_addr(uint16_t op) {
  bool sp = (op & (1u << 11)) != 0;
  int rd = (op >> 8) & 7;
  uint32_t base = sp ? r_[13] : (reg(15) & ~3u);
  r_[rd] = base + ((op & 0xFF) << 2);
}

void Cpu::thumb_adjust_sp(uint16_t op) {
  if ((op & 0xFF00) != 0xB000) return;
  bool sub = (op & 0x80) != 0;
  uint32_t imm = (op & 0x7F) << 2;
  r_[13] = sub ? r_[13] - imm : r_[13] + imm;
}

void Cpu::thumb_push_pop(uint16_t op) {
  // 1011 L 10 M reglist
  if ((op & 0xF600) != 0xB400) return;
  bool L = (op & (1u << 11)) != 0;
  bool M = (op & (1u << 8)) != 0;
  uint32_t list = op & 0xFF;
  int count = popcount16(list) + (M ? 1 : 0);

  if (!L) {
    uint32_t addr = r_[13] - 4u * count;
    r_[13] = addr;
    for (int i = 0; i < 8; ++i) {
      if (list & (1u << i)) {
        write32(addr, r_[i]);
        addr += 4;
      }
    }
    if (M) write32(addr, r_[14]);
  } else {
    uint32_t addr = r_[13];
    uint32_t pc_value = 0;
    for (int i = 0; i < 8; ++i) {
      if (list & (1u << i)) {
        r_[i] = read32(addr);
        addr += 4;
      }
    }
    if (M) pc_value = read32(addr);
    r_[13] += 4u * count;
    if (M) write_reg(15, pc_value);
  }
}

void Cpu::thumb_ldm_stm(uint16_t op) {
  // 1100 L Rb reglist
  bool L = (op & (1u << 11)) != 0;
  int rb = (op >> 8) & 7;
  uint32_t list = op & 0xFF;
  int count = popcount16(list);
  uint32_t addr = reg(rb);
  if (L) {
    for (int i = 0; i < 8; ++i) {
      if (list & (1u << i)) {
        r_[i] = read32(addr);
        addr += 4;
      }
    }
    if (!(list & (1u << rb))) write_reg(rb, reg(rb) + 4u * count);
  } else {
    for (int i = 0; i < 8; ++i) {
      if (list & (1u << i)) {
        write32(addr, r_[i]);
        addr += 4;
      }
    }
    write_reg(rb, reg(rb) + 4u * count);
  }
}

void Cpu::thumb_cond_branch(uint16_t op) {
  if ((op & 0xFF00) == 0xDF00) {
    uint8_t imm = static_cast<uint8_t>(op & 0xFF);
    if (svc_hle_enabled() && imm >= 0xF0 && imm <= 0xF3) {
      if (imm == 0xF1) r_[0] = r_[5];
      return;
    }
    ++stats_.swis;
    exception(0x8, cur_pc_ + 2, MODE_SVC);
    return;
  }
  if ((op & 0xFF00) == 0xDE00) {
    ++stats_.undefined;
    exception(0x4, cur_pc_ + 2, MODE_UND);
    return;
  }
  int cond = (op >> 8) & 0xF;
  if (cond == 0xF) return;  // SWI handled above
  if (!cond_passed(cond)) return;
  int32_t offset = static_cast<int8_t>(op & 0xFF);
  write_reg(15, reg(15) + offset * 2);
}

void Cpu::thumb_uncond_branch(uint16_t op) {
  int32_t offset = sign_extend(op & 0x7FF, 11) * 2;
  write_reg(15, reg(15) + offset);
}

void Cpu::thumb_bl(uint16_t op) {
  if ((op & 0xF800) == 0xF000) {
    int32_t offset_high = sign_extend(op & 0x7FF, 11);
    thumb_bl_lr_ = reg(15) + (offset_high << 12);
    thumb_bl_pending_ = true;
  } else if ((op & 0xF800) == 0xF800) {
    int32_t offset_low = (op & 0x7FF) << 1;
    if (!thumb_bl_pending_) return;
    uint32_t target = thumb_bl_lr_ + offset_low;
    thumb_bl_pending_ = false;
    r_[14] = (cur_pc_ + 2) | 1u;
    write_reg(15, target);
  }
}

void Cpu::fatal(const char* why, uint32_t opcode) {
  std::fprintf(stderr, "[cpu] fatal: %s at %08X (opcode %08X, %s)\n", why,
               cur_pc_, opcode, thumb() ? "thumb" : "arm");
  dump(stderr);
  std::abort();
}

void Cpu::dump(std::FILE* f) const {
  std::fprintf(f,
               "PC=%08X CPSR=%08X (%s %s) SP=%08X LR=%08X\n"
               "r0=%08X r1=%08X r2=%08X r3=%08X\n"
               "r4=%08X r5=%08X r6=%08X r7=%08X\n"
               "r8=%08X r9=%08X r10=%08X r11=%08X r12=%08X\n",
               r_[15], cpsr_, thumb() ? "Thumb" : "ARM",
               (cpsr_ & FLAG_I) ? "IRQ-off" : "IRQ-on", r_[13], r_[14],
               r_[0], r_[1], r_[2], r_[3], r_[4], r_[5], r_[6], r_[7],
               r_[8], r_[9], r_[10], r_[11], r_[12]);
}

}  // namespace muliemu
