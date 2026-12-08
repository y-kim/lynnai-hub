"""Boiler heating setpoint, the room low-temperature warning limit, the per-room reservation length and the hub's
freeze protection temperatures and outdoor condition."""

from __future__ import annotations

from homeassistant.components.number import NumberDeviceClass, NumberEntity, NumberMode, RestoreNumber
from homeassistant.const import EntityCategory, UnitOfTemperature, UnitOfTime
from homeassistant.core import HomeAssistant
from homeassistant.helpers.entity_platform import AddEntitiesCallback

from . import LynnaiConfigEntry, protocol as p
from .hub import COLD_DEFAULT, COLD_OUTDOOR_ANY
from .entity import BoilerEntity, FreezeEntity, ZoneEntity, setup_dynamic


async def async_setup_entry(hass: HomeAssistant, entry: LynnaiConfigEntry, async_add_entities: AddEntitiesCallback) -> None:
    hub = entry.runtime_data

    def make():
        out = [HeatSetpoint(hass, hub, entry.entry_id, mac) for mac in hub.boilers]
        out += [ColdLimit(hass, hub, entry.entry_id, mac) for mac in hub.boilers if hub.zones_of_boiler(mac)]
        out += [ColdOutdoor(hass, hub, entry.entry_id, mac) for mac in hub.boilers if hub.zones_of_boiler(mac)]
        out += [ReservationHours(hass, hub, entry.entry_id, mac, z) for mac, zones in hub.zones.items() for z in zones]
        if hub.freeze is not None:
            out += [FreezeTemperature(hub, entry.entry_id, key) for key in ("freeze_act", "freeze_protect", "freeze_outdoor")]
        return out

    entry.async_on_unload(setup_dynamic(hass, entry.entry_id, async_add_entities, make))


class HeatSetpoint(BoilerEntity, NumberEntity):
    """Heating water temperature (floor mode, 40-85 or as the boiler model allows) or room temperature (room mode, 5-40)."""

    _attr_device_class = NumberDeviceClass.TEMPERATURE
    _attr_native_unit_of_measurement = UnitOfTemperature.CELSIUS
    _attr_native_step = 1
    _attr_mode = NumberMode.BOX

    def __init__(self, hass: HomeAssistant, hub, entry_id: str, mac: str) -> None:
        super().__init__(hass, hub, entry_id, mac, "heat_setpoint")
        if hub.boiler_water_mode(mac):       # with room thermostats the boiler only heats the water (same id, other name)
            self._attr_translation_key = "heating_water_setpoint"

    def _allowed(self) -> list[float]:
        state = self.state_or_none
        if state and state.heat_mode == p.HEAT_MODE_ROOM:
            return p.ROOM_TEMPS
        return self.hub.boiler_tables(self.mac).heat or p.ONDOL_TEMPS     # by model: 40-85, 35-85 or the 13-step table

    @property
    def native_min_value(self) -> float:
        return self._allowed()[0]

    @property
    def native_max_value(self) -> float:
        return self._allowed()[-1]

    @property
    def native_value(self) -> float | None:
        state = self.state_or_none
        return state.heat_setpoint if state else None

    async def async_set_native_value(self, value: float) -> None:
        await self.hub.set_boiler_heat_setpoint(self.mac, value)


class ColdLimit(BoilerEntity, RestoreNumber):
    """Room low-temperature warning limit for this boiler's rooms (see binary_sensor RoomsCold). Kept by Home
    Assistant across restarts; the hub does not know it."""

    _attr_device_class = NumberDeviceClass.TEMPERATURE
    _attr_native_unit_of_measurement = UnitOfTemperature.CELSIUS
    _attr_native_min_value = 0
    _attr_native_max_value = 25
    _attr_native_step = 1
    _attr_mode = NumberMode.BOX
    _attr_entity_category = EntityCategory.CONFIG

    def __init__(self, hass: HomeAssistant, hub, entry_id: str, mac: str) -> None:
        super().__init__(hass, hub, entry_id, mac, "cold_limit")

    async def async_added_to_hass(self) -> None:
        await super().async_added_to_hass()
        last = await self.async_get_last_number_data()
        if last is not None and last.native_value is not None:
            self.hub.cold_limit[self.mac] = last.native_value

    @property
    def available(self) -> bool:
        return True                     # a setting: changeable while the boiler is offline too

    @property
    def native_value(self) -> float:
        return self.hub.cold_limit.get(self.mac, COLD_DEFAULT)

    async def async_set_native_value(self, value: float) -> None:
        self.hub.set_cold_limit(self.mac, value)


class ColdOutdoor(BoilerEntity, RestoreNumber):
    """Outdoor condition of the low-temperature warning: warn only while the outdoor temperature (from the hub's
    weather, located on its freeze-protection card) is at or below this. 30 °C = whatever the weather. Kept by Home
    Assistant across restarts; the hub does not know it."""

    _attr_device_class = NumberDeviceClass.TEMPERATURE
    _attr_native_unit_of_measurement = UnitOfTemperature.CELSIUS
    _attr_native_min_value = -30
    _attr_native_max_value = COLD_OUTDOOR_ANY
    _attr_native_step = 1
    _attr_mode = NumberMode.BOX
    _attr_entity_category = EntityCategory.CONFIG

    def __init__(self, hass: HomeAssistant, hub, entry_id: str, mac: str) -> None:
        super().__init__(hass, hub, entry_id, mac, "cold_outdoor")

    async def async_added_to_hass(self) -> None:
        await super().async_added_to_hass()
        last = await self.async_get_last_number_data()
        if last is not None and last.native_value is not None:
            self.hub.cold_outdoor[self.mac] = last.native_value

    @property
    def available(self) -> bool:
        return True

    @property
    def native_value(self) -> float:
        return self.hub.cold_outdoor.get(self.mac, COLD_OUTDOOR_ANY)

    async def async_set_native_value(self, value: float) -> None:
        self.hub.set_cold_outdoor(self.mac, value)


class ReservationHours(ZoneEntity, NumberEntity):
    """Length of the room's reservation. While the reservation runs, changing it restarts it with the new length;
    while it is off the value is only remembered and used when the reservation is switched on."""

    _attr_native_min_value = 1
    _attr_native_max_value = 24
    _attr_native_step = 1
    _attr_native_unit_of_measurement = UnitOfTime.HOURS
    _attr_mode = NumberMode.SLIDER

    def __init__(self, hass: HomeAssistant, hub, entry_id: str, mac: str, zone_id: str) -> None:
        super().__init__(hass, hub, entry_id, mac, zone_id, "reservation_hours")

    @property
    def native_value(self) -> float | None:
        if self.zone is None:
            return None
        return self.hub.zone_reserve_hours(self.mac, self.zone_id)

    async def async_set_native_value(self, value: float) -> None:
        await self.hub.set_zone_reserve_hours(self.mac, self.zone_id, int(value))


class FreezeTemperature(FreezeEntity, NumberEntity):
    """Freeze protection settings kept by the hub: `freeze_act` protects a room at or below it (1-15 °C),
    `freeze_protect` heats it to that (5-25 °C, at least act + 2), `freeze_outdoor` = the outdoor condition (protect
    only while outdoor is at or below it, -30..30 °C, 30 = regardless of outdoor). Shown as the hub reports them."""

    _attr_device_class = NumberDeviceClass.TEMPERATURE
    _attr_native_unit_of_measurement = UnitOfTemperature.CELSIUS
    _attr_native_step = 1
    _attr_mode = NumberMode.BOX
    _RANGES = {"freeze_act": p.FREEZE_ACT_RANGE, "freeze_protect": p.FREEZE_PROTECT_RANGE,
               "freeze_outdoor": p.FREEZE_OUTDOOR_RANGE}

    def __init__(self, hub, entry_id: str, key: str) -> None:
        super().__init__(hub, entry_id, key)
        self._key = key
        self._attr_native_min_value, self._attr_native_max_value = self._RANGES[key]

    @property
    def native_value(self) -> float | None:
        f = self.hub.freeze
        if f is None:
            return None
        return {"freeze_act": f.act_c, "freeze_protect": f.protect_c, "freeze_outdoor": f.outdoor_c}[self._key]

    async def async_set_native_value(self, value: float) -> None:
        await {"freeze_act": self.hub.set_freeze_act, "freeze_protect": self.hub.set_freeze_protect,
               "freeze_outdoor": self.hub.set_freeze_outdoor}[self._key](value)
