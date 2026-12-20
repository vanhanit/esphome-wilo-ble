"""Read a Wilo pump through the Wilo-Smart Connect module BT."""

from esphome import automation
from esphome.automation import maybe_simple_id
import esphome.codegen as cg
from esphome.components import ble_client
import esphome.config_validation as cv
from esphome.const import CONF_ID, CONF_PIN

CODEOWNERS = ["@vanhanit"]
DEPENDENCIES = ["ble_client"]
AUTO_LOAD = ["sensor", "text_sensor"]
MULTI_CONF = True

CONF_WILO_BLE_ID = "wilo_ble_id"
CONF_NODE_ID = "node_id"
CONF_HANDSHAKE_TIMEOUT = "handshake_timeout"
CONF_PIN_TIMEOUT = "pin_timeout"
CONF_REQUEST_TIMEOUT = "request_timeout"
CONF_MAX_CONNECTION_ATTEMPTS = "max_connection_attempts"

wilo_ble_ns = cg.esphome_ns.namespace("wilo_ble")
WiloBle = wilo_ble_ns.class_(
    "WiloBle", cg.PollingComponent, ble_client.BLEClientNode
)
SendPinAction = wilo_ble_ns.class_("SendPinAction", automation.Action)
ConnectAction = wilo_ble_ns.class_("ConnectAction", automation.Action)
DisconnectAction = wilo_ble_ns.class_("DisconnectAction", automation.Action)

CONFIG_SCHEMA = (
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(WiloBle),
            # Seen in captures from one pump; may differ per device.
            cv.Optional(CONF_NODE_ID, default=0x3CE106E7): cv.hex_uint32_t,
            cv.Optional(
                CONF_HANDSHAKE_TIMEOUT, default="5s"
            ): cv.positive_time_period_milliseconds,
            cv.Optional(
                CONF_PIN_TIMEOUT, default="5min"
            ): cv.positive_time_period_milliseconds,
            cv.Optional(
                CONF_REQUEST_TIMEOUT, default="3s"
            ): cv.positive_time_period_milliseconds,
            cv.Optional(CONF_MAX_CONNECTION_ATTEMPTS, default=3): cv.int_range(
                min=1, max=50
            ),
        }
    )
    .extend(cv.polling_component_schema("30s"))
    .extend(ble_client.BLE_CLIENT_SCHEMA)
)

WILO_BLE_CHILD_SCHEMA = cv.Schema(
    {
        cv.GenerateID(CONF_WILO_BLE_ID): cv.use_id(WiloBle),
    }
)


def parameter_id(value):
    """Accept a parameter id as 0x08fd, 2301 or '08fd'."""
    if isinstance(value, str) and not value.lower().startswith("0x"):
        try:
            value = int(value, 16)
        except ValueError as err:
            raise cv.Invalid(f"Invalid parameter id {value!r}") from err
    return cv.hex_uint16_t(value)


async def to_code(config):
    var = await ble_client.new_ble_node_component(config)
    cg.add(var.set_node_id(config[CONF_NODE_ID]))
    cg.add(var.set_handshake_timeout(config[CONF_HANDSHAKE_TIMEOUT]))
    cg.add(var.set_pin_timeout(config[CONF_PIN_TIMEOUT]))
    cg.add(var.set_request_timeout(config[CONF_REQUEST_TIMEOUT]))
    cg.add(var.set_max_connection_attempts(config[CONF_MAX_CONNECTION_ATTEMPTS]))


@automation.register_action(
    "wilo_ble.send_pin",
    SendPinAction,
    cv.Schema(
        {
            cv.GenerateID(): cv.use_id(WiloBle),
            cv.Required(CONF_PIN): cv.templatable(cv.int_range(min=0, max=9999)),
        }
    ),
    synchronous=True,
)
async def send_pin_to_code(config, action_id, template_arg, args):
    var = cg.new_Pvariable(action_id, template_arg)
    await cg.register_parented(var, config[CONF_ID])
    pin = await cg.templatable(config[CONF_PIN], args, cg.uint32)
    cg.add(var.set_pin(pin))
    return var


SIMPLE_ACTION_SCHEMA = maybe_simple_id({cv.GenerateID(): cv.use_id(WiloBle)})


@automation.register_action(
    "wilo_ble.connect", ConnectAction, SIMPLE_ACTION_SCHEMA, synchronous=True
)
@automation.register_action(
    "wilo_ble.disconnect", DisconnectAction, SIMPLE_ACTION_SCHEMA, synchronous=True
)
async def simple_action_to_code(config, action_id, template_arg, args):
    var = cg.new_Pvariable(action_id, template_arg)
    await cg.register_parented(var, config[CONF_ID])
    return var
