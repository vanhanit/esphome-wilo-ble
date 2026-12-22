import esphome.codegen as cg
from esphome.components import sensor
import esphome.config_validation as cv
from esphome.const import (
    CONF_OFFSET,
    CONF_TYPE,
    DEVICE_CLASS_DURATION,
    DEVICE_CLASS_ENERGY,
    DEVICE_CLASS_POWER,
    DEVICE_CLASS_TEMPERATURE,
    DEVICE_CLASS_VOLTAGE,
    DEVICE_CLASS_VOLUME_FLOW_RATE,
    ENTITY_CATEGORY_DIAGNOSTIC,
    STATE_CLASS_MEASUREMENT,
    STATE_CLASS_TOTAL_INCREASING,
    UNIT_CELSIUS,
    UNIT_KILOWATT_HOURS,
    UNIT_METER,
    UNIT_PERCENT,
    UNIT_REVOLUTIONS_PER_MINUTE,
    UNIT_SECOND,
    UNIT_VOLT,
    UNIT_WATT,
)

from . import (
    CONF_INDEX,
    CONF_WILO_BLE_ID,
    INDEX_SCHEMA,
    POLL_SCHEMA,
    WILO_BLE_CHILD_SCHEMA,
    apply_poll,
    parameter_id,
    parameter_key,
    wilo_ble_ns,
)

DEPENDENCIES = ["wilo_ble"]

CONF_PARAMETER = "parameter"
CONF_VALUE_MASK = "value_mask"
CONF_DIVISOR = "divisor"
TYPE_PARAMETER = "parameter"
# Not a pump parameter: how many parameters the component reads per request.
TYPE_BATCH_SIZE = "batch_size"

Scaling = wilo_ble_ns.namespace("protocol").struct("Scaling")


def _known(parameter, *, offset=0, divisor=1.0, signed_16=False, **schema):
    return (parameter, offset, divisor, signed_16), schema


# Where each id and scale comes from is described in docs/PROTOCOL.md.
KNOWN_SENSORS = {
    "head": _known(
        0x08FD,
        divisor=1024,
        unit_of_measurement=UNIT_METER,
        icon="mdi:arrow-expand-vertical",
        accuracy_decimals=2,
        state_class=STATE_CLASS_MEASUREMENT,
    ),
    "flow": _known(
        0x08FE,
        divisor=1024,
        signed_16=True,
        unit_of_measurement="m³/h",
        accuracy_decimals=2,
        device_class=DEVICE_CLASS_VOLUME_FLOW_RATE,
        state_class=STATE_CLASS_MEASUREMENT,
    ),
    "speed": _known(
        0x09D9,
        offset=0x8000,
        divisor=2,
        unit_of_measurement=UNIT_REVOLUTIONS_PER_MINUTE,
        icon="mdi:speedometer",
        accuracy_decimals=0,
        state_class=STATE_CLASS_MEASUREMENT,
    ),
    "temperature": _known(
        0x03A2,
        offset=14335,
        divisor=256,
        unit_of_measurement=UNIT_CELSIUS,
        accuracy_decimals=1,
        device_class=DEVICE_CLASS_TEMPERATURE,
        state_class=STATE_CLASS_MEASUREMENT,
    ),
    "power": _known(
        0x09EE,
        divisor=2,
        unit_of_measurement=UNIT_WATT,
        accuracy_decimals=1,
        device_class=DEVICE_CLASS_POWER,
        state_class=STATE_CLASS_MEASUREMENT,
    ),
    "voltage": _known(
        0x09ED,
        divisor=128,
        unit_of_measurement=UNIT_VOLT,
        accuracy_decimals=0,
        device_class=DEVICE_CLASS_VOLTAGE,
        state_class=STATE_CLASS_MEASUREMENT,
        entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
    ),
    "energy": _known(
        0x0A0C,
        divisor=128,
        unit_of_measurement=UNIT_KILOWATT_HOURS,
        accuracy_decimals=1,
        device_class=DEVICE_CLASS_ENERGY,
        state_class=STATE_CLASS_TOTAL_INCREASING,
    ),
    "operating_time": _known(
        0x09DC,
        unit_of_measurement=UNIT_SECOND,
        accuracy_decimals=0,
        device_class=DEVICE_CLASS_DURATION,
        state_class=STATE_CLASS_TOTAL_INCREASING,
        entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
    ),
    # Remaining time of air venting or of the manual restart, whichever runs.
    "maintenance_remaining_time": _known(
        0x060A,
        unit_of_measurement=UNIT_SECOND,
        icon="mdi:timer-sand",
        accuracy_decimals=0,
        device_class=DEVICE_CLASS_DURATION,
        entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
    ),
    "setpoint": _known(
        0x0079,
        divisor=163.84,
        unit_of_measurement=UNIT_PERCENT,
        icon="mdi:target",
        accuracy_decimals=1,
        state_class=STATE_CLASS_MEASUREMENT,
    ),
}


CONFIG_SCHEMA = cv.typed_schema(
    {
        TYPE_PARAMETER: sensor.sensor_schema()
        .extend(WILO_BLE_CHILD_SCHEMA)
        .extend(POLL_SCHEMA)
        .extend(
            {
                cv.Required(CONF_PARAMETER): parameter_id,
                cv.Optional(CONF_INDEX): INDEX_SCHEMA,
                cv.Optional(CONF_VALUE_MASK, default=0xFFFFFFFF): cv.hex_uint32_t,
                # value = (raw - offset) / divisor
                cv.Optional(CONF_OFFSET, default=0): cv.uint32_t,
                cv.Optional(CONF_DIVISOR, default=1): cv.positive_not_null_float,
            }
        ),
        TYPE_BATCH_SIZE: sensor.sensor_schema(
            icon="mdi:format-list-numbered",
            accuracy_decimals=0,
            entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
        ).extend(WILO_BLE_CHILD_SCHEMA),
        **{
            name: sensor.sensor_schema(**schema)
            .extend(WILO_BLE_CHILD_SCHEMA)
            .extend(POLL_SCHEMA)
            for name, (_, schema) in KNOWN_SENSORS.items()
        },
    },
    key=CONF_TYPE,
    default_type=TYPE_PARAMETER,
)


async def to_code(config):
    hub = await cg.get_variable(config[CONF_WILO_BLE_ID])
    var = await sensor.new_sensor(config)
    if config[CONF_TYPE] == TYPE_BATCH_SIZE:
        cg.add(hub.set_batch_size_sensor(var))
        return
    mask = 0xFFFFFFFF
    signed_16 = False
    if config[CONF_TYPE] == TYPE_PARAMETER:
        parameter = parameter_key(config[CONF_PARAMETER], config.get(CONF_INDEX))
        mask = config[CONF_VALUE_MASK]
        offset = config[CONF_OFFSET]
        divisor = config[CONF_DIVISOR]
    else:
        (parameter, offset, divisor, signed_16), _ = KNOWN_SENSORS[config[CONF_TYPE]]
    scaling = cg.StructInitializer(
        Scaling,
        ("mask", mask),
        ("offset", offset),
        ("divisor", float(divisor)),
        ("signed_16", signed_16),
    )
    cg.add(hub.register_sensor(parameter, scaling, var))
    apply_poll(hub, parameter, config)
