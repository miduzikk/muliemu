#pragma once
// ARM7TDMI interpreter core for muliemu.
//
// The syscon runs a NORTi v4 (uITRON) kernel in ARM state and tasks in
// Thumb state, switching between the two with BX veneers.  The core below
// implements the ARMv4T instruction set that the firmware actually uses,
// the ARM7TDMI banked register file and the exception entry/return paths.

#include <cstdint>
#include <cstdio>
#include <string>

#include "bus.hpp"

namespace muliemu {


// Processor modes (CPSR[4:0]).
enum ArmMode : uint32_t {
  MODE_USR = 0x10,
  MODE_FIQ = 0x11,
  MODE_IRQ = 0x12,
  MODE_SVC = 0x13,
  MODE_ABT = 0x17,
  MODE_UND = 0x1B,
  MODE_SYS = 0x1F,
};

// CPSR flag bits.
enum CpuFlag : uint32_t {
  FLAG_N = 1u << 31,
  FLAG_Z = 1u << 30,
  FLAG_C = 1u << 29,
  FLAG_V = 1u << 28,
  FLAG_I = 1u << 7,
  FLAG_F = 1u << 6,
  FLAG_T = 1u << 5,
};

struct CpuStats {
  uint64_t instructions = 0;
  uint64_t arm_instructions = 0;
  uint64_t thumb_instructions = 0;
  uint64_t irqs = 0;
  uint64_t swis = 0;
  uint64_t undefined = 0;
};

class Cpu {
 public:
  explicit Cpu(Bus& bus);

  void reset();
  void step();

  // Debug/introspection.
  uint32_t pc() const { return r_[15]; }
  uint32_t cpsr() const { return cpsr_; }
  bool thumb() const { return (cpsr_ & FLAG_T) != 0; }
  uint32_t mode() const { return cpsr_ & 0x1F; }
  uint64_t icount() const { return stats_.instructions; }
  const CpuStats& stats() const { return stats_; }
  void dump(std::FILE* f) const;

  // Called by the machine loop when the interrupt controller has a pending
  // enabled source.  The core samples it at instruction boundaries.
  void set_irq_line(bool level) { irq_line_ = level; }

  // Hooks used by the machine for tracing.
  bool trace = false;
  uint64_t trace_start = 0;
  uint64_t trace_end = UINT64_MAX;

 private:
  Bus& bus_;
  uint32_t r_[16] = {};
  uint32_t cpsr_ = MODE_SVC | FLAG_I | FLAG_F;
  uint32_t spsr_[32] = {};

  // Banked registers.  Indexed by the physical mode value.
  uint32_t bank_r13_[32] = {};
  uint32_t bank_r14_[32] = {};
  uint32_t fiq_r8_12_[5] = {};

  bool irq_line_ = false;
  bool branched_ = false;
  uint32_t cur_pc_ = 0;
  uint32_t opcode_ = 0;
  bool thumb_bl_pending_ = false;
  uint32_t thumb_bl_lr_ = 0;

  CpuStats stats_;

  struct History {
    uint32_t pc;
    uint32_t opcode;
    uint32_t cpsr;
    uint32_t r0, r1, r2, r3, r4, sp, lr;
  };
  History history_[64] = {};
  uint32_t history_pos_ = 0;
  void record_history(uint32_t op);
  void report_bad_pc(uint32_t pc);

  static uint32_t bank_index(uint32_t mode) {
    return (mode == MODE_SYS) ? MODE_USR : mode;
  }

  void switch_mode(uint32_t new_mode);
  void set_cpsr(uint32_t value);
  void exception(uint32_t vector, uint32_t lr, uint32_t new_mode);

  // Register access with ARM/Thumb PC pipelining semantics.
  uint32_t reg(int n) const;
  void write_reg(int n, uint32_t value);

  bool cond_passed(uint32_t cond) const;

  uint32_t read32(uint32_t addr) { return bus_.read32(addr); }
  uint32_t read16(uint32_t addr) { return bus_.read16(addr); }
  uint8_t read8(uint32_t addr) { return bus_.read8(addr); }
  void write32(uint32_t addr, uint32_t v) { bus_.write32(addr, v); }
  void write16(uint32_t addr, uint16_t v) { bus_.write16(addr, v); }
  void write8(uint32_t addr, uint8_t v) { bus_.write8(addr, v); }

  [[noreturn]] void fatal(const char* why, uint32_t opcode);

  // Condition code helpers.
  void set_nz(uint32_t result);
  void set_nzcv_add(uint32_t a, uint32_t b, uint32_t result, bool carry_in);
  void set_nzcv_sub(uint32_t a, uint32_t b, uint32_t result, bool carry_in);

  uint32_t shift_c(uint32_t value, int type, uint32_t amount, uint32_t carry_in,
                   bool& carry_out) const;
  uint32_t arm_operand2(uint32_t opcode, bool& carry_out) const;

  void execute_arm(uint32_t opcode);
  void execute_thumb(uint16_t opcode);

  // ARM instruction groups.
  void arm_dp(uint32_t opcode);
  void arm_mul(uint32_t opcode);
  void arm_mrs_msr(uint32_t opcode);
  void arm_ldr_str(uint32_t opcode);
  void arm_ldrh_strh(uint32_t opcode);
  void arm_ldm_stm(uint32_t opcode);
  void arm_swp(uint32_t opcode);
  void arm_branch(uint32_t opcode);
  void arm_bx(uint32_t opcode);
  void arm_swi(uint32_t opcode);

  // Thumb instruction groups.
  void thumb_shift_imm(uint16_t opcode);
  void thumb_add_sub(uint16_t opcode);
  void thumb_mov_cmp_add_sub_imm(uint16_t opcode);
  void thumb_alu(uint16_t opcode);
  void thumb_hi_reg(uint16_t opcode);
  void thumb_pc_load(uint16_t opcode);
  void thumb_ldr_str_reg(uint16_t opcode);
  void thumb_ldr_str_imm(uint16_t opcode);
  void thumb_ldr_str_half(uint16_t opcode);
  void thumb_ldr_str_half_imm(uint16_t opcode);
  void thumb_sp_rel(uint16_t opcode);
  void thumb_addr(uint16_t opcode);
  void thumb_adjust_sp(uint16_t opcode);
  void thumb_push_pop(uint16_t opcode);
  void thumb_ldm_stm(uint16_t opcode);
  void thumb_cond_branch(uint16_t opcode);
  void thumb_uncond_branch(uint16_t opcode);
  void thumb_bl(uint16_t opcode);
};

}  // namespace muliemu
