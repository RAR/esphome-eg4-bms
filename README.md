# ESPHome EG4 BMS Component

ESPHome component to monitor EG4 Battery Management Systems (EG4 BMS) via RS485/Modbus RTU, locally or through a TCP-to-RS485 gateway.

This is a native C++ implementation that communicates directly with the EG4 BMS using the Modbus RTU protocol, providing better stability and lower resource usage compared to using the built-in ESPHome Modbus controller.

## Supported Devices

- EG4 LL (Lifeline) series batteries
- EG4-LL-S V2 (formerly known as EG4-LL)
- Any EG4 battery with RS485/Modbus RTU interface

## Features

- **Native Modbus RTU implementation** - Direct communication without external dependencies
- **Comprehensive monitoring** - Voltage, current, temperature, capacity, and more
- **Individual cell voltages** - Monitor all 16 cells independently
- **Status reporting** - Real-time status, warnings, protection, and errors
- **Multi-BMS support** - Connect multiple BMSes on the same RS485 bus
- **Paralleling (link) bus** - Read every pack over one cable on the packs' paralleling ports: listen alongside a pack master ([passive mode](#passive-link-mode)) or be the master yourself ([link master](#link-master-mode))
- **Over TCP** - Reach the bus through a TCP-to-RS485 gateway, raw RTU or Modbus TCP ([Over TCP](#over-tcp))
- **Low resource usage** - Efficient C++ implementation
- **Home Assistant integration** - Automatic device discovery and configuration

## Hardware Requirements

- ESP32 or ESP8266 board
- RS485 to TTL converter module (e.g., MAX485, SP3485), or a TCP-to-RS485 gateway (with ESPHome 2026.11 or newer)
- EG4 BMS with RS485 port

## Wiring Diagram

```
                  RS485                      UART
┌────────────┐              ┌──────────┐                ┌─────────┐
│            │              │          │<----- RX ----->│         │
│   EG4      │<-----B- ---->│  RS485   │<----- TX ----->│ ESP32/  │
│   BMS      │<---- A+ ---->│  to TTL  │<----- GND ---->│ ESP8266 │
│            │<--- GND ---->│  module  │<----- 3.3V --->│         │
│            │              │          │                │         │
└────────────┘              └──────────┘                └─────────┘
```

**Important:** Power the RS485 module with 3.3V to match the ESP's logic level.

### EG4 BMS RJ45 Pinout

| Pin | Signal     | Wire Color (T-568B) |
|-----|------------|---------------------|
| 1   | RS485 B    | Orange/White        |
| 2   | RS485 A    | Orange              |
| 3   | GND        | Green/White         |
| 4   | -          | Blue                |
| 5   | -          | Blue/White          |
| 6   | GND        | Green               |
| 7   | RS485 A    | Brown/White         |
| 8   | RS485 B    | Brown               |

The RS485 pair is bridged across pins 1/8 (B) and 2/7 (A), so either end of the connector works. CAN bus for inverter closed-loop is on a separate port — not on this connector.

## Installation

### Option 1: Using External Components (Recommended)

Add to your ESPHome YAML configuration:

```yaml
external_components:
  - source: github://rar/esphome-eg4-bms@main
    refresh: 0s
```

### Option 2: Local Installation

1. Clone this repository
2. Copy the `components` folder to your ESPHome configuration directory
3. Reference it in your YAML:

```yaml
external_components:
  - source: components
```

## Configuration

### Basic Example

```yaml
uart:
  id: uart_0
  baud_rate: 9600
  tx_pin: GPIO16
  rx_pin: GPIO17
  rx_buffer_size: 256

eg4_modbus:
  id: modbus0
  uart_id: uart_0

eg4_bms:
  id: bms0
  address: 0x10  # Default address for master BMS
  eg4_modbus_id: modbus0
  update_interval: 10s

sensor:
  - platform: eg4_bms
    eg4_bms_id: bms0
    total_voltage:
      name: "Battery Voltage"
    current:
      name: "Battery Current"
    state_of_charge:
      name: "Battery SOC"
```

### Complete Examples

See the example configurations in this repository:
- [esp32-example.yaml](esp32-example.yaml) - Full configuration for ESP32
- [esp32s3-example.yaml](esp32s3-example.yaml) - Full configuration for ESP32-S3
- [esp8266-example.yaml](esp8266-example.yaml) - Minimal configuration for ESP8266
- [atoms3-link-passive-example.yaml](atoms3-link-passive-example.yaml) - Passive monitor of the pack-to-pack link (see below)
- [waveshare-relay-link-master-example.yaml](waveshare-relay-link-master-example.yaml) - The ESP as master of the pack-to-pack link (see below)
- [tcp-gateway-link-master-example.yaml](tcp-gateway-link-master-example.yaml) - Packs read through a TCP-to-RS485 gateway (see [Over TCP](#over-tcp))

### Passive Link Mode

Chained EG4-LL packs talk to each other over the paralleling (link) ports:
the master pack (DIP ID 1) polls each slave with Modbus RTU at 19200 8N1,
reading registers `0x00` x45 from IDs 2, 3, 4... round-robin, one poll every
100 ms. With `mode: passive` the hub only listens to that conversation and
decodes every slave's answers - it never writes to the UART, so it cannot
collide with the master. The master's own data is not on the link.

Wiring (RS485 transceiver such as the M5 RS485 unit; any free paralleling
port, T-568B colours):

| RJ45 pin | Signal |
|----------|--------|
| 1 (white/orange) | RS485 A |
| 2 (orange) | RS485 B |
| 8 (brown) | GND |

```yaml
uart:
  id: uart_link
  baud_rate: 19200
  rx_pin: GPIO1
  tx_pin: GPIO2   # unused in passive mode
  rx_buffer_size: 512

eg4_modbus:
  id: link0
  uart_id: uart_link
  mode: passive

eg4_bms:
  - id: pack2
    address: 2
    eg4_modbus_id: link0
```

A receive-only RS232 level shifter (e.g. the M5 Atomic RS232 base) also works
as a single-ended tap: base GND to pin 8, base RX to pin 1 or 2 (swap if
nothing decodes), with `inverted: true` on the RX pin. Never connect its TX.

How it works:
- A slave answers 1-2 ms after the request, well inside one ESPHome loop, so
  frames are split by structure and CRC rather than timing. Each response is
  paired with the last request seen for its address to learn its start
  register. Bytes that do not form a valid frame are skipped (logged at
  `DEBUG` as "Resync").
- Each pack is answered several times a second; `eg4_bms` keeps the newest
  valid block and publishes once per `update_interval`.
- `online_status` is ON while a valid block for that address has been seen
  within `max_no_response_count` x `update_interval`.
- The implausible-response rejection below applies unchanged.

### Link Master Mode

If nothing needs a pack master talking to an inverter (for example the
inverter is fed by YamBMS or a CAN proxy instead), set every pack to its own
slave ID (2, 3, 4, ...) so no pack is ID 1. The paralleling bus then has no
master, every pack answers any Modbus master directly, and the ESP can poll
them itself in normal `active` mode, getting full data from every pack
including the one that used to be master.

This needs an RS485 transceiver whose direction the ESP controls (DE/RE on a
GPIO, set as `flow_control_pin`), such as the Waveshare ESP32-S3-Relay-1CH
(TX GPIO17, RX GPIO18, RS485_EN GPIO21). Auto-direction transceivers that only
drive one bit level, such as the M5 RS485 unit, receive fine but cannot send
valid frames on this biased, terminated bus. Same wiring as above; leave any
onboard 120 ohm terminator off.

```yaml
uart:
  id: uart_link
  baud_rate: 19200
  rx_pin: GPIO18
  tx_pin: GPIO17
  rx_buffer_size: 512

eg4_modbus:
  id: link0
  uart_id: uart_link
  flow_control_pin: GPIO21

eg4_bms:
  - id: pack2
    address: 2
    eg4_modbus_id: link0
    poll_block: single   # one 0x00 x45 read per update, like a pack master
```

Notes from the bus:
- A pack set to ID 1 boots silent for about 6 s, then scans `0x00` x45 at
  addresses 0x02-0x40 three times (100 ms each, about 19 s) and afterwards
  polls only the packs that answered.
- While a pack is master it does not answer requests on the link, so with a
  pack master present use passive mode instead. Two masters on one bus collide.
- Since the Z02T13 front-board firmware the master polls `0x00` x54. Registers
  `0x2D`-`0x35` of that block are not the parameter block (they read `0x0441`,
  `0xFFFF` and `0x0D02`), so `eg4_bms` keeps only `0x00`-`0x2C` of any block
  that starts below `0x2D`.
- On Z02T13 the link bus has no model or serial number and no settings: only
  the firmware string at `0x75`. Settings are only served on the RS232 service
  port.
- `max_charge_current` (register 0x16) is the pack's live charge limit, not a
  stored setting: it halves (140 A to 70 A) while the pack is at 95 % SOC or
  above.

> **Warning:** shorting or cross-connecting the paralleling-port pins, for
> example while re-wiring with the packs on, can trip every pack's breaker.
> Wire with the packs off, or with great care, and never send anything but
> FC03 reads on this bus.

### Over TCP

The hub can reach the bus through a TCP-to-RS485 gateway instead of a local
transceiver. ESPHome's `tcp_uart` component (ESPHome 2026.11 or newer) is a TCP
client that looks like a UART; point `eg4_modbus` at it and pick the framing
the gateway speaks:

```yaml
tcp_uart:
  - id: gateway
    host: 192.168.1.50
    port: 502

eg4_modbus:
  id: link0
  uart_id: gateway
  framing: modbus_tcp   # or rtu
  response_timeout: 3s
```

- `framing: modbus_tcp` - the gateway speaks Modbus TCP (MBAP) on the network
  and RTU on the bus. Each request carries a transaction id and the reply must
  echo it, so a stale reply is never taken for the current one. A gateway like
  this queues requests from all its clients, so the ESP can share the bus with
  the gateway's own polling. Passive mode is not possible this way: such a
  gateway only returns replies to its clients' own requests.
- `framing: rtu` - a transparent (raw) gateway: the same bytes as on the wire.
  Active and passive mode both work; in active mode the ESP must be the only
  master on the bus.
- A gateway exception (for example `0x0B`, the target did not answer) counts
  like no response: neither data block is refreshed.
- `response_timeout` defaults to 1 s. Behind a gateway that queues requests,
  3 s is safer.
- The ESP never sends anything but FC03 reads, over TCP as over a UART.


### `eg4_modbus`

| Variable | Type | Default | Description |
|----------|------|---------|-------------|
| `id` | **Required** | - | ID of the Modbus component |
| `uart_id` | **Required** | - | ID of the UART component |
| `flow_control_pin` | Optional | - | GPIO pin for RS485 flow control (DE/RE); held low (receive) in passive mode |
| `mode` | Optional | `active` | `active` polls the devices; `passive` only listens to another master (see [Passive Link Mode](#passive-link-mode)) |
| `framing` | Optional | `rtu` | `rtu` for a UART or a transparent TCP gateway; `modbus_tcp` for a Modbus TCP gateway through `tcp_uart` (active mode only; see [Over TCP](#over-tcp)) |
| `response_timeout` | Optional | `1s` | How long to wait for a reply (100 ms to 10 s). Raise it behind a gateway that queues requests |
| `turnaround_time` | Optional | `50ms` | Active mode: quiet time on the bus after a reply (or a timeout) before the next request. EG4 packs often miss a request that starts within a few ms of another pack's reply |

### `eg4_bms`

| Variable | Type | Default | Description |
|----------|------|---------|-------------|
| `id` | **Required** | - | ID of the BMS component |
| `eg4_modbus_id` | **Required** | - | ID of the parent Modbus component |
| `address` | Optional | `0x10` | Modbus address of the BMS (0x01-0xF7; EG4 uses 0x01-0x10) |
| `update_interval` | Optional | `10s` | How often to poll the BMS (passive mode: how often to publish) |
| `max_no_response_count` | Optional | `5` | Consecutive polls of either data block without a valid reply before the BMS is marked offline (passive mode: offline after this many update intervals without a valid block) |
| `poll_block` | Optional | `split` | Active mode only. `split`: `0x00` x18 and `0x12` x21 on alternate updates. `single`: `0x00` x45 every update, as a pack master polls the link bus; needed for `max_discharge_current` |

### Implausible Response Rejection

Some EG4 LL-V2 units intermittently return a complete, CRC-valid function-03
response whose entire register data area is zero. Accepting those frames
publishes false zeroes for SOC, pack voltage and capacity, which can knock a
battery out of a downstream aggregate such as YamBMS.

Each register block is therefore validated before anything is published, and
rejected as a unit if it is implausible. The rules are applied by register, so
they cover both the small blocks active mode reads and the link master's
single `0x00` x45 block:

- **Block containing pack voltage (0x00)** - rejected if the payload is
  entirely zero or the pack voltage reads 0.00 V.
- **Block containing remaining capacity and SOH (0x15, 0x17)** - rejected if
  the payload is entirely zero or remaining capacity, SOH and (if included)
  design capacity all read zero.
- Any other block holding measurement registers is rejected if entirely zero.

A rejected block publishes nothing, so all previous values are retained, and it
does not reset the online tracker. Legitimate zeroes are unaffected: `SOC = 0`
on a discharged pack and `max_charge_current = 0` on a charge-limited pack are
still accepted as long as the rest of the block is plausible.

Expose the `rejected_frame_count` sensor to monitor how often this happens; the
rejected frame is also logged as hex at `WARN` level.

### BMS Addressing

- **Master BMS**: Address `0x10` (default)
- **Battery Module 1**: Address `0x01`
- **Battery Module 2**: Address `0x02`
- ...
- **Battery Module 15**: Address `0x0F`

Use DIP switches on the BMS to configure the address.

## Available Sensors

### Binary Sensors

- `online_status` - BMS communication status: on once both data blocks
  (electrical/cells and capacity/SOC) have been read, off when either has gone
  `max_no_response_count` of its own polls without a valid reply. A rejected or
  exception reply counts as no reply. The sensors of the block that went stale
  publish NaN (unknown) until it is read again, so old values are not taken
  for current ones.
- `heating` - Battery heating active
- `balancing` - At least one cell is balancing (register 0x26)
- `charging` - Charging is permitted (no charge-blocking protection active)
- `discharging` - Discharging is permitted (no discharge-blocking protection active)

Note that `charging` and `discharging` report whether the BMS *permits* each
direction, derived from the protection bits - not whether current is currently
flowing. An idle battery reports both as ON. Use `current` or `status` to tell
what the pack is actually doing.

### Sensors

**Voltage:**
- `total_voltage` - Total battery pack voltage (V)
- `min_cell_voltage` - Minimum cell voltage (V)
- `max_cell_voltage` - Maximum cell voltage (V)
- `delta_cell_voltage` - Voltage difference between min and max cells (V)
- `min_voltage_cell` - Index (1-16) of the lowest cell
- `max_voltage_cell` - Index (1-16) of the highest cell
- `cell_average_voltage` - Average cell voltage (V)
- `cell_voltage_1` to `cell_voltage_16` - Individual cell voltages (V)

**Current and Power:**
- `current` - Battery current (A, positive = charging, negative = discharging)
- `power` - Battery power (W)
- `charging_power` - Charging power (W)
- `discharging_power` - Discharging power (W)

**Temperature:**
- `pcb_temperature` - PCB temperature (°C)
- `avg_temperature` - Average temperature (°C)
- `max_temperature` - Maximum temperature (°C)
- `temperature_1` to `temperature_6` - Individual temperature sensors (°C)

**Capacity:**
- `remaining_capacity` - Remaining capacity (Ah)
- `full_capacity` - Full charge capacity (Ah, registers 0x1F-0x20)
- `designed_capacity` - Design capacity (Ah, register 0x25)

**State:**
- `state_of_charge` - State of charge (%)
- `state_of_health` - State of health (%)
- `cycle_count` - Charge/discharge cycles
- `max_charge_current` - Maximum charging current (A). This is the pack's live
  limit, which drops near full (seen halving at 95 % SOC and above)
- `max_discharge_current` - Maximum discharging current (A, register 0x27; not in
  the protocol document, inferred: it reads 200 beside `max_charge_current` on
  every pack seen). Read only with `poll_block: single` or in passive mode
- `cell_count` - Cell count (register 0x24; until that has been read, the number of cells reporting a valid voltage)

**Diagnostic:**
- `errors_bitmask` - Raw error register value
- `warnings_bitmask` - Raw warning register value
- `protection_bitmask` - Raw protection register value
- `balancing_bitmask` - Cells balancing (register 0x26, bit 0 = cell 1)
- `rejected_frame_count` - Count of implausible register blocks rejected since boot

### Text Sensors

- `status` - Battery status (Standby, Charging, Discharging, etc.)
- `warnings` - Active warnings
- `protection` - Active protections
- `error` - Error codes
- `model` - BMS model number
- `firmware_version` - BMS firmware version (with Z02T13A's revision letter)
- `serial_number` - BMS serial number (empty on Z02T13)

## Status Codes

### Battery Status
- **Standby** - Battery is idle
- **Charging** - Battery is charging
- **Discharging** - Battery is discharging
- **Protect** - Protection is active
- **Charging Limited** - Charging current is limited
- **Heating+[Status]** - Battery heating is active

The low byte of the status register is a bit field, so several states can be
reported together, e.g. `Charging+Charging Limited`.

### Warnings and Protections

- **Pack OV** - Pack overvoltage
- **Cell OV** - Cell overvoltage
- **Pack UV** - Pack undervoltage
- **Cell UV** - Cell undervoltage
- **Charge OC** - Charge overcurrent
- **Discharge OC** - Discharge overcurrent
- **Abnormal Temp** - Abnormal ambient temperature
- **MOS Overheat** - MOSFET overheating
- **Charge OT** - Charge over-temperature
- **Discharge OT** - Discharge over-temperature
- **Charge UT** - Charge under-temperature
- **Discharge UT** - Discharge under-temperature
- **Low Capacity** - Low capacity warning
- **Float Stopped** - Float charging has stopped (warning only)
- **Discharge SC** - Discharge short circuit (protection only)

### Error Codes

- **Voltage Error** - Voltage sensor error
- **Temperature Error** - Temperature sensor error
- **Current Flow Error** - Current sensor error
- **Cell Unbalance** - Cell voltage unbalance error

## Debugging

Enable debug logging to see communication details:

```yaml
logger:
  level: DEBUG
  logs:
    eg4_modbus: DEBUG
    eg4_bms: DEBUG

uart:
  id: uart_0
  baud_rate: 9600
  tx_pin: GPIO16
  rx_pin: GPIO17
  debug:
    direction: BOTH
    dummy_receiver: false
    after:
      timeout: 50ms
    sequence:
      - lambda: UARTDebug::log_hex(direction, bytes, ':');
```

## Troubleshooting

### No data received

1. **Check wiring** - Verify A+, B-, and GND connections
2. **Check baud rate** - EG4 BMS default is 9600
3. **Check address** - Make sure the address matches your BMS configuration
4. **Check power** - RS485 module should be powered with 3.3V
5. **Check termination** - Long cable runs may need 120Ω termination resistors

### Incorrect readings

1. **Check register mapping** - Different BMS models may have different register layouts
2. **Update firmware** - Ensure your BMS has the latest firmware
3. **Check polling interval** - Don't poll too frequently (minimum 1 second recommended)

### CRC errors

1. **Check cable quality** - Use shielded twisted pair cable for RS485
2. **Check cable length** - Keep cables as short as possible (max 1200m for RS485)
3. **Check termination** - Add 120Ω termination resistors at both ends

## Protocol Information

This component implements the EG4 Battery Modbus RTU protocol as documented in the EG4-LL-MODBUS-Communication-Protocol documentation.

**Protocol Details:**
- **Type:** Modbus RTU
- **Function Code:** 0x03 (Read Holding Registers)
- **Baud Rate:** 9600 (default), configurable up to 19200
- **Data Bits:** 8
- **Stop Bits:** 1
- **Parity:** None

## Comparison with Modbus Controller

### Why use this component instead of the built-in Modbus controller?

**Advantages:**
- ✅ **Simpler configuration** - No need to manually configure each register
- ✅ **Better stability** - Native implementation with proper error handling
- ✅ **Lower resource usage** - More efficient memory and CPU usage
- ✅ **Automatic calculations** - Delta voltage, power, etc. calculated automatically
- ✅ **Status decoding** - Human-readable status, warnings, and errors
- ✅ **Better Home Assistant integration** - Proper device classes and units

**Migration from Modbus Controller:**
Simply replace your modbus_controller configuration with this component. All sensors will be available with clearer naming and better organization.

## Contributing

Contributions are welcome! Please feel free to submit pull requests or open issues.

## License

This project is licensed under the Apache License 2.0 - see the LICENSE file for details.

## Credits

- Inspired by [esphome-seplos-bms](https://github.com/syssi/esphome-seplos-bms) by syssi
- Based on the EG4 Modbus protocol documentation
- Original Modbus controller implementation from [esphome-yambms](https://github.com/Sleeper85/esphome-yambms)

## Changelog

### v1.2.0 (2026-11-28)

**Changes**
- Add `mode: passive` to `eg4_modbus`: listen-only decoding of the EG4-LL
  pack-to-pack link, with a structural/CRC frame splitter and the
  `atoms3-link-passive-example.yaml` example
- Link master: with no pack at DIP ID 1, the ESP polls every pack over one
  paralleling-port cable (`waveshare-relay-link-master-example.yaml`).
  Verified on Z02T13 packs on 2026-11-28: four packs, 352 of 352 polls
  answered over 60 s
- `poll_block: single` reads `0x00` x45 per update, as a pack master does
- New sensors: `max_discharge_current` (register 0x27, inferred),
  `balancing_bitmask` and the `balancing` binary sensor (register 0x26)
- Z02T13: blocks starting below `0x2D` keep only `0x00`-`0x2C`, so the T13
  master's `0x00` x54 poll cannot land its tail anywhere else;
  `firmware_version` includes the revision letter Z02T13A keeps in register
  0x78 (e.g. `Z02T13A`), and that register is no longer published as a serial
  number. Model and serial are empty on Z02T13 and stay unknown
- `eg4_bms` decodes blocks by register address instead of by byte count, so any
  block layout (including the link master's `0x00` x45) is understood
- Devices now receive `on_modbus_block(address, function, start_register,
  data, len)` instead of `on_modbus_data(frame)`
- Over TCP: `eg4_modbus` works over ESPHome's `tcp_uart` (2026.11+), with
  `framing: rtu` for transparent gateways or `framing: modbus_tcp` (MBAP, with
  transaction ids) for Modbus TCP gateways. New options `framing` and
  `response_timeout`; `tcp-gateway-link-master-example.yaml`
- The request queue is capped at 32, so polls queued while a link is down
  cannot grow without bound
- Host-side tests in `tests/` (`make -C tests`): frame splitter, a Z02T03 and a
  Z02T13 link capture, the T13 register rules, and Modbus TCP framing

**Register map corrections** (official EG4-LL protocol V01.06 + link capture)
- **Breaking:** `full_capacity` now reads the 32-bit full charge capacity at
  0x1F-0x20 (mA·s, /3 600 000 = Ah). It previously read 0x25, which is the
  design capacity; that is now published as `designed_capacity`. Add
  `designed_capacity` if you relied on the old value.
- `cell_count` uses register 0x24 when available.
- `status` decodes the low byte as bits, so combined states are no longer
  reported as `Unknown`.
- Cycle count (32-bit at 0x1D-0x1E, high word first) and the six 1-byte
  temperature sensors at 0x21-0x23 were confirmed correct.

### v1.1.4 (2026-11-15)
- Only the reply to the request in flight ends the wait before the next request. A
  late reply from another pack, or for another register block, still reaches its
  device but no longer lets the next request go out while the expected reply is
  still on its way ([#9](https://github.com/RAR/esphome-eg4-bms/issues/9))
- A frame whose function code is neither 0x03 nor an exception is dropped instead of
  buffered until the bus goes quiet

### v1.1.3 (2026-11-10)
- Leave the bus quiet for `turnaround_time` (default 50 ms) after a reply before the
  next request. On a bus with several packs, a request sent within a few ms of
  another pack's reply was often not answered; v1.1.2's per-block tracking turned
  those misses into packs going offline ([#9](https://github.com/RAR/esphome-eg4-bms/issues/9))
- The "No response received" and "Modbus response timeout" warnings name the
  address and register of the request

### v1.1.2 (2026-11-10)
- Track each data block on its own: the BMS goes offline when either block has
  had no valid reply for `max_no_response_count` of its polls, and that block's
  sensors publish NaN. Before, a valid capacity/SOC block kept a BMS online
  while its voltage, current and cell readings went stale (and vice versa)
  ([#9](https://github.com/RAR/esphome-eg4-bms/issues/9))
- A Modbus exception reply no longer counts as the BMS answering
- `online_status` stays off at boot until both blocks have been read
- The threshold now counts each block's own polls. The two blocks alternate, so
  a BMS that stops answering altogether goes offline after about twice as many
  updates as before (100 s instead of 50 s at the default 10 s and 5)

### v1.1.1 (2026-11-09)
- Build on ESPHome 2026.11, which removed `format_hex_pretty()`: the frame logs use
  the component's own formatter (same output)

### v1.1.0 (2026-08-10)

**Breaking changes**
- `designed_capacity` has been removed. It was configurable but never populated
  and has no known register; remove it from your YAML.
- `address` is now validated to 0x01-0xF7, rejecting the 0x00 broadcast address.

**Changes**
- Reject CRC-valid but all-zero register blocks instead of publishing false
  zeroes, retaining the last good values ([#7](https://github.com/RAR/esphome-eg4-bms/issues/7))
- Only reset the online tracker on a plausible data block
- Add the `rejected_frame_count` diagnostic sensor
- Make the missed-update threshold configurable via `max_no_response_count`
- Fix `average_cell_voltage` in the ESP32 examples and docs; the schema key is
  `cell_average_voltage`
- Saturate the missed-update counter instead of letting it wrap, which flapped a
  long-dead BMS back online every 256 polls
- Drop `device_class: energy` from the Ah capacity sensors, which Home Assistant
  rejects as a unit mismatch and excludes from long-term statistics
- Publish `cell_count` (previously configurable but never populated)
- Remove `designed_capacity`, which was never populated and has no known register
- Text-sensor blocks no longer mark a BMS online; only a valid data block does,
  so a unit returning zeroed measurements can no longer be kept online by its
  model-string reply
- Reject Modbus addresses outside 0x01-0xF7 and log an error at startup when two
  devices on one bus share an address
- Mark the bitmask and cell-index sensors as diagnostic entities
- Correct the register map in PROJECT_SUMMARY.md, document the missing sensors,
  clarify that `charging`/`discharging` mean "permitted" rather than "active",
  and fix the UART debug snippet, which never triggered on binary Modbus frames
- Set device class battery for SoC and SoH sensors (#6)
- Fix the BMS RJ45 pinout in the docs; RS485 is on pins 1/2 and 7/8, not 4/5 (#4)

### v1.0.0 (2025-12-08)
- Initial release
- Native Modbus RTU implementation
- Support for all EG4 LL series batteries
- Comprehensive sensor suite
- Multi-BMS support

## Support

For issues, questions, or feature requests, please open an issue on GitHub.
