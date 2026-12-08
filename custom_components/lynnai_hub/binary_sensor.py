"""Burner state of a boiler, rooms heating and rooms too cold, a gas meter that gives no pulses while the boiler burns, and whether the hub is connected."""

from __future__ import annotations

from homeassistant.components.binary_sensor import BinarySensorDeviceClass, BinarySensorEntity
from homeassistant.const import EntityCategory
from homeassistant.core import HomeAssistant
from homeassistant.helpers.device_registry import DeviceInfo
from homeassistant.helpers.entity_platform import AddEntitiesCallback

from . import LynnaiConfigEntry
from . import protocol as p
from .const import DOMAIN
from .entity import BoilerEntity, HubEntity, HubModeEntity, LynnaiEntity, PluginEntity, setup_dynamic, zone_name

BURNERS = {"heat_burning": "heat_burning", "hot_water_burning": "hot_water_burning"}


async def async_setup_entry(hass: HomeAssistant, entry: LynnaiConfigEntry, async_add_entities: AddEntitiesCallback) -> None:
    hub = entry.runtime_data
    async_add_entities([HubConnected(hub, entry.entry_id)])
    entry.async_on_unload(
        setup_dynamic(
            hass,
            entry.entry_id,
            async_add_entities,
            lambda: [Burner(hass, hub, entry.entry_id, mac, key) for mac in hub.boilers for key in BURNERS]
            + [cls(hass, hub, entry.entry_id, mac) for mac in hub.boilers if hub.zones_of_boiler(mac) for cls in (RoomsHeating, RoomsCold)]
            + ([CloudFallback(hub, entry.entry_id)] if hub.mode is not None else [])
            + ([GasNoPulse(hass, hub, entry.entry_id)] if hub.gas is not None else [])
            + ([FreezeGuard(hub, entry.entry_id)] if hub.freeze is not None else []),
        )
    )


class Burner(BoilerEntity, BinarySensorEntity):
    _attr_device_class = BinarySensorDeviceClass.RUNNING

    def __init__(self, hass: HomeAssistant, hub, entry_id: str, mac: str, key: str) -> None:
        super().__init__(hass, hub, entry_id, mac, key)
        self._field = BURNERS[key]

    @property
    def is_on(self) -> bool | None:
        state = self.state_or_none
        return getattr(state, self._field) if state else None


class _RoomList(BoilerEntity, BinarySensorEntity):
    """On while the list of rooms is not empty; the room names are in the `rooms` attribute."""

    def _rooms(self) -> list[tuple[str, str]]:
        raise NotImplementedError

    @property
    def is_on(self) -> bool:
        return bool(self._rooms())

    @property
    def extra_state_attributes(self) -> dict[str, list[str]]:
        return {"rooms": [zone_name(self.hass, zone_id, self.hub.labels.get(tmac)) for tmac, zone_id in self._rooms()]}


class RoomsHeating(_RoomList):
    """On while at least one room heats to a temperature (not away, reserved or in time mode) — the rooms, not the
    boiler's heating switch. For an automation that warns when everyone left while a room still heats."""

    _attr_icon = "mdi:radiator"

    def __init__(self, hass: HomeAssistant, hub, entry_id: str, mac: str) -> None:
        super().__init__(hass, hub, entry_id, mac, "rooms_heating")

    def _rooms(self) -> list[tuple[str, str]]:
        return self.hub.heating_rooms(self.mac)


class RoomsCold(_RoomList):
    """On while a room is at or below the low-temperature limit (number entity, 10 °C by default) and is neither
    away nor in time mode. Off again 1 °C above the limit."""

    _attr_device_class = BinarySensorDeviceClass.COLD

    def __init__(self, hass: HomeAssistant, hub, entry_id: str, mac: str) -> None:
        super().__init__(hass, hub, entry_id, mac, "rooms_cold")

    def _rooms(self) -> list[tuple[str, str]]:
        return self.hub.cold_rooms(self.mac)


class HubConnected(LynnaiEntity, BinarySensorEntity):
    _attr_device_class = BinarySensorDeviceClass.CONNECTIVITY
    _attr_entity_category = EntityCategory.DIAGNOSTIC

    def __init__(self, hub, entry_id: str) -> None:
        super().__init__(hub, entry_id, "hub", "connected")
        self._attr_device_info = DeviceInfo(identifiers={(DOMAIN, hub.hub_id)})

    @property
    def is_on(self) -> bool:
        return self.hub.connected

    @property
    def extra_state_attributes(self) -> dict[str, str] | None:
        return {"problem": self.hub.problem} if self.hub.problem and not self.hub.connected else None


class CloudFallback(HubModeEntity, BinarySensorEntity):
    """On while the hub is set to proxy but cannot reach the Rinnai server and serves the devices itself."""

    _attr_device_class = BinarySensorDeviceClass.PROBLEM
    _attr_entity_category = EntityCategory.DIAGNOSTIC

    def __init__(self, hub, entry_id: str) -> None:
        super().__init__(hub, entry_id, "cloud_fallback")

    @property
    def is_on(self) -> bool | None:
        return self.hub.mode.fallback if self.hub.mode else None


class GasNoPulse(PluginEntity, BinarySensorEntity):
    """On when the boiler has burned for a while (10 minutes of burning) but the gas meter gave no pulse: the reed switch,
    its wire or the magnet needs a look. Off again with the next pulse."""

    _attr_device_class = BinarySensorDeviceClass.PROBLEM

    def __init__(self, hass: HomeAssistant, hub, entry_id: str) -> None:
        super().__init__(hass, hub, entry_id, "gas", p.PLUGIN_GAS, "gas_no_pulse")

    @property
    def is_on(self) -> bool:
        return self.hub.plugins.gas_no_pulse()


class FreezeGuard(HubEntity, BinarySensorEntity):
    """On while the hub is heating a room to keep it from freezing (turned on on the hub's admin page). The rooms are
    in `rooms`; `enabled` / `freezing` tell whether it is on and whether the outdoor condition holds (protection
    possible — outdoor at or below the hub's outdoor condition, or always when that is 30)."""

    _attr_device_class = BinarySensorDeviceClass.RUNNING
    _attr_icon = "mdi:snowflake-thermometer"

    def __init__(self, hub, entry_id: str) -> None:
        super().__init__(hub, entry_id, "freeze_guard")

    @property
    def available(self) -> bool:
        return self.hub.connected and self.hub.freeze is not None

    @property
    def is_on(self) -> bool:
        return bool(self.hub.freeze_rooms())

    @property
    def extra_state_attributes(self) -> dict:
        f = self.hub.freeze
        return {
            "enabled": f.enabled, "freezing": f.freezing, "act_temperature": f.act_c, "protect_temperature": f.protect_c,
            "rooms": [zone_name(self.hass, zone_id, self.hub.labels.get(mac)) for mac, zone_id in self.hub.freeze_rooms()],
        } if f else {}
