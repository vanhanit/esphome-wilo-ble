"""Control mode and speed step of a Stratos PICO. Where the values come from is in docs/PROTOCOL.md."""

import esphome.codegen as cg
from esphome.components import select
import esphome.config_validation as cv
from esphome.const import CONF_TYPE, ENTITY_CATEGORY_CONFIG

from . import CONF_WILO_BLE_ID, WILO_BLE_CHILD_SCHEMA, WiloBle, wilo_ble_ns

DEPENDENCIES = ["wilo_ble"]

TYPE_CONTROL_MODE = "control_mode"
TYPE_SPEED_STEP = "speed_step"
SPEED_STEPS = ["I", "II", "III"]

WiloControlModeSelect = wilo_ble_ns.class_(
    "WiloControlModeSelect", select.Select, cg.Parented.template(WiloBle)
)
WiloSpeedStepSelect = wilo_ble_ns.class_(
    "WiloSpeedStepSelect", select.Select, cg.Parented.template(WiloBle)
)

CONF_PUMP_VARIANT = "pump_variant"

# Option: (basic control mode 0001, installation 0bc6), as the app writes them. The app offers
# a fixed list per pump type, not one read from the pump (docs/PROTOCOL.md, Control mode).
RADIATORS = ("Radiators", (10, 1))
FLOOR_HEATING = ("Floor heating", (8, 2))
DP_C = ("Constant differential pressure (Δp-c)", (8, 0))
DP_V = ("Variable differential pressure (Δp-v)", (10, 0))
DYNAMIC_ADAPT = ("Dynamic Adapt plus", (40, 0))
T_CONST = ("Constant temperature (T-const)", (32, 0))
N_CONST = ("Constant speed (n-const)", (1, 0))
CONTROL_MODES = {
    # Stratos PICO (plus): wizard modes, then manual settings.
    "pico": dict([RADIATORS, FLOOR_HEATING, DP_C, DP_V, DYNAMIC_ADAPT, N_CONST]),
    # Stratos PICO-Z, for hot water circulation.
    "pico_z": dict([T_CONST, DP_C, N_CONST]),
}

CONFIG_SCHEMA = cv.typed_schema(
    {
        TYPE_CONTROL_MODE: select.select_schema(
            WiloControlModeSelect, icon="mdi:tune-variant", entity_category=ENTITY_CATEGORY_CONFIG
        )
        .extend(WILO_BLE_CHILD_SCHEMA)
        .extend(
            {
                cv.Optional(CONF_PUMP_VARIANT, default="pico"): cv.one_of(
                    *CONTROL_MODES, lower=True
                ),
            }
        ),
        # Speed I, II or III of constant speed mode; the pump lists the speeds in 06e7.
        TYPE_SPEED_STEP: select.select_schema(
            WiloSpeedStepSelect, icon="mdi:speedometer", entity_category=ENTITY_CATEGORY_CONFIG
        ).extend(WILO_BLE_CHILD_SCHEMA),
    },
    key=CONF_TYPE,
    default_type=TYPE_CONTROL_MODE,
)


async def to_code(config):
    hub = await cg.get_variable(config[CONF_WILO_BLE_ID])
    if config[CONF_TYPE] == TYPE_SPEED_STEP:
        var = await select.new_select(config, options=SPEED_STEPS)
        await cg.register_parented(var, hub)
        cg.add(var.configure())
        return
    modes = CONTROL_MODES[config[CONF_PUMP_VARIANT]]
    var = await select.new_select(config, options=list(modes))
    await cg.register_parented(var, hub)
    for basic_mode, installation in modes.values():
        cg.add(var.add_mode(basic_mode, installation))
    cg.add(var.configure())
