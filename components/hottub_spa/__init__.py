"""Local ESPHome component for a Balboa spa pack (RS485, 115200 baud).

Written from scratch for this hot tub. It keeps the WANTED state (mode, temperature, jet 1,
light, filter 1, clock) and sends one command at a time until the tub reports it has
taken effect, retrying with back-off, so Home Assistant can fire and forget.
"""
import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.components import uart
from esphome.const import CONF_ID

DEPENDENCIES = ["uart"]
AUTO_LOAD = ["sensor", "binary_sensor", "text_sensor", "number", "select", "switch"]
CODEOWNERS = []

hottub_spa_ns = cg.esphome_ns.namespace("hottub_spa")
HotTubSpa = hottub_spa_ns.class_("HotTubSpa", cg.Component, uart.UARTDevice)

CONFIG_SCHEMA = (
    cv.Schema({cv.GenerateID(): cv.declare_id(HotTubSpa)})
    .extend(cv.COMPONENT_SCHEMA)
    .extend(uart.UART_DEVICE_SCHEMA)
)


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    await uart.register_uart_device(var, config)
