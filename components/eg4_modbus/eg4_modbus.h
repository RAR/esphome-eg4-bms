#pragma once

#include "esphome/core/component.h"
#include "esphome/components/uart/uart.h"
#include "eg4_modbus_frame.h"
#include <queue>
#include <string>

namespace esphome {
namespace eg4_modbus {

class EG4ModbusDevice;

// Bytes as "AA.BB.CC (3)" for the logs. Our own, so it builds on every ESPHome
// version: ESPHome 2026.11 removed format_hex_pretty().
std::string format_frame(const uint8_t *data, size_t length);

enum EG4ModbusMode : uint8_t {
  // Poll the devices: the hub is the bus master (default).
  EG4_MODBUS_MODE_ACTIVE = 0,
  // Listen only: another master (e.g. the DIP-ID-1 pack on the link port) polls
  // the devices and the hub decodes both directions without ever transmitting.
  EG4_MODBUS_MODE_PASSIVE = 1,
};

enum EG4ModbusFraming : uint8_t {
  // Modbus RTU: a UART, or a transparent TCP-to-RS485 gateway via tcp_uart.
  EG4_MODBUS_FRAMING_RTU = 0,
  // Modbus TCP (MBAP header, no CRC): a gateway that converts to RTU on the bus,
  // reached through tcp_uart. Active mode only.
  EG4_MODBUS_FRAMING_MODBUS_TCP = 1,
};

struct ModbusRequest {
  uint8_t address;
  uint8_t function;
  uint16_t start_register;
  uint16_t num_registers;
};

class EG4Modbus : public uart::UARTDevice, public Component {
 public:
  EG4Modbus() = default;

  void setup() override;
  void loop() override;
  void dump_config() override;

  void register_device(EG4ModbusDevice *device) { this->devices_.push_back(device); }

  float get_setup_priority() const override;

  void send(uint8_t address, uint8_t function, uint16_t start_register, uint16_t num_registers);
  void set_flow_control_pin(GPIOPin *flow_control_pin) { this->flow_control_pin_ = flow_control_pin; }
  void set_turnaround_time(uint32_t turnaround_time) { this->turnaround_time_ = turnaround_time; }
  void set_mode(EG4ModbusMode mode) { this->mode_ = mode; }
  void set_framing(EG4ModbusFraming framing) { this->framing_ = framing; }
  void set_response_timeout(uint32_t response_timeout) { this->response_timeout_ = response_timeout; }
  bool is_passive() const { return this->mode_ == EG4_MODBUS_MODE_PASSIVE; }

 protected:
  GPIOPin *flow_control_pin_{nullptr};
  EG4ModbusMode mode_{EG4_MODBUS_MODE_ACTIVE};
  EG4ModbusFraming framing_{EG4_MODBUS_FRAMING_RTU};
  uint32_t response_timeout_{1000};

  bool parse_modbus_byte_(uint8_t byte);
  void read_modbus_tcp_();
  void send_next_request_();
  void loop_passive_();
  void handle_passive_frame_(const Frame &frame);
  void dispatch_(uint8_t address, uint8_t function, uint16_t start_register, const uint8_t *data, size_t len);

  std::vector<uint8_t> rx_buffer_;
  uint32_t last_modbus_byte_{0};
  uint32_t last_send_{0};
  uint32_t last_reply_{0};      // when the bus last went quiet after a reply or a timeout
  uint32_t turnaround_time_{50};
  ModbusRequest current_{};     // the request waiting for its reply
  std::vector<EG4ModbusDevice *> devices_;

  std::queue<ModbusRequest> request_queue_;
  bool waiting_for_response_{false};

  // Request each address was last asked for (active: sent by us; passive: seen
  // from the bus master), used to give responses their start register.
  RequestTracker requests_;

  // Modbus TCP framing only.
  MbapSplitter mbap_;
  uint16_t transaction_id_{0};
  uint32_t reported_mbap_dropped_{0};

  // Passive mode only.
  FrameSplitter splitter_;
  uint32_t last_rx_{0};
  uint32_t reported_dropped_{0};
};

class EG4ModbusDevice {
 public:
  void set_parent(EG4Modbus *parent) { parent_ = parent; }
  void set_address(uint8_t address) { address_ = address; }

  // Called for every response addressed to this device.
  //   function:       as on the wire; the 0x80 bit marks an exception response
  //   start_register: first register the block holds, taken from the request
  //                   it answers (MODBUS_START_REGISTER_UNKNOWN if unknown)
  //   data/len:       FC03 register data (big-endian, len = 2 x registers),
  //                   or the single exception code byte
  virtual void on_modbus_block(uint8_t address, uint8_t function, uint16_t start_register, const uint8_t *data,
                               size_t len) = 0;

  void send(uint8_t function, uint16_t start_register, uint16_t num_registers) {
    this->parent_->send(this->address_, function, start_register, num_registers);
  }
  bool is_passive() const { return this->parent_ != nullptr && this->parent_->is_passive(); }

 protected:
  friend EG4Modbus;

  EG4Modbus *parent_{nullptr};
  uint8_t address_;
};

}  // namespace eg4_modbus
}  // namespace esphome
