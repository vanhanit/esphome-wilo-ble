"""Read a Wilo pump through the Wilo-Smart Connect module BT."""

from esphome import automation
from esphome.automation import maybe_simple_id
import esphome.codegen as cg
from esphome.components import ble_client
import esphome.config_validation as cv
import esphome.final_validate as fv
from esphome.const import CONF_ID, CONF_PIN

CODEOWNERS = ["@vanhanit"]
DEPENDENCIES = ["ble_client"]
AUTO_LOAD = ["sensor", "text_sensor"]
MULTI_CONF = True

CONF_WILO_BLE_ID = "wilo_ble_id"
CONF_HANDSHAKE_TIMEOUT = "handshake_timeout"
CONF_PIN_TIMEOUT = "pin_timeout"
CONF_REQUEST_TIMEOUT = "request_timeout"
CONF_MAX_CONNECTION_ATTEMPTS = "max_connection_attempts"
CONF_SETTINGS_INTERVAL = "settings_interval"
CONF_PAUSE_SCAN = "pause_scan"
CONF_POLL = "poll"

wilo_ble_ns = cg.esphome_ns.namespace("wilo_ble")
WiloBle = wilo_ble_ns.class_(
    "WiloBle", cg.PollingComponent, ble_client.BLEClientNode
)
SendPinAction = wilo_ble_ns.class_("SendPinAction", automation.Action)
ConnectAction = wilo_ble_ns.class_("ConnectAction", automation.Action)
DisconnectAction = wilo_ble_ns.class_("DisconnectAction", automation.Action)


def pin_code(value):
    """Accept exactly four digits. Quotes keep YAML from reading 0123 as an octal number."""
    value = cv.string_strict(value)
    if len(value) != 4 or not (value.isascii() and value.isdigit()):
        raise cv.Invalid('The PIN must be four digits in quotes, for example "0123"')
    return value


CONFIG_SCHEMA = (
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(WiloBle),
            cv.Optional(CONF_PIN): cv.sensitive(pin_code),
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
            # Settings are read this often; measurements every update_interval.
            cv.Optional(
                CONF_SETTINGS_INTERVAL, default="60s"
            ): cv.positive_time_period_milliseconds,
            cv.Optional(CONF_PAUSE_SCAN, default=False): cv.boolean,
        }
    )
    .extend(cv.polling_component_schema("10s"))
    .extend(ble_client.BLE_CLIENT_SCHEMA)
)


def _validate_pause_scan(config):
    """The scan belongs to the whole board, so only pause it when nothing else needs it."""
    if not config[CONF_PAUSE_SCAN]:
        return config
    full_config = fv.full_config.get()
    if len(full_config.get("ble_client", [])) > 1 or "bluetooth_proxy" in full_config:
        raise cv.Invalid(
            "pause_scan stops the Bluetooth scan that the other Bluetooth devices on "
            "this board need",
            path=[CONF_PAUSE_SCAN],
        )
    return config


FINAL_VALIDATE_SCHEMA = _validate_pause_scan

WILO_BLE_CHILD_SCHEMA = cv.Schema(
    {
        cv.GenerateID(CONF_WILO_BLE_ID): cv.use_id(WiloBle),
    }
)


Poll = wilo_ble_ns.enum("Poll", is_class=True)
POLL_CLASSES = {"live": Poll.LIVE, "setting": Poll.SETTING, "static": Poll.STATIC}
# How often an entity's parameter is read: live every update_interval, setting every
# settings_interval, static only after connecting. Each entity type has a default.
POLL_SCHEMA = cv.Schema({cv.Optional(CONF_POLL): cv.enum(POLL_CLASSES, lower=True)})


def apply_poll(hub, key, config):
    if CONF_POLL in config:
        cg.add(hub.set_poll(key, config[CONF_POLL]))


def parameter_id(value):
    """Accept a parameter id as 0x08fd, 2301 or '08fd'."""
    if isinstance(value, str) and not value.lower().startswith("0x"):
        try:
            value = int(value, 16)
        except ValueError as err:
            raise cv.Invalid(f"Invalid parameter id {value!r}") from err
    return cv.hex_uint16_t(value)


CONF_INDEX = "index"
# Some settings are kept per control function: the same id with the CFID as index.
INDEX_SCHEMA = cv.int_range(min=0, max=0xFFFE)


def parameter_key(parameter, index=None):
    """The key the C++ side uses: the id, with index + 1 in the upper 16 bits."""
    return parameter if index is None else parameter | ((index + 1) << 16)


async def to_code(config):
    var = await ble_client.new_ble_node_component(config)
    cg.add(var.set_handshake_timeout(config[CONF_HANDSHAKE_TIMEOUT]))
    cg.add(var.set_pin_timeout(config[CONF_PIN_TIMEOUT]))
    cg.add(var.set_request_timeout(config[CONF_REQUEST_TIMEOUT]))
    if CONF_PIN in config:
        cg.add(var.set_pin(int(config[CONF_PIN], 10)))
    cg.add(var.set_max_connection_attempts(config[CONF_MAX_CONNECTION_ATTEMPTS]))
    cg.add(var.set_settings_interval(config[CONF_SETTINGS_INTERVAL]))
    cg.add(var.set_pause_scan(config[CONF_PAUSE_SCAN]))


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
