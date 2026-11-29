#include "eg4_modbus.h"
#include "esphome/core/log.h"
#include "esphome/core/helpers.h"

#include <algorithm>

namespace esphome {
namespace eg4_modbus {

static const char *const TAG = "eg4_modbus";

std::string format_frame(const uint8_t *data, size_t length) {
  static const char *const DIGITS = "0123456789ABCDEF";
  std::string out;
  out.reserve(length * 3 + 8);
  for (size_t i = 0; i < length; i++) {
    if (i > 0)
      out += '.';
    out += DIGITS[data[i] >> 4];
    out += DIGITS[data[i] & 0x0F];
  }
  out += " (" + std::to_string(length) + ")";
  return out;
}

static const uint16_t EG4_MODBUS_MIN_MSG_LEN = 5;
// Requests waiting to go out. Polls are queued every update whether or not the
// bus answers; over a dead TCP link each one waits out response_timeout, so
// without a cap the queue would grow for as long as the link stays down.
static const size_t MAX_QUEUED_REQUESTS = 32;

// Passive mode: once no byte has arrived for this long, a partial frame at the
// head of the buffer can never complete and is abandoned so the splitter can
// resync. This is NOT used to delimit frames - at 19200 baud it is ~38 byte
// times, far longer than any intra-frame pause, and only triggers in the gap
// between the master's polls (~45 ms of every 100 ms on the EG4 link).
static const uint32_t PASSIVE_IDLE_FLUSH_MS = 20;

void EG4Modbus::setup() {
  if (this->flow_control_pin_ != nullptr) {
    this->flow_control_pin_->setup();
    if (this->is_passive()) {
      // Hold an RS485 transceiver in receive for good.
      this->flow_control_pin_->digital_write(false);
    }
  }

  // Two devices sharing an address both match every response for it and publish
  // interleaved states, which is near impossible to diagnose from the sensor
  // values alone. Configuration cannot catch this, so report it at startup.
  for (size_t i = 0; i < this->devices_.size(); i++) {
    for (size_t j = i + 1; j < this->devices_.size(); j++) {
      if (this->devices_[i]->address_ == this->devices_[j]->address_) {
        ESP_LOGE(TAG, "Duplicate device address 0x%02X on this bus - both devices will publish the same data",
                 this->devices_[i]->address_);
      }
    }
  }
}

void EG4Modbus::loop() {
  if (this->is_passive()) {
    this->loop_passive_();
    return;
  }

  const uint32_t now = millis();

  // Read incoming bytes
  if (this->framing_ == EG4_MODBUS_FRAMING_MODBUS_TCP) {
    this->read_modbus_tcp_();
  } else {
    while (this->available()) {
      uint8_t byte;
      this->read_byte(&byte);
      if (this->parse_modbus_byte_(byte)) {
        this->last_modbus_byte_ = now;
      } else {
        this->rx_buffer_.clear();
      }
    }
  }

  // Check for timeout on current response
  if (this->waiting_for_response_ && !this->rx_buffer_.empty() &&
      (now - this->last_modbus_byte_ > this->response_timeout_)) {
    ESP_LOGW(TAG, "Modbus response timeout (address 0x%02X, register 0x%04X)", this->current_.address,
             this->current_.start_register);
    this->rx_buffer_.clear();
    this->waiting_for_response_ = false;
    this->last_reply_ = now;
  }

  // Check for complete timeout (no response at all)
  if (this->waiting_for_response_ && this->rx_buffer_.empty() &&
      (now - this->last_send_ > this->response_timeout_)) {
    ESP_LOGW(TAG, "No response received (address 0x%02X, register 0x%04X)", this->current_.address,
             this->current_.start_register);
    this->waiting_for_response_ = false;
    this->last_reply_ = now;
    // A partial reply can never complete now; its transaction id is stale too.
    this->mbap_.clear();
  }

  // Send next request if not waiting for a response
  if (!this->waiting_for_response_) {
    this->send_next_request_();
  }
}

// Modbus TCP: each complete reply is checked against the request in flight by
// its transaction id, then fed to the RTU parser as the frame the bus carried,
// so every bus rule (and the tracker) applies unchanged.
void EG4Modbus::read_modbus_tcp_() {
  uint8_t chunk[64];
  while (this->available() > 0) {
    const size_t n = std::min<size_t>(static_cast<size_t>(this->available()), sizeof(chunk));
    if (!this->read_array(chunk, n))
      break;
    this->mbap_.push(chunk, n);
  }

  uint16_t transaction_id;
  std::vector<uint8_t> rtu;
  while (this->mbap_.next(&transaction_id, rtu)) {
    if (!this->waiting_for_response_ || transaction_id != this->transaction_id_) {
      ESP_LOGD(TAG, "Modbus TCP reply with transaction %u does not answer the request in flight (%u) - dropped",
               (unsigned) transaction_id, (unsigned) this->transaction_id_);
      continue;
    }
    this->rx_buffer_.clear();
    for (uint8_t byte : rtu) {
      if (!this->parse_modbus_byte_(byte)) {
        this->rx_buffer_.clear();
        break;
      }
    }
    if (!this->rx_buffer_.empty()) {
      // The PDU's own byte count disagreed with the MBAP length.
      ESP_LOGW(TAG, "Malformed Modbus TCP reply from 0x%02X - dropped", rtu[0]);
      this->rx_buffer_.clear();
    }
    this->last_modbus_byte_ = millis();
  }

  const uint32_t dropped = this->mbap_.dropped_bytes();
  if (dropped != this->reported_mbap_dropped_) {
    ESP_LOGD(TAG, "Modbus TCP resync: skipped %u byte(s)", (unsigned) (dropped - this->reported_mbap_dropped_));
    this->reported_mbap_dropped_ = dropped;
  }
}

void EG4Modbus::loop_passive_() {
  const uint32_t now = millis();

  uint8_t chunk[64];
  bool received = false;
  while (this->available() > 0) {
    const size_t n = std::min<size_t>(static_cast<size_t>(this->available()), sizeof(chunk));
    if (!this->read_array(chunk, n))
      break;
    this->splitter_.push(chunk, n);
    received = true;
  }
  if (received)
    this->last_rx_ = now;

  const bool idle = !received && this->splitter_.buffered() > 0 && (now - this->last_rx_) > PASSIVE_IDLE_FLUSH_MS;

  Frame frame;
  while (this->splitter_.next(frame, idle)) {
    this->handle_passive_frame_(frame);
  }

  const uint32_t dropped = this->splitter_.dropped_bytes();
  if (dropped != this->reported_dropped_) {
    ESP_LOGD(TAG, "Resync: skipped %u byte(s) that did not form a valid frame (%u total)",
             (unsigned) (dropped - this->reported_dropped_), (unsigned) dropped);
    this->reported_dropped_ = dropped;
  }
}

void EG4Modbus::handle_passive_frame_(const Frame &frame) {
  ESP_LOGV(TAG, "Seen: %s", format_frame(frame.raw, frame.raw_len).c_str());

  uint16_t start_register = MODBUS_START_REGISTER_UNKNOWN;
  const bool paired = this->requests_.pair(frame, &start_register);

  switch (frame.type) {
    case FrameType::READ_REQUEST:
    case FrameType::WRITE_REQUEST:
    case FrameType::WRITE_RESPONSE:
      // Requests only teach the tracker; writes are not decoded.
      return;
    case FrameType::READ_RESPONSE:
      if (!paired) {
        ESP_LOGV(TAG, "Response from 0x%02X (%u registers) without a matching request - skipped", frame.address,
                 frame.quantity);
        return;
      }
      break;
    case FrameType::EXCEPTION:
      break;
  }

  this->dispatch_(frame.address, frame.function, start_register, frame.payload, frame.payload_len);
}

void EG4Modbus::dispatch_(uint8_t address, uint8_t function, uint16_t start_register, const uint8_t *data,
                          size_t len) {
  for (auto *device : this->devices_) {
    if (device->address_ == address) {
      device->on_modbus_block(address, function, start_register, data, len);
    }
  }
}

void EG4Modbus::dump_config() {
  ESP_LOGCONFIG(TAG, "EG4 Modbus:");
  ESP_LOGCONFIG(TAG, "  Mode: %s", this->is_passive() ? "passive (listen only, never transmits)" : "active");
  ESP_LOGCONFIG(TAG, "  Framing: %s", this->framing_ == EG4_MODBUS_FRAMING_MODBUS_TCP ? "Modbus TCP" : "RTU");
  ESP_LOGCONFIG(TAG, "  Flow control pin: %s", YESNO(this->flow_control_pin_ != nullptr));
  if (!this->is_passive()) {
    ESP_LOGCONFIG(TAG, "  Turnaround time: %u ms", (unsigned) this->turnaround_time_);
    ESP_LOGCONFIG(TAG, "  Response timeout: %u ms", (unsigned) this->response_timeout_);
  }
}

float EG4Modbus::get_setup_priority() const { return setup_priority::DATA; }

void EG4Modbus::send(uint8_t address, uint8_t function, uint16_t start_register, uint16_t num_registers) {
  if (this->is_passive()) {
    ESP_LOGV(TAG, "Passive mode - not sending request for address 0x%02X", address);
    return;
  }

  if (this->request_queue_.size() >= MAX_QUEUED_REQUESTS) {
    ESP_LOGW(TAG, "Request queue full (%u) - dropping the request for address 0x%02X, register 0x%04X",
             (unsigned) MAX_QUEUED_REQUESTS, address, start_register);
    return;
  }

  // Add request to queue instead of sending immediately
  ModbusRequest request;
  request.address = address;
  request.function = function;
  request.start_register = start_register;
  request.num_registers = num_registers;

  this->request_queue_.push(request);

  ESP_LOGV(TAG, "Queued request for address 0x%02X, queue size: %u", address,
           (unsigned) this->request_queue_.size());
}

void EG4Modbus::send_next_request_() {
  if (this->request_queue_.empty() || this->waiting_for_response_) {
    return;
  }
  // EG4 packs on a shared bus often miss a request that starts within a few ms of
  // another pack's reply (issue #9), so leave the bus quiet for turnaround_time first.
  if (millis() - this->last_reply_ < this->turnaround_time_) {
    return;
  }

  ModbusRequest request = this->request_queue_.front();
  this->request_queue_.pop();
  this->current_ = request;

  uint8_t frame[8];
  frame[0] = request.address;
  frame[1] = request.function;
  frame[2] = request.start_register >> 8;
  frame[3] = request.start_register & 0xFF;
  frame[4] = request.num_registers >> 8;
  frame[5] = request.num_registers & 0xFF;

  uint16_t crc = crc16_modbus(frame, 6);
  frame[6] = crc & 0xFF;
  frame[7] = crc >> 8;

  if (this->flow_control_pin_ != nullptr) {
    this->flow_control_pin_->digital_write(true);
  }

  if (this->framing_ == EG4_MODBUS_FRAMING_MODBUS_TCP) {
    uint8_t wrapped[MBAP_HEADER_SIZE - 1 + 6];
    this->transaction_id_++;
    const size_t n = mbap_wrap(this->transaction_id_, frame, 6, wrapped);
    this->write_array(wrapped, n);
  } else {
    this->write_array(frame, 8);
  }
  this->flush();

  if (this->flow_control_pin_ != nullptr) {
    this->flow_control_pin_->digital_write(false);
  }

  ESP_LOGV(TAG, "Sent: %s", format_frame(frame, 8).c_str());
  this->requests_.on_request(request.address, request.function, request.start_register, request.num_registers);
  this->last_send_ = millis();
  this->waiting_for_response_ = true;
}

bool EG4Modbus::parse_modbus_byte_(uint8_t byte) {
  const uint32_t now = millis();

  // Start of new frame if buffer is empty or timeout occurred
  if (this->rx_buffer_.empty()) {
    this->rx_buffer_.push_back(byte);
    return true;
  }

  this->rx_buffer_.push_back(byte);
  const uint8_t *raw = &this->rx_buffer_[0];
  const size_t len = this->rx_buffer_.size();

  // Wait for minimum message length
  if (len < EG4_MODBUS_MIN_MSG_LEN) {
    return true;
  }

  // Check if we have a complete frame
  uint8_t address = raw[0];
  uint8_t function = raw[1];

  // Calculate expected length based on function code
  size_t expected_len = 0;

  if (function == MODBUS_FC_READ_HOLDING_REGISTERS) {
    expected_len = 3 + raw[2] + 2;  // addr + func + count + data + crc
  } else if ((function & MODBUS_EXCEPTION_FLAG) != 0) {
    expected_len = 5;  // addr + func + error_code + crc
  } else {
    // Not a reply we can frame (noise or a stray byte): drop it rather than
    // buffering until the bus goes quiet.
    ESP_LOGV(TAG, "Dropping frame with function 0x%02X", function);
    return false;
  }

  if (len < expected_len) {
    return true;  // Need more data
  }

  // Verify CRC
  uint16_t crc_calc = crc16_modbus(raw, expected_len - 2);
  uint16_t crc_recv = raw[expected_len - 2] | (raw[expected_len - 1] << 8);

  if (crc_calc != crc_recv) {
    ESP_LOGW(TAG, "Modbus CRC check failed! Calculated: 0x%04X, Received: 0x%04X", crc_calc, crc_recv);
    this->rx_buffer_.clear();
    this->last_reply_ = now;
    return false;
  }

  ESP_LOGV(TAG, "Received: %s", format_frame(raw, expected_len).c_str());

  // Only the reply to the request in flight ends the wait. A late reply from
  // another pack, or for another block, must not let the next request go out
  // over the reply still to come (issue #9).
  const bool answers_current = address == this->current_.address &&
                               (function & 0x7F) == this->current_.function &&
                               ((function & MODBUS_EXCEPTION_FLAG) != 0 || raw[2] == this->current_.num_registers * 2);

  // Each address's last request supplies the start register of its answer.
  // An exception carries no register count, so it is only paired with the
  // request in flight; a late one must not use up the next request's entry.
  if ((function & MODBUS_EXCEPTION_FLAG) != 0) {
    uint16_t start_register = MODBUS_START_REGISTER_UNKNOWN;
    if (answers_current && this->waiting_for_response_)
      this->requests_.take(address, function, 0, &start_register);
    this->dispatch_(address, function, start_register, raw + 2, 1);
  } else {
    const uint8_t byte_count = raw[2];
    uint16_t start_register;
    // An empty or odd-length block is malformed and must not consume a request.
    if (byte_count != 0 && (byte_count % 2) == 0 &&
        this->requests_.take(address, function, byte_count / 2, &start_register)) {
      this->dispatch_(address, function, start_register, raw + 3, byte_count);
    } else {
      ESP_LOGW(TAG, "Response from 0x%02X (%u bytes) does not match the request sent - ignored", address,
               byte_count);
    }
  }
  if (this->waiting_for_response_ && !answers_current) {
    ESP_LOGD(TAG, "Reply from address 0x%02X does not answer the request in flight (address 0x%02X, register 0x%04X)",
             address, this->current_.address, this->current_.start_register);
  }

  this->rx_buffer_.clear();
  if (answers_current)
    this->waiting_for_response_ = false;  // Ready for next request
  this->last_reply_ = now;
  return true;
}

}  // namespace eg4_modbus
}  // namespace esphome
