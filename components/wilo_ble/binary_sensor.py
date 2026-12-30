"""Binary sensors for the state of pump actions. Where each id comes from is in docs/PROTOCOL.md."""

import esphome.codegen as cg
from esphome.components import binary_sensor
import esphome.config_validation as cv
from esphome.const import CONF_TYPE, DEVICE_CLASS_PROBLEM, DEVICE_CLASS_RUNNING

from . import (
    CONF_INDEX,
    CONF_WILO_BLE_ID,
    INDEX_SCHEMA,
    WILO_BLE_CHILD_SCHEMA,
    WiloBle,
    parameter_id,
    parameter_key,
    POLL_SCHEMA,
    apply_poll,
    wilo_ble_ns,
)

DEPENDENCIES = ["wilo_ble"]

CONF_PARAMETER = "parameter"
CONF_ON_VALUE = "on_value"
TYPE_PARAMETER = "parameter"
# On while the pump reports a warning or an error.
TYPE_FAULT = "fault"

WiloBinarySensor = wilo_ble_ns.class_(
    "WiloBinarySensor", binary_sensor.BinarySensor, cg.Parented.template(WiloBle)
)
WiloFaultBinarySensor = wilo_ble_ns.class_(
    "WiloFaultBinarySensor", binary_sensor.BinarySensor, cg.Parented.template(WiloBle)
)

# type: (parameter, value meaning on, schema defaults). The app shows both as running with 1;
# its code also compares with 4 on another path, not verified on a Pico.
KNOWN_BINARY_SENSORS = {
    "air_venting": (0x060F, 1, {"icon": "mdi:air-filter", "device_class": DEVICE_CLASS_RUNNING}),
    "manual_restart": (0x05D3, 1, {"icon": "mdi:restart", "device_class": DEVICE_CLASS_RUNNING}),
}

CONFIG_SCHEMA = cv.typed_schema(
    {
        TYPE_PARAMETER: binary_sensor.binary_sensor_schema(WiloBinarySensor)
        .extend(WILO_BLE_CHILD_SCHEMA)
        .extend(
            {
                cv.Required(CONF_PARAMETER): parameter_id,
                cv.Optional(CONF_INDEX): INDEX_SCHEMA,
                cv.Optional(CONF_ON_VALUE, default=1): cv.uint8_t,
            }
        )
        .extend(POLL_SCHEMA),
        TYPE_FAULT: binary_sensor.binary_sensor_schema(
            WiloFaultBinarySensor, device_class=DEVICE_CLASS_PROBLEM
        ).extend(WILO_BLE_CHILD_SCHEMA),
        **{
            name: binary_sensor.binary_sensor_schema(WiloBinarySensor, **schema)
            .extend(WILO_BLE_CHILD_SCHEMA)
            .extend(POLL_SCHEMA)
            for name, (_, _, schema) in KNOWN_BINARY_SENSORS.items()
        },
    },
    key=CONF_TYPE,
    default_type=TYPE_PARAMETER,
)


async def to_code(config):
    hub = await cg.get_variable(config[CONF_WILO_BLE_ID])
    var = await binary_sensor.new_binary_sensor(config)
    await cg.register_parented(var, hub)
    if config[CONF_TYPE] == TYPE_FAULT:
        cg.add(var.configure())
        return
    if config[CONF_TYPE] == TYPE_PARAMETER:
        key = parameter_key(config[CONF_PARAMETER], config.get(CONF_INDEX))
        cg.add(var.configure(key, config[CONF_ON_VALUE]))
    else:
        parameter, on_value, _ = KNOWN_BINARY_SENSORS[config[CONF_TYPE]]
        key = parameter
        cg.add(var.configure(parameter, on_value))
    apply_poll(hub, key, config)
