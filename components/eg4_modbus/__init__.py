import esphome.codegen as cg
import esphome.config_validation as cv
from esphome import pins
from esphome.components import uart
from esphome.const import CONF_FLOW_CONTROL_PIN, CONF_ID, CONF_MODE

CODEOWNERS = ["@rar"]
DEPENDENCIES = ["uart"]
MULTI_CONF = True

CONF_EG4_MODBUS_ID = "eg4_modbus_id"
CONF_TURNAROUND_TIME = "turnaround_time"
CONF_FRAMING = "framing"
CONF_RESPONSE_TIMEOUT = "response_timeout"

eg4_modbus_ns = cg.esphome_ns.namespace("eg4_modbus")
EG4Modbus = eg4_modbus_ns.class_("EG4Modbus", cg.Component, uart.UARTDevice)
EG4ModbusDevice = eg4_modbus_ns.class_("EG4ModbusDevice")
EG4ModbusMode = eg4_modbus_ns.enum("EG4ModbusMode")
EG4ModbusFraming = eg4_modbus_ns.enum("EG4ModbusFraming")

# active:  the hub polls its devices (bus master).
# passive: the hub only listens to another master polling the devices (e.g. the
#          DIP-ID-1 pack on the EG4 link port) and never writes to the UART.
MODES = {
    "active": EG4ModbusMode.EG4_MODBUS_MODE_ACTIVE,
    "passive": EG4ModbusMode.EG4_MODBUS_MODE_PASSIVE,
}

# rtu:        Modbus RTU - a UART, or a transparent TCP-to-RS485 gateway
#             through ESPHome's tcp_uart.
# modbus_tcp: Modbus TCP (MBAP) through tcp_uart, for a gateway that converts
#             to RTU on the bus and can share it with other clients.
FRAMINGS = {
    "rtu": EG4ModbusFraming.EG4_MODBUS_FRAMING_RTU,
    "modbus_tcp": EG4ModbusFraming.EG4_MODBUS_FRAMING_MODBUS_TCP,
}


def _validate(config):
    if config[CONF_FRAMING] == "modbus_tcp" and config[CONF_MODE] == "passive":
        raise cv.Invalid(
            "passive mode needs the raw bus traffic: use framing: rtu with a "
            "transparent gateway (a Modbus TCP gateway only returns replies to "
            "its own clients' requests)"
        )
    return config


CONFIG_SCHEMA = cv.All(
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(EG4Modbus),
            cv.Optional(CONF_FLOW_CONTROL_PIN): pins.gpio_output_pin_schema,
            cv.Optional(CONF_MODE, default="active"): cv.enum(MODES, lower=True),
            cv.Optional(CONF_FRAMING, default="rtu"): cv.enum(FRAMINGS, lower=True),
            # How long to wait for a reply. Raise it (e.g. 3s) behind a gateway
            # that queues requests from several clients.
            cv.Optional(CONF_RESPONSE_TIMEOUT, default="1s"): cv.All(
                cv.positive_time_period_milliseconds,
                cv.Range(
                    min=cv.TimePeriod(milliseconds=100),
                    max=cv.TimePeriod(milliseconds=10000),
                ),
            ),
            # Quiet time after a reply before the next request goes out
            # (active mode; passive mode never transmits).
            cv.Optional(
                CONF_TURNAROUND_TIME, default="50ms"
            ): cv.All(cv.positive_time_period_milliseconds, cv.Range(max=cv.TimePeriod(milliseconds=1000))),
        }
    )
    .extend(cv.COMPONENT_SCHEMA)
    .extend(uart.UART_DEVICE_SCHEMA),
    _validate,
)


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    await uart.register_uart_device(var, config)
    cg.add(var.set_mode(config[CONF_MODE]))
    cg.add(var.set_turnaround_time(config[CONF_TURNAROUND_TIME]))
    cg.add(var.set_framing(config[CONF_FRAMING]))
    cg.add(var.set_response_timeout(config[CONF_RESPONSE_TIMEOUT]))

    if CONF_FLOW_CONTROL_PIN in config:
        pin = await cg.gpio_pin_expression(config[CONF_FLOW_CONTROL_PIN])
        cg.add(var.set_flow_control_pin(pin))


def eg4_modbus_device_schema(default_address):
    schema = {
        cv.GenerateID(CONF_EG4_MODBUS_ID): cv.use_id(EG4Modbus),
    }
    # 0x00 is the Modbus broadcast address and 0xF8-0xFF are reserved, so
    # neither can ever address a single BMS.
    schema[cv.Optional("address", default=default_address)] = cv.All(
        cv.hex_uint8_t, cv.Range(min=0x01, max=0xF7)
    )
    return cv.Schema(schema)


async def register_eg4_modbus_device(var, config):
    parent = await cg.get_variable(config[CONF_EG4_MODBUS_ID])
    cg.add(var.set_parent(parent))
    cg.add(var.set_address(config["address"]))
    cg.add(parent.register_device(var))
