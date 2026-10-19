#include "eg4_bms.h"
#include "esphome/core/log.h"
#include "esphome/core/helpers.h"

namespace esphome {
namespace eg4_bms {

static const char *const TAG = "eg4_bms";

static const uint8_t FUNCTION_READ_HOLDING = 0x03;

// Register addresses - official EG4-LL Modbus protocol V01.06 (docs/), checked
// against a capture of the link-port master's 0x00 x45 poll.
static const uint16_t REG_VOLTAGE = 0x0000;          // Total voltage (10mV)
static const uint16_t REG_CURRENT = 0x0001;          // Current (10mA, signed, + = charge)
static const uint16_t REG_CELL_VOLTAGE = 0x0002;     // Cell voltages 0x02-0x11 (mV, 16 cells)
static const uint16_t REG_CELL_VOLTAGE_LAST = 0x0011;
static const uint16_t REG_TEMP_PCB = 0x0012;         // PCB/MOSFET temperature (°C, signed)
static const uint16_t REG_TEMP_AVG = 0x0013;         // Average temperature (°C, signed)
static const uint16_t REG_TEMP_MAX = 0x0014;         // Max temperature (°C, signed)
static const uint16_t REG_CAP_REMAINING = 0x0015;    // Remaining capacity (Ah)
static const uint16_t REG_MAX_CHARGE_CURRENT = 0x0016;  // Max charging current (A)
static const uint16_t REG_SOH = 0x0017;              // State of health (0-100%)
static const uint16_t REG_SOC = 0x0018;              // State of charge (0-100%)
static const uint16_t REG_STATUS = 0x0019;           // Status (low byte bits, bit 15 = heater)
static const uint16_t REG_WARNING = 0x001A;          // Warnings
static const uint16_t REG_PROTECTION = 0x001B;       // Protection status
static const uint16_t REG_ERROR = 0x001C;            // Error code
static const uint16_t REG_CYCLE_COUNT = 0x001D;      // Cycle count, ULONG 0x1D-0x1E (high word first)
static const uint16_t REG_FULL_CAPACITY = 0x001F;    // Full capacity, ULONG 0x1F-0x20 (mA·s)
static const uint16_t REG_TEMPS = 0x0021;            // Temperature sensors 1-6, 0x21-0x23 (1 byte each, signed)
static const uint16_t REG_CELL_COUNT = 0x0024;       // Cell count
static const uint16_t REG_DESIGN_CAPACITY = 0x0025;  // Design capacity (0.1 Ah)
static const uint16_t REG_BALANCING = 0x0026;        // Cell balancing bitmap (bit 0 = cell 1)
// Not in the protocol document. 0x27 reads 200 (A) next to 0x16's charge
// limit on every pack seen, so it is taken as the discharge limit; 0x28-0x2C
// read constant masks (7, 0x0FFF, 0x07FF, 0x0F, ...) and are not decoded.
static const uint16_t REG_MAX_DISCHARGE_CURRENT = 0x0027;
// The link master's poll: 0x00 x45 (Z02T03; Z02T13 masters ask for x54, whose
// last nine registers realtime_block_registers() drops).
static const uint16_t LINK_BLOCK_REGISTERS = 0x2D;
static const uint16_t REG_MODEL = 0x0069;            // Model (22 bytes)
static const uint16_t REG_FW_VERSION = 0x0075;       // Firmware version (6 bytes + Z02T13A's revision letter)
static const uint16_t REG_SERIAL_NO = 0x0078;        // Serial number (16 bytes)

static const uint16_t MODEL_REGISTERS = 11;
// 0x75-0x78: the revision letter of Z02T13A sits in the high byte of 0x78 (see decode_firmware()).
static const uint16_t FW_VERSION_REGISTERS = 4;
static const uint16_t SERIAL_NO_REGISTERS = 8;

// The two data blocks the default (split) poll reads, tracked on their own for
// the online status: 0x00 x18 (electrical/cells) and 0x12 x21 (capacity/SOC).
static const uint16_t BLOCK_FIRST[2] = {REG_VOLTAGE, REG_TEMP_PCB};
static const uint16_t BLOCK_LAST[2] = {REG_CELL_VOLTAGE_LAST, REG_BALANCING};

// Some EG4 LL-V2 units intermittently answer with a complete, CRC-valid
// function-03 response whose entire register data area is zero (issue #7).
// Publishing those zeroes produces transient SOC/voltage/capacity collapses
// downstream, so a block is only accepted once it looks physically plausible.
static bool is_all_zero(const uint8_t *payload, size_t length) {
  for (size_t i = 0; i < length; i++) {
    if (payload[i] != 0)
      return false;
  }
  return true;
}

// True if [start, start + count) overlaps [first, last].
static bool overlaps(uint16_t start, size_t count, uint16_t first, uint16_t last) {
  return count > 0 && start <= last && (uint32_t) start + count > first;
}

void EG4Bms::dump_config() {
  ESP_LOGCONFIG(TAG, "EG4 BMS:");
  ESP_LOGCONFIG(TAG, "  Address: 0x%02X", this->address_);
  ESP_LOGCONFIG(TAG, "  Max no response count: %u", this->max_no_response_count_);
  if (this->is_passive()) {
    ESP_LOGCONFIG(TAG, "  Passive: offline after %u ms without a valid block on the bus",
                  (unsigned) (this->max_no_response_count_ * this->get_update_interval()));
  }
  if (this->single_block_poll_ && !this->is_passive()) {
    ESP_LOGCONFIG(TAG, "  Poll: one block, 0x00 x%u", (unsigned) LINK_BLOCK_REGISTERS);
  }
  LOG_BINARY_SENSOR("  ", "Online Status", this->online_status_binary_sensor_);
  LOG_BINARY_SENSOR("  ", "Heating", this->heating_binary_sensor_);
  LOG_BINARY_SENSOR("  ", "Balancing", this->balancing_binary_sensor_);
  LOG_BINARY_SENSOR("  ", "Charging", this->charging_binary_sensor_);
  LOG_BINARY_SENSOR("  ", "Discharging", this->discharging_binary_sensor_);
  LOG_SENSOR("  ", "Total Voltage", this->total_voltage_sensor_);
  LOG_SENSOR("  ", "Current", this->current_sensor_);
  LOG_SENSOR("  ", "Power", this->power_sensor_);
  LOG_SENSOR("  ", "State of Charge", this->state_of_charge_sensor_);
  LOG_TEXT_SENSOR("  ", "Status", this->status_text_sensor_);
}

float EG4Bms::get_setup_priority() const { return setup_priority::DATA; }

void EG4Bms::update() {
  if (this->update_counter_ == 0) {
    this->publish_state_(this->rejected_frame_count_sensor_, 0.0f);
  }

  if (this->is_passive()) {
    this->update_passive_();
    this->update_counter_++;
    return;
  }

  if (this->single_block_poll_) {
    // Everything realtime in one read, as the link master polls.
    this->poll_block_(0);
    this->poll_block_(1);
    this->send(FUNCTION_READ_HOLDING, REG_VOLTAGE, LINK_BLOCK_REGISTERS);
  } else {
    // Always cycle through the two main register blocks
    this->poll_block_(this->request_step_);
    switch (this->request_step_) {
      case 0:
        // Request main data block (voltage, current, cell voltages)
        this->send(FUNCTION_READ_HOLDING, REG_VOLTAGE, 0x12);  // Read 18 registers (0x00-0x11)
        break;
      case 1:
        // Request temps, capacities, SOC, SOH, status, warnings, errors
        this->send(FUNCTION_READ_HOLDING, REG_TEMP_PCB, 0x15);  // Read 21 registers (0x12-0x26)
        break;
    }

    this->request_step_ = (this->request_step_ + 1) % 2;
  }

  // Request text sensor data occasionally (every 30 updates)
  if (this->update_counter_ < 3 || (this->update_counter_ % 30) == 0) {
    // Cycle through text sensor requests
    switch (this->text_request_step_) {
      case 0:
        this->send(FUNCTION_READ_HOLDING, REG_MODEL, MODEL_REGISTERS);
        break;
      case 1:
        this->send(FUNCTION_READ_HOLDING, REG_FW_VERSION, FW_VERSION_REGISTERS);
        break;
      case 2:
        this->send(FUNCTION_READ_HOLDING, REG_SERIAL_NO, SERIAL_NO_REGISTERS);
        break;
    }
    this->text_request_step_ = (this->text_request_step_ + 1) % 3;
  }

  this->update_counter_++;
}

// Passive mode sends nothing. The link master polls each pack several times a
// second, so blocks are only stored as they arrive and published here, once per
// update_interval. Each data block is fresh while a valid copy of it has been
// seen within max_no_response_count x update_interval; a block that is not
// goes stale (its sensors to NaN), and the BMS is online while neither is.
void EG4Bms::update_passive_() {
  const uint64_t timeout_ms = (uint64_t) this->max_no_response_count_ * this->get_update_interval();
  const uint32_t now = millis();
  for (uint8_t block = 0; block < 2; block++) {
    const bool fresh = this->seen_[block] && (uint64_t) (now - this->last_seen_ms_[block]) <= timeout_ms;
    if (!fresh) {
      if (!this->block_stale_[block] || this->update_counter_ == 0) {
        ESP_LOGW(TAG, "No valid %s block seen for BMS (address 0x%02X)",
                 block == 0 ? "electrical/cell" : "capacity/SOC", this->address_);
      }
      this->mark_stale_(block);
    }
  }
  this->publish_pending_();
  this->publish_online_status_();
}

void EG4Bms::on_modbus_block(uint8_t address, uint8_t function, uint16_t start_register, const uint8_t *data,
                             size_t len) {
  // Check if this response is for this device
  if (address != this->address_) {
    return;  // Not for this device
  }

  // Check for error response
  if ((function & 0x80) != 0) {
    // An exception reply carries no data, so it refreshes neither block.
    ESP_LOGW(TAG, "Modbus error response: 0x%02X", len > 0 ? data[0] : 0);
    return;
  }

  if (function != FUNCTION_READ_HOLDING) {
    ESP_LOGW(TAG, "Unexpected function code: 0x%02X", function);
    return;
  }

  if (start_register == eg4_modbus::MODBUS_START_REGISTER_UNKNOWN || len < 2 || (len % 2) != 0) {
    ESP_LOGW(TAG, "BMS 0x%02X: block of %u bytes with unknown start register ignored", this->address_,
             (unsigned) len);
    return;
  }

  // Passive mode sees every pack several times a second: keep that at VERBOSE.
  if (this->is_passive()) {
    ESP_LOGV(TAG, "Received block: start=0x%04X registers=%u", start_register, (unsigned) (len / 2));
  } else {
    ESP_LOGD(TAG, "Received block: start=0x%04X registers=%u", start_register, (unsigned) (len / 2));
  }
  const size_t count = realtime_block_registers(start_register, len / 2);
  len = count * 2;

  if (!overlaps(start_register, count, REG_VOLTAGE, REG_REALTIME_LAST) &&
      !overlaps(start_register, count, REG_MODEL, REG_MODEL + MODEL_REGISTERS - 1) &&
      !overlaps(start_register, count, REG_FW_VERSION, REG_SERIAL_NO + SERIAL_NO_REGISTERS - 1)) {
    ESP_LOGW(TAG, "BMS 0x%02X: unrecognised block 0x%04X x%u", this->address_, start_register, (unsigned) count);
    return;
  }

  if (!this->validate_block_(start_register, data, len)) {
    return;
  }

  this->store_block_(start_register, data, len);

  if (!this->is_passive()) {
    this->publish_pending_();
  }

  // Only the measurement registers prove the BMS is measuring correctly. The
  // text blocks are served from static strings and keep answering even while a
  // unit is returning zeroed measurements, so they must not mark it online.
  for (uint8_t block = 0; block < 2; block++) {
    if (start_register <= BLOCK_FIRST[block] && start_register + count > BLOCK_LAST[block]) {
      this->block_valid_(block);
      if (this->is_passive()) {
        this->seen_[block] = true;
        this->last_seen_ms_[block] = millis();
      }
    }
  }
}

bool EG4Bms::validate_block_(uint16_t start_register, const uint8_t *data, size_t len) {
  const size_t count = len / 2;
  if (!overlaps(start_register, count, REG_VOLTAGE, REG_REALTIME_LAST)) {
    return true;  // Text blocks have no plausibility rule.
  }

  auto has = [&](uint16_t reg) -> bool { return reg >= start_register && reg < start_register + count; };
  auto reg16 = [&](uint16_t reg) -> uint16_t {
    const size_t i = (size_t) (reg - start_register) * 2;
    return (uint16_t(data[i]) << 8) | uint16_t(data[i + 1]);
  };
  const bool all_zero = is_all_zero(data, len);

  // A live BMS never reports a 0.00 V pack; reject the whole block atomically
  // so the last good values are retained.
  if (has(REG_VOLTAGE) && (all_zero || reg16(REG_VOLTAGE) == 0)) {
    this->reject_block_(data, len, "electrical/cell block with zero pack voltage");
    return false;
  }

  // SOC 0 and max charge current 0 are legitimate, but remaining capacity,
  // SOH and design capacity cannot all read zero on a working pack.
  if (has(REG_CAP_REMAINING) && has(REG_SOH) &&
      (all_zero || (reg16(REG_CAP_REMAINING) == 0 && reg16(REG_SOH) == 0 &&
                    (!has(REG_DESIGN_CAPACITY) || reg16(REG_DESIGN_CAPACITY) == 0)))) {
    this->reject_block_(data, len, "capacity/SOC block with zero capacity and SOH");
    return false;
  }

  if (all_zero) {
    this->reject_block_(data, len, "all-zero measurement block");
    return false;
  }

  return true;
}

void EG4Bms::store_block_(uint16_t start_register, const uint8_t *data, size_t len) {
  const size_t count = len / 2;
  for (size_t i = 0; i < count; i++) {
    const uint32_t reg = (uint32_t) start_register + i;
    if (reg >= REGISTER_IMAGE_SIZE)
      break;
    this->registers_[reg] = (uint16_t(data[i * 2]) << 8) | uint16_t(data[i * 2 + 1]);
    this->pending_.set(reg);
  }
}

void EG4Bms::publish_pending_() {
  if (this->pending_.none())
    return;

  auto has = [&](uint16_t first, uint16_t last) -> bool {
    for (uint16_t r = first; r <= last; r++) {
      if (!this->pending_.test(r))
        return false;
    }
    return true;
  };
  auto reg = [&](uint16_t r) -> uint16_t { return this->registers_[r]; };
  auto reg32 = [&](uint16_t r) -> uint32_t { return (uint32_t(reg(r)) << 16) | reg(r + 1); };
  auto text = [&](uint16_t first, uint16_t count) -> std::string {
    uint8_t buf[2 * 11];
    for (uint16_t i = 0; i < count; i++) {
      buf[i * 2] = reg(first + i) >> 8;
      buf[i * 2 + 1] = reg(first + i) & 0xFF;
    }
    return this->extract_ascii_string_(buf, count * 2);
  };

  // Total voltage (register 0x0000) - 10mV units
  if (has(REG_VOLTAGE, REG_VOLTAGE)) {
    this->publish_state_(this->total_voltage_sensor_, reg(REG_VOLTAGE) * 0.01f);
  }

  // Current (register 0x0001) - 10mA units, signed
  if (has(REG_CURRENT, REG_CURRENT)) {
    this->publish_state_(this->current_sensor_, (int16_t) reg(REG_CURRENT) * 0.01f);
  }

  if (has(REG_VOLTAGE, REG_CURRENT)) {
    float power = reg(REG_VOLTAGE) * 0.01f * ((int16_t) reg(REG_CURRENT) * 0.01f);
    this->publish_state_(this->power_sensor_, power);
    this->publish_state_(this->charging_power_sensor_, power > 0 ? power : 0);
    this->publish_state_(this->discharging_power_sensor_, power < 0 ? -power : 0);
  }

  // Cell voltages (registers 0x0002-0x0011) - mV units
  if (has(REG_CELL_VOLTAGE, REG_CELL_VOLTAGE_LAST)) {
    float min_cell_voltage = 10.0f;
    float max_cell_voltage = 0.0f;
    float sum_cell_voltage = 0.0f;
    uint8_t valid_cells = 0;
    uint8_t min_cell_number = 0;
    uint8_t max_cell_number = 0;

    for (uint8_t i = 0; i < 16; i++) {
      uint16_t cell_mv = reg(REG_CELL_VOLTAGE + i);
      if (cell_mv > 0 && cell_mv < 5000) {  // Valid range check
        float cell_voltage = cell_mv * 0.001f;
        this->publish_state_(this->cells_[i].cell_voltage_sensor_, cell_voltage);

        if (cell_voltage < min_cell_voltage) {
          min_cell_voltage = cell_voltage;
          min_cell_number = i + 1;  // Cell numbers are 1-indexed
        }
        if (cell_voltage > max_cell_voltage) {
          max_cell_voltage = cell_voltage;
          max_cell_number = i + 1;  // Cell numbers are 1-indexed
        }
        sum_cell_voltage += cell_voltage;
        valid_cells++;
      }
    }

    if (valid_cells > 0) {
      // Until the cell count register (0x0024) has been read, fall back to
      // counting the cells that report a voltage.
      if (!this->cell_count_register_seen_) {
        this->publish_state_(this->cell_count_sensor_, (float) valid_cells);
      }
      this->publish_state_(this->min_cell_voltage_sensor_, min_cell_voltage);
      this->publish_state_(this->max_cell_voltage_sensor_, max_cell_voltage);
      this->publish_state_(this->delta_cell_voltage_sensor_, max_cell_voltage - min_cell_voltage);
      this->publish_state_(this->cell_average_voltage_sensor_, sum_cell_voltage / valid_cells);
      this->publish_state_(this->min_voltage_cell_sensor_, (float) min_cell_number);
      this->publish_state_(this->max_voltage_cell_sensor_, (float) max_cell_number);
    }
  }

  // Temperatures (registers 0x0012-0x0014) - °C, signed
  if (has(REG_TEMP_PCB, REG_TEMP_PCB)) {
    this->publish_state_(this->pcb_temperature_sensor_, (float) (int16_t) reg(REG_TEMP_PCB));
  }
  if (has(REG_TEMP_AVG, REG_TEMP_AVG)) {
    this->publish_state_(this->avg_temperature_sensor_, (float) (int16_t) reg(REG_TEMP_AVG));
  }
  if (has(REG_TEMP_MAX, REG_TEMP_MAX)) {
    this->publish_state_(this->max_temperature_sensor_, (float) (int16_t) reg(REG_TEMP_MAX));
  }

  // Remaining capacity (register 0x0015) - Ah
  if (has(REG_CAP_REMAINING, REG_CAP_REMAINING)) {
    this->publish_state_(this->remaining_capacity_sensor_, (float) reg(REG_CAP_REMAINING));
  }

  // Max charge current (register 0x0016) - A
  if (has(REG_MAX_CHARGE_CURRENT, REG_MAX_CHARGE_CURRENT)) {
    this->publish_state_(this->max_charge_current_sensor_, (float) reg(REG_MAX_CHARGE_CURRENT));
  }

  // SOH / SOC (registers 0x0017 / 0x0018) - percentage
  if (has(REG_SOH, REG_SOH)) {
    this->publish_state_(this->state_of_health_sensor_, (float) reg(REG_SOH));
  }
  if (has(REG_SOC, REG_SOC)) {
    this->publish_state_(this->state_of_charge_sensor_, (float) reg(REG_SOC));
  }

  // Status (register 0x0019)
  if (has(REG_STATUS, REG_STATUS)) {
    uint16_t status = reg(REG_STATUS);
    this->publish_state_(this->status_text_sensor_, this->decode_status_(status));
    this->publish_state_(this->heating_binary_sensor_, (status & 0x8000) != 0);
  }

  // Warnings (register 0x001A)
  if (has(REG_WARNING, REG_WARNING)) {
    uint16_t warnings = reg(REG_WARNING);
    this->publish_state_(this->warnings_text_sensor_, this->decode_warnings_(warnings));
    this->publish_state_(this->warnings_bitmask_sensor_, (float) warnings);
  }

  // Protection (register 0x001B)
  if (has(REG_PROTECTION, REG_PROTECTION)) {
    uint16_t protection = reg(REG_PROTECTION);
    this->publish_state_(this->protection_text_sensor_, this->decode_protection_(protection));
    this->publish_state_(this->protection_bitmask_sensor_, (float) protection);

    // Charging/discharging allowed based on protection bits
    // Charging blocked by: Cell OV (0x0002), Pack OV (0x0001), Charge OC (0x0010),
    //                      Charge OT (0x0100), Charge UT (0x0400)
    // Discharging blocked by: Cell UV (0x0008), Pack UV (0x0004), Discharge OC (0x0020),
    //                         Discharge OT (0x0200), Discharge UT (0x0800), Discharge SC (0x2000)
    bool charging_allowed = !(protection & (0x0001 | 0x0002 | 0x0010 | 0x0100 | 0x0400));
    bool discharging_allowed = !(protection & (0x0004 | 0x0008 | 0x0020 | 0x0200 | 0x0800 | 0x2000));
    this->publish_state_(this->charging_binary_sensor_, charging_allowed);
    this->publish_state_(this->discharging_binary_sensor_, discharging_allowed);
  }

  // Error (register 0x001C)
  if (has(REG_ERROR, REG_ERROR)) {
    uint16_t error = reg(REG_ERROR);
    this->publish_state_(this->error_text_sensor_, this->decode_error_(error));
    this->publish_state_(this->errors_bitmask_sensor_, (float) error);
  }

  // Cycle count (registers 0x001D-0x001E) - ULONG, high word first
  if (has(REG_CYCLE_COUNT, REG_CYCLE_COUNT + 1)) {
    this->publish_state_(this->cycle_count_sensor_, (float) reg32(REG_CYCLE_COUNT));
  }

  // Full capacity (registers 0x001F-0x0020) - ULONG in mA·s; /3600 = mAh
  if (has(REG_FULL_CAPACITY, REG_FULL_CAPACITY + 1)) {
    this->publish_state_(this->full_capacity_sensor_, reg32(REG_FULL_CAPACITY) / 3600000.0f);
  }

  // Temperature sensors 1-6 (registers 0x0021-0x0023) - one signed byte each,
  // high byte first
  for (uint8_t i = 0; i < 3; i++) {
    if (has(REG_TEMPS + i, REG_TEMPS + i)) {
      uint16_t value = reg(REG_TEMPS + i);
      this->publish_state_(this->temperatures_[i * 2].temperature_sensor_, (float) (int8_t) (value >> 8));
      this->publish_state_(this->temperatures_[i * 2 + 1].temperature_sensor_, (float) (int8_t) (value & 0xFF));
    }
  }

  // Cell count (register 0x0024)
  if (has(REG_CELL_COUNT, REG_CELL_COUNT)) {
    this->cell_count_register_seen_ = true;
    this->publish_state_(this->cell_count_sensor_, (float) reg(REG_CELL_COUNT));
  }

  // Design capacity (register 0x0025) - 0.1 Ah units
  if (has(REG_DESIGN_CAPACITY, REG_DESIGN_CAPACITY)) {
    this->publish_state_(this->designed_capacity_sensor_, reg(REG_DESIGN_CAPACITY) * 0.1f);
  }

  // Cell balancing (register 0x0026) - bit n set while cell n+1 balances
  if (has(REG_BALANCING, REG_BALANCING)) {
    uint16_t balancing = reg(REG_BALANCING);
    this->publish_state_(this->balancing_bitmask_sensor_, (float) balancing);
    this->publish_state_(this->balancing_binary_sensor_, balancing != 0);
  }

  // Max discharge current (register 0x0027) - A, undocumented (see REG_MAX_DISCHARGE_CURRENT)
  if (has(REG_MAX_DISCHARGE_CURRENT, REG_MAX_DISCHARGE_CURRENT)) {
    this->publish_state_(this->max_discharge_current_sensor_, (float) reg(REG_MAX_DISCHARGE_CURRENT));
  }

  // Model, firmware and serial are empty (zeros or 0xFF) on Z02T13; an empty
  // string is never published, so those sensors simply stay unknown.
  if (has(REG_MODEL, REG_MODEL + MODEL_REGISTERS - 1)) {
    this->publish_state_(this->model_text_sensor_, text(REG_MODEL, MODEL_REGISTERS));
  }
  if (has(REG_FW_VERSION, REG_FW_VERSION + FW_VERSION_REGISTERS - 1)) {
    this->publish_state_(this->firmware_text_sensor_, decode_firmware(&this->registers_[REG_FW_VERSION]));
  }
  // On Z02T13A, 0x78 holds the firmware's revision letter, not a serial number.
  if (has(REG_SERIAL_NO, REG_SERIAL_NO + SERIAL_NO_REGISTERS - 1) && !is_revision_register(reg(REG_SERIAL_NO))) {
    this->publish_state_(this->serial_number_text_sensor_, text(REG_SERIAL_NO, SERIAL_NO_REGISTERS));
  }

  this->pending_.reset();
}

void EG4Bms::reject_block_(const uint8_t *data, size_t len, const char *reason) {
  this->rejected_frame_count_++;
  ESP_LOGW(TAG, "BMS 0x%02X: rejected %s (%u rejected so far): %s", this->address_, reason,
           (unsigned) this->rejected_frame_count_, eg4_modbus::format_frame(data, len).c_str());
  this->publish_state_(this->rejected_frame_count_sensor_, (float) this->rejected_frame_count_);
}

// Status (register 0x0019): low byte is a bit field (0x01 charging,
// 0x02 discharging, 0x04 protect, 0x08 charging limited), bit 15 = heater on.
std::string EG4Bms::decode_status_(uint16_t status) {
  std::string result;

  if (status & 0x8000) result += "Heating+";

  const uint8_t state = status & 0x00FF;
  if (state == 0) {
    result += "Standby";
    return result;
  }

  std::string states;
  if (state & 0x01) states += "Charging+";
  if (state & 0x02) states += "Discharging+";
  if (state & 0x04) states += "Protect+";
  if (state & 0x08) states += "Charging Limited+";
  if (states.empty()) {
    states = "Unknown";
  } else {
    states.pop_back();
  }

  return result + states;
}

std::string EG4Bms::decode_warnings_(uint16_t warnings) {
  if (warnings == 0) return "None";
  
  std::string result;
  if (warnings & 0x0001) result += "Pack OV;";
  if (warnings & 0x0002) result += "Cell OV;";
  if (warnings & 0x0004) result += "Pack UV;";
  if (warnings & 0x0008) result += "Cell UV;";
  if (warnings & 0x0010) result += "Charge OC;";
  if (warnings & 0x0020) result += "Discharge OC;";
  if (warnings & 0x0040) result += "Abnormal Temp;";
  if (warnings & 0x0080) result += "MOS Overheat;";
  if (warnings & 0x0100) result += "Charge OT;";
  if (warnings & 0x0200) result += "Discharge OT;";
  if (warnings & 0x0400) result += "Charge UT;";
  if (warnings & 0x0800) result += "Discharge UT;";
  if (warnings & 0x1000) result += "Low Capacity;";
  if (warnings & 0x2000) result += "Float Stopped;";
  
  if (!result.empty() && result.back() == ';') result.pop_back();
  return result;
}

std::string EG4Bms::decode_protection_(uint16_t protection) {
  if (protection == 0) return "None";
  
  std::string result;
  if (protection & 0x0001) result += "Pack OV;";
  if (protection & 0x0002) result += "Cell OV;";
  if (protection & 0x0004) result += "Pack UV;";
  if (protection & 0x0008) result += "Cell UV;";
  if (protection & 0x0010) result += "Charge OC;";
  if (protection & 0x0020) result += "Discharge OC;";
  if (protection & 0x0040) result += "Abnormal Temp;";
  if (protection & 0x0080) result += "MOS Overheat;";
  if (protection & 0x0100) result += "Charge OT;";
  if (protection & 0x0200) result += "Discharge OT;";
  if (protection & 0x0400) result += "Charge UT;";
  if (protection & 0x0800) result += "Discharge UT;";
  if (protection & 0x1000) result += "Low Capacity;";
  if (protection & 0x2000) result += "Discharge SC;";
  
  if (!result.empty() && result.back() == ';') result.pop_back();
  return result;
}

std::string EG4Bms::decode_error_(uint16_t error) {
  if (error == 0) return "None";
  
  std::string result;
  if (error & 0x0001) result += "Voltage Error;";
  if (error & 0x0002) result += "Temperature Error;";
  if (error & 0x0004) result += "Current Flow Error;";
  if (error & 0x0010) result += "Cell Unbalance;";
  
  if (!result.empty() && result.back() == ';') result.pop_back();
  return result;
}

void EG4Bms::publish_state_(binary_sensor::BinarySensor *binary_sensor, const bool &state) {
  if (binary_sensor != nullptr) {
    binary_sensor->publish_state(state);
  }
}

std::string EG4Bms::extract_ascii_string_(const uint8_t *data, size_t length) {
  std::string result;
  result.reserve(length);
  
  for (size_t i = 0; i < length; i++) {
    uint8_t c = data[i];
    // Only accept printable ASCII characters (0x20-0x7E)
    if (c >= 0x20 && c <= 0x7E) {
      result += static_cast<char>(c);
    } else if (c == 0x00) {
      // Null terminator - stop here
      break;
    }
    // Skip non-printable characters (including 0xFF)
  }
  
  // Trim trailing spaces
  while (!result.empty() && result.back() == ' ') {
    result.pop_back();
  }
  
  return result;
}

void EG4Bms::publish_state_(sensor::Sensor *sensor, float value) {
  if (sensor != nullptr && !std::isnan(value)) {
    sensor->publish_state(value);
  }
}

void EG4Bms::publish_state_(text_sensor::TextSensor *text_sensor, const std::string &state) {
  if (text_sensor != nullptr && !state.empty()) {
    text_sensor->publish_state(state);
  }
}

void EG4Bms::poll_block_(uint8_t block) {
  if (this->no_response_count_[block] >= this->max_no_response_count_) {
    if (this->no_response_count_[block] == this->max_no_response_count_) {
      ESP_LOGW(TAG, "No valid %s block from BMS (address 0x%02X)", block == 0 ? "electrical/cell" : "capacity/SOC",
               this->address_);
    }
    this->mark_stale_(block);
  }
  this->publish_online_status_();
  // Saturate rather than wrap - an 8-bit counter left to overflow would flap a
  // long-dead BMS back to "online" every 256 polls.
  if (this->no_response_count_[block] < 255) {
    this->no_response_count_[block]++;
  }
}

void EG4Bms::block_valid_(uint8_t block) {
  this->no_response_count_[block] = 0;
  this->block_stale_[block] = false;
  this->publish_online_status_();
}

void EG4Bms::mark_stale_(uint8_t block) {
  if (!this->block_stale_[block]) {
    this->block_stale_[block] = true;
    this->clear_block_(block);
  }
}

void EG4Bms::clear_block_(uint8_t block) {
  auto clear = [](sensor::Sensor *sensor) {
    if (sensor != nullptr) {
      sensor->publish_state(NAN);
    }
  };
  if (block == 0) {
    // Cell count comes from 0x24 (block 1) once that has been read, else from counting cells.
    if (!this->cell_count_register_seen_) {
      clear(this->cell_count_sensor_);
    }
    for (auto *s : {this->total_voltage_sensor_, this->current_sensor_, this->power_sensor_,
                    this->charging_power_sensor_, this->discharging_power_sensor_,
                    this->min_cell_voltage_sensor_, this->max_cell_voltage_sensor_, this->delta_cell_voltage_sensor_,
                    this->cell_average_voltage_sensor_, this->min_voltage_cell_sensor_,
                    this->max_voltage_cell_sensor_}) {
      clear(s);
    }
    for (auto &cell : this->cells_) {
      clear(cell.cell_voltage_sensor_);
    }
  } else {
    if (this->cell_count_register_seen_) {
      clear(this->cell_count_sensor_);
    }
    for (auto *s : {this->pcb_temperature_sensor_, this->avg_temperature_sensor_, this->max_temperature_sensor_,
                    this->remaining_capacity_sensor_, this->max_charge_current_sensor_,
                    this->max_discharge_current_sensor_, this->state_of_health_sensor_, this->state_of_charge_sensor_,
                    this->warnings_bitmask_sensor_, this->protection_bitmask_sensor_, this->errors_bitmask_sensor_,
                    this->balancing_bitmask_sensor_, this->cycle_count_sensor_, this->full_capacity_sensor_,
                    this->designed_capacity_sensor_}) {
      clear(s);
    }
    for (auto &temperature : this->temperatures_) {
      clear(temperature.temperature_sensor_);
    }
  }
}

void EG4Bms::publish_online_status_() {
  this->publish_state_(this->online_status_binary_sensor_, !this->block_stale_[0] && !this->block_stale_[1]);
}

}  // namespace eg4_bms
}  // namespace esphome
