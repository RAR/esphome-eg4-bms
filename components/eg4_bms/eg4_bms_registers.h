#pragma once

// Register-level rules for the EG4-LL BMS that do not depend on ESPHome, so the
// host tests in tests/ can check them against captured frames.

#include <cstddef>
#include <cstdint>
#include <string>

namespace esphome {
namespace eg4_bms {

// Last realtime register. 0x27-0x2C are only returned by a single-block read;
// 0x27 is taken as the max discharge current (see eg4_bms.cpp).
static const uint16_t REG_REALTIME_LAST = 0x002C;
// First register past the realtime block. On the RS232 service port this is
// where the parameter block starts; on the link bus and the RS485 port of a
// Z02T13 pack it is not.
static const uint16_t REG_PAST_REALTIME = 0x002D;

// How many registers of a block to keep. A block that starts in the realtime
// range keeps only realtime registers: since Z02T13 the link master polls
// 0x00 x54, and 0x2D-0x35 of that block read 0x0441 or 0xFFFF, then 0xFFFF...,
// then 0x0D02 - they are not decoded and must not land anywhere else.
inline size_t realtime_block_registers(uint16_t start_register, size_t count) {
  if (start_register >= REG_PAST_REALTIME)
    return count;
  const size_t room = REG_PAST_REALTIME - start_register;
  return count < room ? count : room;
}

// Printable ASCII of big-endian registers, stopping at the first NUL and
// skipping other non-printable bytes (0xFF padding); trailing spaces trimmed.
inline std::string registers_to_ascii(const uint16_t *regs, size_t count) {
  std::string out;
  for (size_t i = 0; i < count * 2; i++) {
    const uint8_t c = (i % 2 == 0) ? (regs[i / 2] >> 8) : (regs[i / 2] & 0xFF);
    if (c == 0x00)
      break;
    if (c >= 0x20 && c <= 0x7E)
      out += static_cast<char>(c);
  }
  while (!out.empty() && out.back() == ' ')
    out.pop_back();
  return out;
}

// Z02T13A packs put the firmware's revision letter in the high byte of 0x78,
// right after the six characters at 0x75-0x77, with a non-printable low byte
// (0x4104 = "A", 0x04). Z02T13 packs have 0xFFFF there. On older firmware 0x78
// starts the serial number, whose bytes are all printable.
inline bool is_revision_register(uint16_t reg78) {
  const uint8_t hi = reg78 >> 8;
  const uint8_t lo = reg78 & 0xFF;
  return hi >= 'A' && hi <= 'Z' && (lo < 0x20 || lo > 0x7E);
}

// Firmware version from 0x75-0x77, plus the revision letter in 0x78 when there is one.
inline std::string decode_firmware(const uint16_t *regs_75_to_78) {
  std::string fw = registers_to_ascii(regs_75_to_78, 3);
  if (!fw.empty() && is_revision_register(regs_75_to_78[3]))
    fw += static_cast<char>(regs_75_to_78[3] >> 8);
  return fw;
}

}  // namespace eg4_bms
}  // namespace esphome
