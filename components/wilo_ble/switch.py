"""Switches that change pump settings. Where each id comes from is in docs/PROTOCOL.md."""

import esphome.codegen as cg
from esphome.components import switch
import esphome.config_validation as cv
from esphome.const import CONF_TYPE, ENTITY_CATEGORY_CONFIG

from . import CONF_INDEX, INDEX_SCHEMA, parameter_key, CONF_WILO_BLE_ID, WILO_BLE_CHILD_SCHEMA, WiloBle, parameter_id, wilo_ble_ns

DEPENDENCIES = ["wilo_ble"]

CONF_PARAMETER = "parameter"
CONF_ON_VALUE = "on_value"
CONF_OFF_VALUE = "off_value"
TYPE_PARAMETER = "parameter"

WiloSwitch = wilo_ble_ns.class_("WiloSwitch", switch.Switch, cg.Parented.template(WiloBle))
WiloConnectionSwitch = wilo_ble_ns.class_(
    "WiloConnectionSwitch", switch.Switch, cg.Component, cg.Parented.template(WiloBle)
)
TYPE_CONNECTION = "connection"

# type: (parameter, schema defaults). The app writes 1 for on and 0 for off to all of them.
KNOWN_SWITCHES = {
    "pump": (0x0669, {"icon": "mdi:pump"}),
    "night_setback": (0x025A, {"icon": "mdi:weather-night", "entity_category": ENTITY_CATEGORY_CONFIG}),
    "pressure_independent_valves": (0x0191, {"icon": "mdi:valve", "entity_category": ENTITY_CATEGORY_CONFIG}),
}

CONFIG_SCHEMA = cv.typed_schema(
    {
        TYPE_PARAMETER: switch.switch_schema(WiloSwitch, entity_category=ENTITY_CATEGORY_CONFIG)
        .extend(WILO_BLE_CHILD_SCHEMA)
        .extend(
            {
                cv.Required(CONF_PARAMETER): parameter_id,
                cv.Optional(CONF_INDEX): INDEX_SCHEMA,
                cv.Optional(CONF_ON_VALUE, default=1): cv.uint8_t,
                cv.Optional(CONF_OFF_VALUE, default=0): cv.uint8_t,
            }
        ),
        # On: connect (and stay connected); off: disconnect.
        TYPE_CONNECTION: switch.switch_schema(
            WiloConnectionSwitch,
            icon="mdi:bluetooth-connect",
            default_restore_mode="RESTORE_DEFAULT_ON",
        )
        .extend(WILO_BLE_CHILD_SCHEMA)
        .extend(cv.COMPONENT_SCHEMA),
        **{
            name: switch.switch_schema(WiloSwitch, **schema).extend(WILO_BLE_CHILD_SCHEMA)
            for name, (_, schema) in KNOWN_SWITCHES.items()
        },
    },
    key=CONF_TYPE,
    default_type=TYPE_PARAMETER,
)


async def to_code(config):
    hub = await cg.get_variable(config[CONF_WILO_BLE_ID])
    var = await switch.new_switch(config)
    await cg.register_parented(var, hub)
    if config[CONF_TYPE] == TYPE_CONNECTION:
        await cg.register_component(var, config)
        return
    if config[CONF_TYPE] == TYPE_PARAMETER:
        key = parameter_key(config[CONF_PARAMETER], config.get(CONF_INDEX))
        cg.add(var.configure(key, config[CONF_ON_VALUE], config[CONF_OFF_VALUE]))
    else:
        cg.add(var.configure(KNOWN_SWITCHES[config[CONF_TYPE]][0], 1, 0))
