"""Numbers that change pump settings. Where each id and scale comes from is in docs/PROTOCOL.md."""

import esphome.codegen as cg
from esphome.components import number
import esphome.config_validation as cv
from esphome.const import (
    CONF_MAX_VALUE,
    CONF_MIN_VALUE,
    CONF_MODE,
    CONF_OFFSET,
    CONF_STEP,
    CONF_TYPE,
    CONF_UNIT_OF_MEASUREMENT,
    ENTITY_CATEGORY_CONFIG,
    UNIT_METER,
    UNIT_PERCENT,
)

from . import (
    CONF_INDEX,
    CONF_WILO_BLE_ID,
    INDEX_SCHEMA,
    WILO_BLE_CHILD_SCHEMA,
    WiloBle,
    parameter_id,
    parameter_key,
    wilo_ble_ns,
)

DEPENDENCIES = ["wilo_ble"]

CONF_PARAMETER = "parameter"
CONF_DIVISOR = "divisor"
CONF_MAX_HEAD = "max_head"
TYPE_PARAMETER = "parameter"
TYPE_SETPOINT = "setpoint"
TYPE_PIN = "pin"
TYPE_UPDATE_INTERVAL = "update_interval"
TYPE_SETTINGS_INTERVAL = "settings_interval"
CONF_REMEMBER = "remember"

WiloNumber = wilo_ble_ns.class_("WiloNumber", number.Number, cg.Parented.template(WiloBle))
WiloSetpointNumber = wilo_ble_ns.class_(
    "WiloSetpointNumber", number.Number, cg.Parented.template(WiloBle)
)
WiloPinNumber = wilo_ble_ns.class_(
    "WiloPinNumber", number.Number, cg.Component, cg.Parented.template(WiloBle)
)
WiloIntervalNumber = wilo_ble_ns.class_(
    "WiloIntervalNumber", number.Number, cg.Component, cg.Parented.template(WiloBle)
)
Scaling = wilo_ble_ns.namespace("protocol").struct("Scaling")

# How often values are read, adjustable while running: (min, max) in seconds.
INTERVAL_LIMITS = {TYPE_UPDATE_INTERVAL: (2, 3600), TYPE_SETTINGS_INTERVAL: (10, 86400)}


def _known(parameter, divisor, limits, min_value, max_value, step, unit, icon):
    """limits: the data points holding the pump's own minimum and maximum, or None."""
    return {
        "parameter": parameter,
        "divisor": divisor,
        "limits": limits,
        "defaults": {
            CONF_MIN_VALUE: min_value,
            CONF_MAX_VALUE: max_value,
            CONF_STEP: step,
            CONF_UNIT_OF_MEASUREMENT: unit,
        },
        "icon": icon,
    }


# Settings of the radiator and floor heating modes. The defaults are the app's fallbacks; the
# pump's own limits (df00-df03) replace them once read. The multiplier slider is 80-170 %.
KNOWN_NUMBERS = {
    "radiators": _known(0xDF04, 1, (0xDF00, 0xDF01), 1, 15, 1, None, "mdi:radiator"),
    "floor_area": _known(0xDF05, 1, (0xDF02, 0xDF03), 10, 150, 1, "m²", "mdi:floor-plan"),
    "setpoint_multiplier": _known(0xDF06, 40.96, None, 80, 170, 1, UNIT_PERCENT, "mdi:percent"),
}


def _defaults(config):
    config = dict(config)
    if config[CONF_TYPE] == TYPE_PIN:
        config.update({CONF_MIN_VALUE: 0, CONF_MAX_VALUE: 9999, CONF_STEP: 1})
        if config.get(CONF_MODE) == "AUTO":
            config[CONF_MODE] = cv.enum(number.NUMBER_MODES, upper=True)("BOX")  # typing beats a slider
        return config
    if config[CONF_TYPE] in INTERVAL_LIMITS:
        low, high = INTERVAL_LIMITS[config[CONF_TYPE]]
        config.setdefault(CONF_MIN_VALUE, low)
        config.setdefault(CONF_MAX_VALUE, high)
        config.setdefault(CONF_STEP, 1)
        config.setdefault(CONF_UNIT_OF_MEASUREMENT, "s")
        if config.get(CONF_MODE) == "AUTO":
            config[CONF_MODE] = cv.enum(number.NUMBER_MODES, upper=True)("BOX")
    elif config[CONF_TYPE] == TYPE_SETPOINT:
        # The pump's limits for the active mode replace min and max once read.
        max_head = config.get(CONF_MAX_HEAD)
        config.setdefault(CONF_MIN_VALUE, 0.0)
        config.setdefault(CONF_MAX_VALUE, max_head if max_head else 10.0)
        config.setdefault(CONF_STEP, 0.1)
        config.setdefault(CONF_UNIT_OF_MEASUREMENT, UNIT_METER)
    elif config[CONF_TYPE] in KNOWN_NUMBERS:
        for key, value in KNOWN_NUMBERS[config[CONF_TYPE]]["defaults"].items():
            if value is not None:
                config.setdefault(key, value)
    if config[CONF_MIN_VALUE] >= config[CONF_MAX_VALUE]:
        raise cv.Invalid("min_value must be below max_value")
    return config


LIMITS_SCHEMA = {
    cv.Optional(CONF_MIN_VALUE): cv.float_,
    cv.Optional(CONF_MAX_VALUE): cv.float_,
    cv.Optional(CONF_STEP): cv.positive_float,
}

CONFIG_SCHEMA = cv.All(
    cv.typed_schema(
        {
            TYPE_PARAMETER: number.number_schema(
                WiloNumber, entity_category=ENTITY_CATEGORY_CONFIG
            )
            .extend(WILO_BLE_CHILD_SCHEMA)
            .extend(
                {
                    cv.Required(CONF_PARAMETER): parameter_id,
                    cv.Optional(CONF_INDEX): INDEX_SCHEMA,
                    # value = (raw - offset) / divisor
                    cv.Optional(CONF_OFFSET, default=0): cv.uint32_t,
                    cv.Optional(CONF_DIVISOR, default=1): cv.positive_not_null_float,
                    cv.Required(CONF_MIN_VALUE): cv.float_,
                    cv.Required(CONF_MAX_VALUE): cv.float_,
                    cv.Optional(CONF_STEP, default=1): cv.positive_float,
                }
            ),
            # The PIN shown on the pump display, sent when the pump asks for it.
            TYPE_PIN: number.number_schema(
                WiloPinNumber,
                icon="mdi:form-textbox-password",
                entity_category=ENTITY_CATEGORY_CONFIG,
            )
            .extend(WILO_BLE_CHILD_SCHEMA)
            .extend(cv.COMPONENT_SCHEMA)
            .extend(
                {
                    # Keep the PIN and send it on every connection: only for modules with
                    # "Dynamic PIN" off, whose PIN does not change.
                    cv.Optional(CONF_REMEMBER, default=False): cv.boolean,
                }
            ),
            # How often live values (update_interval) and settings are read, in seconds.
            **{
                name: number.number_schema(
                    WiloIntervalNumber,
                    icon="mdi:timer-cog-outline",
                    entity_category=ENTITY_CATEGORY_CONFIG,
                )
                .extend(WILO_BLE_CHILD_SCHEMA)
                .extend(cv.COMPONENT_SCHEMA)
                .extend(LIMITS_SCHEMA)
                for name in INTERVAL_LIMITS
            },
            TYPE_SETPOINT: number.number_schema(WiloSetpointNumber, icon="mdi:target")
            .extend(WILO_BLE_CHILD_SCHEMA)
            .extend(
                {
                    # Fixed scale (head at 100 %), e.g. 6 for a Stratos PICO plus 25/1-6. Without it
                    # the scale is read from the pump for the active control mode, as the app does.
                    cv.Optional(CONF_MAX_HEAD): cv.positive_not_null_float,
                    **LIMITS_SCHEMA,
                }
            ),
            **{
                name: number.number_schema(
                    WiloNumber, icon=known["icon"], entity_category=ENTITY_CATEGORY_CONFIG
                )
                .extend(WILO_BLE_CHILD_SCHEMA)
                .extend(LIMITS_SCHEMA)
                for name, known in KNOWN_NUMBERS.items()
            },
        },
        key=CONF_TYPE,
        default_type=TYPE_PARAMETER,
    ),
    _defaults,
)


def _scaling(offset, divisor):
    return cg.StructInitializer(
        Scaling,
        ("mask", 0xFFFFFFFF),
        ("offset", offset),
        ("divisor", float(divisor)),
        ("signed_16", False),
    )


async def to_code(config):
    hub = await cg.get_variable(config[CONF_WILO_BLE_ID])
    var = await number.new_number(
        config,
        min_value=config[CONF_MIN_VALUE],
        max_value=config[CONF_MAX_VALUE],
        step=config[CONF_STEP],
    )
    await cg.register_parented(var, hub)
    kind = config[CONF_TYPE]
    if kind in INTERVAL_LIMITS:
        await cg.register_component(var, config)
        cg.add(var.set_settings(kind == TYPE_SETTINGS_INTERVAL))
    elif kind == TYPE_PIN:
        await cg.register_component(var, config)
        cg.add(var.set_remember(config[CONF_REMEMBER]))
    elif kind == TYPE_SETPOINT:
        if CONF_MAX_HEAD in config:
            cg.add(var.set_fixed_scale(config[CONF_MAX_HEAD]))
        cg.add(var.configure())
    elif kind in KNOWN_NUMBERS:
        known = KNOWN_NUMBERS[kind]
        cg.add(var.configure(known["parameter"], _scaling(0, known["divisor"])))
        if known["limits"] is not None:
            cg.add(var.set_limit_keys(*known["limits"]))
    else:
        key = parameter_key(config[CONF_PARAMETER], config.get(CONF_INDEX))
        cg.add(var.configure(key, _scaling(config[CONF_OFFSET], config[CONF_DIVISOR])))
