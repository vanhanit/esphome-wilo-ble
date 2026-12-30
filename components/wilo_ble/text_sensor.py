import esphome.codegen as cg
from esphome.components import esp32_ble_tracker, text_sensor
import esphome.config_validation as cv
from esphome.const import CONF_TYPE

from . import (
    CONF_WILO_BLE_ID,
    POLL_SCHEMA,
    WILO_BLE_CHILD_SCHEMA,
    WiloBle,
    apply_poll,
    parameter_id,
    wilo_ble_ns,
)

DEPENDENCIES = ["wilo_ble"]

CONF_PARAMETER = "parameter"
CONF_FORMAT = "format"
FORMAT_PLAIN = "plain"
FORMAT_VERSION = "version"
TYPE_STATUS = "status"
TYPE_PARAMETER = "parameter"
TYPE_NEARBY = "nearby"
TYPE_FAULT = "fault"

WiloNearbySensor = wilo_ble_ns.class_(
    "WiloNearbySensor",
    text_sensor.TextSensor,
    cg.Component,
    esp32_ble_tracker.ESPBTDeviceListener,
)
WiloFaultTextSensor = wilo_ble_ns.class_(
    "WiloFaultTextSensor", text_sensor.TextSensor, cg.Parented.template(WiloBle)
)

CONFIG_SCHEMA = cv.typed_schema(
    {
        TYPE_STATUS: text_sensor.text_sensor_schema(
            entity_category="diagnostic", icon="mdi:bluetooth-connect"
        ).extend(WILO_BLE_CHILD_SCHEMA),
        # Wilo modules in range, to find the mac_address for ble_client.
        TYPE_NEARBY: text_sensor.text_sensor_schema(
            WiloNearbySensor, entity_category="diagnostic", icon="mdi:bluetooth-settings"
        )
        .extend(cv.COMPONENT_SCHEMA)
        .extend(esp32_ble_tracker.ESP_BLE_DEVICE_SCHEMA),
        # Active warnings and errors with the codes the pump shows.
        TYPE_FAULT: text_sensor.text_sensor_schema(
            WiloFaultTextSensor, icon="mdi:alert-circle-outline"
        ).extend(WILO_BLE_CHILD_SCHEMA),
        TYPE_PARAMETER: text_sensor.text_sensor_schema()
        .extend(WILO_BLE_CHILD_SCHEMA)
        .extend(POLL_SCHEMA)
        .extend(
            {
                cv.Required(CONF_PARAMETER): parameter_id,
                # "version" shows an integer like the app shows the software version: 10400 as "01.04.00".
                cv.Optional(CONF_FORMAT, default=FORMAT_PLAIN): cv.one_of(
                    FORMAT_PLAIN, FORMAT_VERSION, lower=True
                ),
            }
        ),
    },
    key=CONF_TYPE,
    default_type=TYPE_PARAMETER,
)


async def to_code(config):
    if config[CONF_TYPE] == TYPE_NEARBY:
        var = await text_sensor.new_text_sensor(config)
        await cg.register_component(var, config)
        await esp32_ble_tracker.register_ble_device(var, config)
        return
    hub = await cg.get_variable(config[CONF_WILO_BLE_ID])
    var = await text_sensor.new_text_sensor(config)
    if config[CONF_TYPE] == TYPE_FAULT:
        await cg.register_parented(var, hub)
        cg.add(var.configure())
    elif config[CONF_TYPE] == TYPE_STATUS:
        cg.add(hub.set_status_text_sensor(var))
    else:
        cg.add(
            hub.register_text_sensor(
                config[CONF_PARAMETER], var, config[CONF_FORMAT] == FORMAT_VERSION
            )
        )
        apply_poll(hub, config[CONF_PARAMETER], config)
