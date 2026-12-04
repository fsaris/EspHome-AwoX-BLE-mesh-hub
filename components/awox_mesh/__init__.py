from pathlib import Path
import subprocess

import esphome.codegen as cg
from esphome.components import (
    binary_sensor,
    esp32_ble_client,
    esp32_ble_tracker,
    light,
    sensor,
    switch,
    text_sensor,
)
import esphome.config_validation as cv
from esphome.const import (
    CONF_API,
    CONF_AREA_ID,
    CONF_DEFAULT_TRANSITION_LENGTH,
    CONF_DEVICE_ID,
    CONF_DEVICES,
    CONF_EFFECTS,
    CONF_ESPHOME,
    CONF_GAMMA_CORRECT,
    CONF_ICON,
    CONF_ID,
    CONF_INITIAL_STATE,
    CONF_NAME,
    CONF_POWER,
    CONF_RESTORE_MODE,
    CONF_RESTORE_STATE,
    CONF_TYPE,
    CONF_VOLTAGE,
    DEVICE_CLASS_CONNECTIVITY,
    DEVICE_CLASS_POWER,
    DEVICE_CLASS_VOLTAGE,
    ENTITY_CATEGORY_DIAGNOSTIC,
    ICON_COUNTER,
    STATE_CLASS_MEASUREMENT,
    UNIT_VOLT,
    UNIT_WATT,
)
from esphome.core import CORE
from esphome.core.config import FRIENDLY_NAME_MAX_LEN, Area, Device
import esphome.final_validate as fv
from esphome.types import ConfigType

# Sub-device relation added in ESPHome 2026.11; older versions ignore the key
CONF_RELATION = "relation"
DEVICE_RELATION_VIA = "via"

MIGRATION_URL = (
    "https://github.com/fsaris/EspHome-AwoX-BLE-mesh-hub#migrating-from-device_info"
)

DEPENDENCIES = ["esp32"]

awox_ns = cg.esphome_ns.namespace("awox_mesh")

Awox = awox_ns.class_("AwoxMesh", esp32_ble_tracker.ESPBTDeviceListener, cg.Component)
MeshConnection = awox_ns.class_("MeshConnection", esp32_ble_client.BLEClientBase)
AwoxMeshLight = awox_ns.class_("AwoxMeshLight", light.LightOutput)
AwoxMeshSwitch = awox_ns.class_("AwoxMeshSwitch", switch.Switch)

CONNECTION_SCHEMA = esp32_ble_tracker.ESP_BLE_DEVICE_SCHEMA.extend(
    {
        cv.GenerateID(): cv.declare_id(MeshConnection),
    }
).extend(cv.COMPONENT_SCHEMA)

CONF_MESH_NAME = "mesh_name"
CONF_MESH_PASSWORD = "mesh_password"
CONF_ADDRESS_PREFIX = "address_prefix"
CONF_MIN_RSSI = "min_rssi"
CONF_CONNECTIONS = "connections"
CONF_MAX_CONNECTIONS = "max_connections"
CONF_PAIRING_TIMEOUT = "pairing_timeout"
CONF_COMMAND_MAX_AGE = "command_max_age"
CONF_DEVICE_INFO = "device_info"
CONF_ALLOWED_MESH_IDS = "allowed_mesh_ids"
CONF_ALLOWED_ADDRESSES = "allowed_mac_addresses"
CONF_GROUPS = "groups"
CONF_MESH_ID = "mesh_id"
CONF_ONLINE = "online"
CONF_GROUP_ID = "group_id"
CONF_DEVICE_NAME = "device_name"
CONF_ACTIVE_CONNECTIONS = "active_connections"
CONF_ONLINE_DEVICES = "online_devices"
CONF_UNCONFIGURED_DEVICES = "unconfigured_devices"
CONF_LAST_UNCONFIGURED_DEVICE = "last_unconfigured_device"
MAX_CONNECTIONS = 3
# Group commands are sent to the group id with the high bit set
GROUP_DEST_OFFSET = 0x8000


def AUTO_LOAD(config: ConfigType | None) -> list[str]:
    loads = [
        "esp32_ble_client",
        "esp32_ble_tracker",
        "light",
        "switch",
        "sensor",
        "text_sensor",
    ]
    # binary_sensor only for the optional online sensor, it costs flash otherwise
    devices = (config or {}).get(CONF_DEVICES) or []
    if not config or any(isinstance(d, dict) and CONF_ONLINE in d for d in devices):
        loads.append("binary_sensor")
    return loads


DEVICE_TYPES = {
    "RGB": 0x01,
    "DIM": 0x02,
    "WHITE_TEMP": 0x03,
    "PLUG": 0x04,
}


def validate_connections(config: ConfigType) -> ConfigType:
    conf = config.copy()
    conf[CONF_CONNECTIONS] = [
        CONNECTION_SCHEMA({}) for _ in range(config[CONF_MAX_CONNECTIONS])
    ]
    return conf


# Optional per device: on while the mesh reports the device as reachable
_ONLINE_SCHEMA = binary_sensor.binary_sensor_schema(
    device_class=DEVICE_CLASS_CONNECTIVITY,
    entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
)


# Accepted by the light or switch schema, but without effect here
_UNSUPPORTED_OPTIONS = {
    CONF_RESTORE_MODE: "the state is always taken from the mesh",
    CONF_RESTORE_STATE: "the state is always taken from the mesh",
    CONF_INITIAL_STATE: "the state is always taken from the mesh",
    CONF_GAMMA_CORRECT: "brightness is sent to the mesh without gamma correction",
}


def _light_entity_schema(light_type: light.LightType) -> cv.Schema:
    return light.light_schema(AwoxMeshLight, light_type).extend(
        {
            # Removes the default, so no unused gamma table ends up in the firmware
            cv.Optional(CONF_GAMMA_CORRECT): cv.invalid(
                _UNSUPPORTED_OPTIONS[CONF_GAMMA_CORRECT]
            ),
            # The bulbs fade themselves, an ESPHome transition would flood the mesh with commands
            cv.Optional(
                CONF_DEFAULT_TRANSITION_LENGTH, default="0s"
            ): cv.positive_time_period_milliseconds,
            cv.Optional(CONF_EFFECTS): cv.invalid(
                "Effects are provided by the mesh (Candle, Color loop) and can not be configured"
            ),
        }
    )


_ENTITY_SCHEMAS = {
    "RGB": _light_entity_schema(light.LightType.RGB),
    "WHITE_TEMP": _light_entity_schema(light.LightType.BRIGHTNESS_ONLY),
    "DIM": _light_entity_schema(light.LightType.BRIGHTNESS_ONLY),
    "PLUG": switch.switch_schema(
        AwoxMeshSwitch, block_inverted=True, default_restore_mode="DISABLED"
    ).extend(
        {
            # Only reported by plugs with power monitoring, such as the EGLO PLUG PLUS
            cv.Optional(CONF_POWER): sensor.sensor_schema(
                unit_of_measurement=UNIT_WATT,
                accuracy_decimals=1,
                device_class=DEVICE_CLASS_POWER,
                state_class=STATE_CLASS_MEASUREMENT,
            ),
            cv.Optional(CONF_VOLTAGE): sensor.sensor_schema(
                unit_of_measurement=UNIT_VOLT,
                accuracy_decimals=1,
                device_class=DEVICE_CLASS_VOLTAGE,
                state_class=STATE_CLASS_MEASUREMENT,
            ),
        }
    ),
}

# Sensors of a device entry, with their default name
_DEVICE_SENSORS = {CONF_POWER: "Power", CONF_VOLTAGE: "Voltage", CONF_ONLINE: "Online"}


def _mesh_entity_schema(
    id_key: str,
    id_validator,
    device_id_prefix: str,
    default_icon: str | None = None,
    extra_options: dict | None = None,
):
    """One sub-device with one light or switch entity, named after the sub-device."""
    extra = {
        cv.Required(id_key): id_validator,
        cv.Required(CONF_DEVICE_NAME): cv.All(
            cv.string_no_slash, cv.ByteLength(max=FRIENDLY_NAME_MAX_LEN)
        ),
        cv.Required(CONF_DEVICE_ID): cv.declare_id(Device),
        cv.Optional(CONF_AREA_ID): cv.use_id(Area),
        **(extra_options or {}),
    }
    typed = cv.typed_schema(
        {key: schema.extend(extra) for key, schema in _ENTITY_SCHEMAS.items()},
        upper=True,
    )

    def validator(config: ConfigType) -> ConfigType:
        config = cv.Schema(
            {cv.Required(CONF_NAME): cv.string, cv.Required(id_key): id_validator},
            extra=cv.ALLOW_EXTRA,
        )(config)
        for key, reason in _UNSUPPORTED_OPTIONS.items():
            if key in config:
                raise cv.Invalid(f"'{key}' is not supported: {reason}", path=[key])
        # `name` names the sub-device; the entity itself has no name so HA shows the device name
        config[CONF_DEVICE_NAME] = config[CONF_NAME]
        config[CONF_NAME] = "None"
        # Derived from the mesh id so HA keeps the same device when the list is reordered
        config.setdefault(CONF_DEVICE_ID, f"{device_id_prefix}{config[id_key]}")
        for key, default_name in _DEVICE_SENSORS.items():
            if isinstance(sensor_config := config.get(key), dict):
                # Shown in HA next to the switch, on the same sub-device
                sensor_config.setdefault(CONF_NAME, default_name)
                sensor_config.setdefault(CONF_DEVICE_ID, config[CONF_DEVICE_ID])
        if default_icon is not None:
            config.setdefault(CONF_ICON, default_icon)
        return typed(config)

    return validator


DEVICE_SCHEMA = _mesh_entity_schema(
    CONF_MESH_ID,
    cv.int_range(min=1, max=GROUP_DEST_OFFSET - 1),
    "awox_mesh_",
    extra_options={cv.Optional(CONF_ONLINE): _ONLINE_SCHEMA},
)
GROUP_SCHEMA = _mesh_entity_schema(
    CONF_GROUP_ID,
    cv.int_range(min=0, max=0xFF),
    "awox_mesh_group_",
    default_icon="mdi:lightbulb-group",
)


def _require_friendly_name(config: ConfigType) -> ConfigType:
    """The light or switch of an entry has no name of its own, ESPHome then needs a friendly_name."""
    if CORE.friendly_name is None and (
        config.get(CONF_DEVICES) or config.get(CONF_GROUPS)
    ):
        raise cv.Invalid(
            "Set 'friendly_name' under 'esphome:', for example 'friendly_name: AwoX mesh hub'. "
            "It is needed for the 'devices' and 'groups': each entry becomes a device with "
            "the 'name' of the entry, and its light or switch has no name of its own."
        )
    return config


def _validate_unique(key: str):
    def validator(entries: list[ConfigType]) -> list[ConfigType]:
        seen = set()
        for entry in entries:
            if entry[key] in seen:
                raise cv.Invalid(f"Duplicate {key} {entry[key]}")
            seen.add(entry[key])
        return entries

    return validator


# Too short would drop every link or command, too long does not fit the milliseconds in 32 bits
_TIMING = cv.All(
    cv.positive_time_period_milliseconds,
    cv.Range(min=cv.TimePeriod(seconds=1), max=cv.TimePeriod(minutes=10)),
)


CONFIG_SCHEMA = cv.All(
    _require_friendly_name,
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(Awox),
            cv.Required(CONF_MESH_NAME): cv.All(
                cv.string_strict,
                cv.Length(max=8),
            ),
            cv.Required(CONF_MESH_PASSWORD): cv.All(
                cv.string_strict,
                cv.Length(max=8),
            ),
            cv.Optional(CONF_ADDRESS_PREFIX): cv.string_strict,
            cv.Optional(CONF_MAX_CONNECTIONS, default=2): cv.int_range(
                min=1, max=MAX_CONNECTIONS
            ),
            cv.Optional(CONF_COMMAND_MAX_AGE, default="20s"): _TIMING,
            cv.Optional(CONF_PAIRING_TIMEOUT, default="10s"): _TIMING,
            cv.Optional(CONF_MIN_RSSI): cv.int_range(min=-100, max=-10),
            cv.Optional(CONF_ALLOWED_MESH_IDS, default=[]): cv.ensure_list(cv.int_),
            cv.Optional(CONF_ALLOWED_ADDRESSES, default=[]): cv.ensure_list(
                cv.mac_address
            ),
            cv.Optional(CONF_DEVICE_INFO): cv.invalid(
                "'device_info' has been removed. Set 'type' (and 'icon') on each "
                f"'devices' entry and remove 'device_info'. See {MIGRATION_URL}"
            ),
            cv.Optional(CONF_DEVICES, default=[]): cv.All(
                cv.ensure_list(DEVICE_SCHEMA), _validate_unique(CONF_MESH_ID)
            ),
            cv.Optional(CONF_GROUPS, default=[]): cv.All(
                cv.ensure_list(GROUP_SCHEMA), _validate_unique(CONF_GROUP_ID)
            ),
            cv.Optional(CONF_LAST_UNCONFIGURED_DEVICE): text_sensor.text_sensor_schema(
                icon="mdi:lightbulb-question-outline",
                entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
            ),
            cv.Optional(CONF_ACTIVE_CONNECTIONS): sensor.sensor_schema(
                icon="mdi:connection",
                accuracy_decimals=0,
                state_class=STATE_CLASS_MEASUREMENT,
                entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
            ),
            cv.Optional(CONF_ONLINE_DEVICES): sensor.sensor_schema(
                icon=ICON_COUNTER,
                accuracy_decimals=0,
                state_class=STATE_CLASS_MEASUREMENT,
                entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
            ),
            cv.Optional(CONF_UNCONFIGURED_DEVICES): sensor.sensor_schema(
                icon="mdi:lightbulb-question-outline",
                accuracy_decimals=0,
                state_class=STATE_CLASS_MEASUREMENT,
                entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
            ),
        }
    )
    .extend(esp32_ble_tracker.ESP_BLE_DEVICE_SCHEMA)
    .extend(cv.COMPONENT_SCHEMA),
    validate_connections,
    cv.require_esphome_version(2026, 10, 1),
)


def _final_validate(config: ConfigType) -> None:
    # Sub-devices can only be created by the core, so add ours to esphome -> devices
    full_config = fv.full_config.get()
    core_devices = full_config[CONF_ESPHOME].setdefault(CONF_DEVICES, [])
    # Without the API (MQTT only) sub-devices are not used, so each entity needs a name of its own
    name_entities = CONF_API not in full_config
    for entry in config[CONF_DEVICES] + config[CONF_GROUPS]:
        if name_entities:
            entry[CONF_NAME] = entry[CONF_DEVICE_NAME]
            for key in _DEVICE_SENSORS:
                if (sensor_config := entry.get(key)) is not None:
                    sensor_config[CONF_NAME] = (
                        f"{entry[CONF_DEVICE_NAME]} {sensor_config[CONF_NAME]}"
                    )
        device = {
            CONF_ID: entry[CONF_DEVICE_ID],
            CONF_NAME: entry[CONF_DEVICE_NAME],
            CONF_RELATION: DEVICE_RELATION_VIA,
        }
        if (area_id := entry.get(CONF_AREA_ID)) is not None:
            device[CONF_AREA_ID] = area_id
        core_devices.append(device)


FINAL_VALIDATE_SCHEMA = _final_validate


async def _register_entity(var: cg.MockObj, dest: int, entry: ConfigType) -> None:
    if entry[CONF_TYPE] == "PLUG":
        entity = await switch.new_switch(entry, var, dest)
        sensors = sensor.sub_sensors(entry)
        await sensors(CONF_POWER, entity.set_power_sensor)
        await sensors(CONF_VOLTAGE, entity.set_voltage_sensor)
    else:
        if entry[CONF_TYPE] == "RGB":
            # The mesh effects are added in setup_state() instead of through `effects:`;
            # since ESPHome 2026.12 add_effects() only exists with this define (esphome#23230)
            cg.add_define("USE_LIGHT_EFFECTS")
        entity = await light.new_light(entry, var, dest, DEVICE_TYPES[entry[CONF_TYPE]])
    if (online_config := entry.get(CONF_ONLINE)) is not None:
        online = await binary_sensor.new_binary_sensor(online_config)
        cg.add(entity.set_online_sensor(online))
    cg.add(var.register_entity(entity))


def _git(*args: str) -> str:
    return subprocess.run(
        ["git", *args],
        cwd=Path(__file__).parent,
        capture_output=True,
        text=True,
        check=True,
        timeout=5,
    ).stdout.strip()


def _component_version() -> str:
    """Return the git version this component is built from, such as
    "2026.11.0-7-gad34679-dirty (main)", or "unknown" outside a git checkout."""
    try:
        version = _git("describe", "--tags", "--always", "--dirty")
        branch = _git("rev-parse", "--abbrev-ref", "HEAD")
    except (OSError, subprocess.SubprocessError):
        return "unknown"
    if branch and branch != "HEAD":
        return f"{version} ({branch})"
    return version


async def to_code(config: ConfigType) -> None:
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    cg.add(var.set_version(_component_version()))

    await esp32_ble_tracker.register_ble_device(var, config)

    cg.add(var.set_mesh_name(config[CONF_MESH_NAME]))
    cg.add(var.set_mesh_password(config[CONF_MESH_PASSWORD]))
    cg.add(var.set_pairing_timeout(config[CONF_PAIRING_TIMEOUT]))
    cg.add(var.set_command_max_age(config[CONF_COMMAND_MAX_AGE]))

    for mesh_id in config[CONF_ALLOWED_MESH_IDS]:
        cg.add(var.add_allowed_mesh_id(mesh_id))

    for mac_address in config[CONF_ALLOWED_ADDRESSES]:
        cg.add(var.add_allowed_mac_address(mac_address.as_hex))

    if address_prefix := config.get(CONF_ADDRESS_PREFIX):
        cg.add(var.set_address_prefix(address_prefix))

    if (min_rssi := config.get(CONF_MIN_RSSI)) is not None:
        cg.add(var.set_min_rssi(min_rssi))

    for entry in config[CONF_DEVICES]:
        await _register_entity(var, entry[CONF_MESH_ID], entry)
    for entry in config[CONF_GROUPS]:
        await _register_entity(var, entry[CONF_GROUP_ID] + GROUP_DEST_OFFSET, entry)

    sensors = sensor.sub_sensors(config)
    await sensors(CONF_ACTIVE_CONNECTIONS, var.set_active_connections_sensor)
    await sensors(CONF_ONLINE_DEVICES, var.set_online_devices_sensor)
    await sensors(CONF_UNCONFIGURED_DEVICES, var.set_unconfigured_devices_sensor)
    text_sensors = text_sensor.sub_text_sensors(config)
    await text_sensors(CONF_LAST_UNCONFIGURED_DEVICE, var.set_last_unconfigured_sensor)

    for connection_conf in config[CONF_CONNECTIONS]:
        connection_var = cg.new_Pvariable(connection_conf[CONF_ID])
        await cg.register_component(connection_var, connection_conf)
        cg.add(var.register_connection(connection_var))
        await esp32_ble_tracker.register_client(connection_var, connection_conf)
