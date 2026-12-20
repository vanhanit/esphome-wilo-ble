import esphome.codegen as cg
from esphome.components import sensor
import esphome.config_validation as cv

from . import CONF_WILO_BLE_ID, WILO_BLE_CHILD_SCHEMA, parameter_id

DEPENDENCIES = ["wilo_ble"]

CONF_PARAMETER = "parameter"
CONF_VALUE_MASK = "value_mask"

CONFIG_SCHEMA = sensor.sensor_schema().extend(WILO_BLE_CHILD_SCHEMA).extend(
    {
        cv.Required(CONF_PARAMETER): parameter_id,
        # Some unsigned values carry flags in the upper bits.
        cv.Optional(CONF_VALUE_MASK, default=0xFFFFFFFF): cv.hex_uint32_t,
    }
)


async def to_code(config):
    hub = await cg.get_variable(config[CONF_WILO_BLE_ID])
    var = await sensor.new_sensor(config)
    cg.add(hub.register_sensor(config[CONF_PARAMETER], config[CONF_VALUE_MASK], var))
