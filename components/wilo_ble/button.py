"""Buttons that trigger pump actions. Where each id comes from is in docs/PROTOCOL.md."""

import esphome.codegen as cg
from esphome.components import button
import esphome.config_validation as cv
from esphome.const import CONF_TYPE, CONF_VALUE, ENTITY_CATEGORY_CONFIG

from . import CONF_WILO_BLE_ID, WILO_BLE_CHILD_SCHEMA, WiloBle, parameter_id, wilo_ble_ns

DEPENDENCIES = ["wilo_ble"]

CONF_PARAMETER = "parameter"
TYPE_PARAMETER = "parameter"

WiloButton = wilo_ble_ns.class_("WiloButton", button.Button, cg.Parented.template(WiloBle))

# type: (parameter, value written, schema defaults)
KNOWN_BUTTONS = {
    # The app's Maintenance screen resets the energy meter by writing 0 here.
    "reset_energy": (0x0A22, 0, {"icon": "mdi:counter", "entity_category": ENTITY_CATEGORY_CONFIG}),
    # Maintenance screen: the toggles write 1 to start and 0 to stop. The pump ends both by itself.
    "air_venting": (0x0605, 1, {"icon": "mdi:air-filter", "entity_category": ENTITY_CATEGORY_CONFIG}),
    "manual_restart": (0x05C9, 1, {"icon": "mdi:restart", "entity_category": ENTITY_CATEGORY_CONFIG}),
}

CONFIG_SCHEMA = cv.typed_schema(
    {
        TYPE_PARAMETER: button.button_schema(WiloButton, entity_category=ENTITY_CATEGORY_CONFIG)
        .extend(WILO_BLE_CHILD_SCHEMA)
        .extend(
            {
                cv.Required(CONF_PARAMETER): parameter_id,
                cv.Required(CONF_VALUE): cv.uint32_t,
            }
        ),
        **{
            name: button.button_schema(WiloButton, **schema).extend(WILO_BLE_CHILD_SCHEMA)
            for name, (_, _, schema) in KNOWN_BUTTONS.items()
        },
    },
    key=CONF_TYPE,
    default_type=TYPE_PARAMETER,
)


async def to_code(config):
    hub = await cg.get_variable(config[CONF_WILO_BLE_ID])
    var = await button.new_button(config)
    await cg.register_parented(var, hub)
    if config[CONF_TYPE] == TYPE_PARAMETER:
        cg.add(var.configure(config[CONF_PARAMETER], config[CONF_VALUE]))
    else:
        parameter, value, _ = KNOWN_BUTTONS[config[CONF_TYPE]]
        cg.add(var.configure(parameter, value))
