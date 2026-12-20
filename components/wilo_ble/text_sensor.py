import esphome.codegen as cg
from esphome.components import text_sensor
import esphome.config_validation as cv
from esphome.const import CONF_TYPE

from . import CONF_WILO_BLE_ID, WILO_BLE_CHILD_SCHEMA, parameter_id

DEPENDENCIES = ["wilo_ble"]

CONF_PARAMETER = "parameter"
TYPE_STATUS = "status"
TYPE_PARAMETER = "parameter"

CONFIG_SCHEMA = cv.typed_schema(
    {
        TYPE_STATUS: text_sensor.text_sensor_schema(
            entity_category="diagnostic", icon="mdi:bluetooth-connect"
        ).extend(WILO_BLE_CHILD_SCHEMA),
        TYPE_PARAMETER: text_sensor.text_sensor_schema()
        .extend(WILO_BLE_CHILD_SCHEMA)
        .extend({cv.Required(CONF_PARAMETER): parameter_id}),
    },
    key=CONF_TYPE,
    default_type=TYPE_PARAMETER,
)


async def to_code(config):
    hub = await cg.get_variable(config[CONF_WILO_BLE_ID])
    var = await text_sensor.new_text_sensor(config)
    if config[CONF_TYPE] == TYPE_STATUS:
        cg.add(hub.set_status_text_sensor(var))
    else:
        cg.add(hub.register_text_sensor(config[CONF_PARAMETER], var))
