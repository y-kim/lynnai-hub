"""State of one LYNNAI hub and the commands that change it (no Home Assistant imports here)."""

from __future__ import annotations

from collections.abc import Callable
from datetime import datetime
import logging
import time

from homeassistant.exceptions import HomeAssistantError, ServiceValidationError
from homeassistant.util import dt as dt_util

from . import protocol as p
from .client import HubClient, HubError
from .const import DOMAIN

# Most boilers/thermostats one hub can report (the firmware's tables are smaller). Anything beyond is ignored, so a
# misbehaving peer cannot make thousands of devices and entities.
MAX_DEVICES = 16

_LOGGER = logging.getLogger(__name__)

STANDALONE = "000000"       # a thermostat the user marked as having no boiler on the hub


COLD_DEFAULT = 10           # °C: room low-temperature warning, same default as the SmartThings driver's boiler setting
COLD_HYSTERESIS = 1         # the warning ends only 1 °C above the limit, so it does not flap at the edge
COLD_OUTDOOR_ANY = 30       # °C: outdoor condition for the warning; this value (the default) means 'whatever the weather'


class LynnaiHub:
    """Decoded state of everything behind one hub, kept current from the hub's messages."""

    def __init__(self, hub_id: str) -> None:
        self.hub_id = hub_id
        self.device_id: str | None = None      # device registry id of the hub device (parent of the others)
        self.client: HubClient | None = None
        self.connected = False
        self.problem: str | None = None
        self.boilers: dict[str, p.BoilerState] = {}
        self.zones: dict[str, dict[str, p.ZoneState]] = {}      # thermostat mac -> zone id -> state
        self.zone_gone: dict[tuple[str, str], float] = {}       # (mac, zone) -> when it went uninstalled (monotonic); entity removed after entity.ZONE_GONE_S
        self.pairs: dict[str, str] = {}
        self.links: set[tuple[int, str]] | None = None          # None until the hub told us
        self.models: dict[tuple[int, str], str] = {}            # (kind, mac) -> model code ("23"), from hub v0.8
        self.labels: dict[str, str] = {}                        # thermostat mac -> hub/floor label ("1층"), from hub v0.9
        self.room: p.RoomSensorState | None = None
        self.freeze: p.FreezeState | None = None                # freeze protection run by the hub (hub v1.4)
        self.water: p.WaterState | None = None                  # heating water supply/return (hub plugin "water")
        self.outdoor_seen = False                               # the water plugin sent an outdoor probe value (hub v1.4)
        self.gas: p.GasState | None = None
        self.bill: p.BillState | None = None                    # this billing period's gas and estimated bill (hub v1.0)
        self.plugins = p.PluginState()
        self.plugins_seen = False                               # a plugin notice arrived (older firmware never sends one)
        self.gas_reset: datetime | None = None                  # the meter reading was set (jump that is not gas use)
        self.bill_reset: datetime | None = None                 # a new billing period (or basis) started
        self.chip_temp: float | None = None                     # the hub's own temperature, when it sends one
        self.mode: p.HubMode | None = None                      # None until the hub told us (older firmware never does)
        self.preheat_off: int | None = None                     # preheat auto-off minutes (0 = never), one for the hub
        self.preheat_left: int | None = None                    # 0 preheat off, 1-60 minutes left, 255 on without limit
        self.boiler_mode = p.BOILER_MODE_UNSET                  # set on the hub: heating water / floor-room / not set
        self.reserve_hours: dict[tuple[str, str], int] = {}     # reservation length picked while the reservation was off
        self.time_minutes: dict[tuple[str, str], int] = {}      # time-mode minutes picked while the room was not in time mode
        self.cold_limit: dict[str, float] = {}                  # boiler mac -> low-temperature warning limit (°C, number entity)
        self._cold: set[tuple[str, str]] = set()                # (thermostat mac, zone) rooms in low-temperature warning
        self.cold_outdoor: dict[str, float] = {}                # boiler mac -> warn only when outdoor ≤ this (°C)
        self._cold_gate: dict[str, bool] = {}                   # boiler mac -> outdoor condition met last time
        self._on_update: Callable[[], None] = lambda: None
        self._on_new: Callable[[], None] = lambda: None

    def set_callbacks(self, on_update: Callable[[], None], on_new: Callable[[], None]) -> None:
        self._on_update, self._on_new = on_update, on_new

    # ---- messages from the hub ----

    def handle_connection(self, connected: bool, problem: str | None) -> None:
        changed = connected != self.connected or problem != self.problem
        self.connected, self.problem = connected, problem
        if not connected:
            self.links = None       # availability comes back with the next links message
        if changed:
            self._on_update()

    def handle_message(self, cmd: int, payload: bytes) -> None:
        new = False
        if cmd == p.CMD_STATE and len(payload) >= 4:
            kind, mac, blob = payload[0], payload[1:4].hex(), payload[4:]
            if mac not in self.boilers and mac not in self.zones and len(self.boilers) + len(self.zones) >= MAX_DEVICES:
                _LOGGER.warning("Hub %s reports more than %d devices; ignoring %s", self.hub_id, MAX_DEVICES, mac)
                return
            if kind == p.KIND_BOILER:
                state = p.decode_boiler(blob)
                if state is None:
                    return
                old = self.boilers.get(mac)
                new = old is None or old.heat_mode != state.heat_mode   # room mode brings floor/room control back
                self.boilers[mac] = state
            elif kind == p.KIND_THERMOSTAT:
                zones = p.decode_zones(blob)
                known = self.zones.get(mac, {})
                new = any(z not in known for z in zones)
                # A room keeps its installed bit (0x01) until it is really removed, so a dropped room means it was
                # removed, not a missed report: drop it at once (its entity goes unavailable) and note the time so the
                # entity is removed after 10 minutes. A room that comes back clears the note.
                now = time.monotonic()
                for z in p.ZONE_SLOTS:      # all slots: a room removed while Home Assistant was off is noted too
                    if z not in zones:
                        self.zone_gone.setdefault((mac, z), now)
                for z in zones:
                    self.zone_gone.pop((mac, z), None)
                self.zones[mac] = zones
            else:
                return
        elif cmd == p.CMD_LINKS:
            self.links = p.decode_links(payload)
        elif cmd == p.CMD_MODELS:
            models = {**self.models, **p.decode_models(payload)}
            if models == self.models:
                return
            self.models = models
        elif cmd == p.CMD_LABELS:
            labels = {**self.labels, **p.decode_labels(payload)}
            if labels == self.labels:
                return
            self.labels = labels
        elif cmd == p.CMD_ROOM:
            room = p.decode_room(payload)
            if room is None:
                return
            old = self.room
            # Pressure (hub v1.4+, from whichever sensor the hub assigns) keeps its last value when one reading is
            # missing, like a water probe that does not answer.
            if old:
                room = p.RoomSensorState(room.temperature, room.humidity,
                                         room.pressure if room.pressure is not None else old.pressure)
            # a reading that appears later (sensor swapped or assigned on the hub) needs its entity too
            new = old is None or any(getattr(old, k) is None and getattr(room, k) is not None
                                     for k in ("humidity", "pressure"))
            self.room = room
        elif cmd == p.CMD_WATER:
            water = p.decode_water(payload)
            if water is None:
                return
            old = self.water
            # A probe that does not answer this time keeps its last value (the hub sends 0x7FFF for it). With a single
            # probe installed (the hub's "order" setting says supply or return) the other side simply never comes.
            # The outdoor probe (hub v1.4+) is not kept: its entity goes unavailable while the hub has no value for it.
            if old:
                water = p.WaterState(water.supply if water.supply is not None else old.supply,
                                     water.ret if water.ret is not None else old.ret, water.outdoor)
            # a side seen for the first time (a second probe added, an outdoor probe assigned) needs its entities
            new = (old is None or (old.supply is None) != (water.supply is None) or (old.ret is None) != (water.ret is None)
                   or (water.outdoor is not None and not self.outdoor_seen))
            self.outdoor_seen = self.outdoor_seen or water.outdoor is not None
            self.water = water
        elif cmd == p.CMD_GAS:
            new = self.gas is None
            gas = p.decode_gas(payload)
            if gas and self.gas and gas.meter_m3 is not None:
                # Setting the meter reading on the hub jumps the total without gas flowing: start a new cycle so the
                # energy dashboard does not count the jump (more than one pulse off from what the pulses explain).
                used = (gas.pulses - self.gas.pulses) * gas.step_l / 1000
                if abs((gas.total_m3 - self.gas.total_m3) - used) > gas.step_l / 1000 + 0.005:
                    self.gas_reset = dt_util.utcnow()
            self.gas = gas or self.gas
        elif cmd == p.CMD_FREEZE:
            freeze = p.decode_freeze(payload)
            if freeze is None or freeze == self.freeze:
                return
            new = self.freeze is None
            self.freeze = freeze
        elif cmd == p.CMD_BILL:
            bill = p.decode_bill(payload)
            if bill == self.bill:
                return
            new = self.bill is None
            if bill and self.bill and (bill.basis != self.bill.basis or (bill.m3 or 0) < (self.bill.m3 or 0)):
                self.bill_reset = dt_util.utcnow()      # new billing period (or counted differently): a new total
            self.bill = bill
        elif cmd == p.CMD_PLUGINS:
            self.plugins = p.decode_plugins(payload)
            self.plugins_seen = True
        elif cmd == p.CMD_PAIRS:
            self.pairs = p.decode_pairs(payload)
        elif cmd == p.CMD_MODE:
            new = self.mode is None
            self.mode = p.decode_mode(payload) or self.mode
        elif cmd == p.CMD_BOILCFG:
            minutes = p.decode_boilcfg(payload)
            if minutes is None:
                return
            mode = p.decode_boiler_mode(payload)
            new = self.preheat_off is None or mode != self.boiler_mode
            self.preheat_off = minutes
            self.preheat_left = p.decode_preheat_left(payload)
            self.boiler_mode = mode
        elif cmd == p.CMD_ALIVE:
            temp = p.decode_alive(payload)
            if temp is None or temp == self.chip_temp:
                return              # nothing to show (older firmware, turned off on the hub, or unchanged)
            new = self.chip_temp is None
            self.chip_temp = temp
        elif cmd == p.CMD_FORGET and len(payload) >= 4:
            kind, mac = payload[0], payload[1:4].hex()
            if kind == p.KIND_BOILER:
                self.boilers.pop(mac, None)
            elif kind == p.KIND_THERMOSTAT:
                self.zones.pop(mac, None)
        else:
            return                  # expose, tariff: nothing to show
        if new:
            self._on_new()
        self._on_update()

    # ---- what is reachable ----

    def device_online(self, kind: int, mac: str) -> bool:
        if not self.connected:
            return False
        return self.links is None or (kind, mac) in self.links

    def boiler_of(self, thermostat_mac: str) -> str | None:
        """The boiler a thermostat belongs to: the one set on the hub, else the only boiler there is."""
        paired = self.pairs.get(thermostat_mac)
        if paired:
            return paired if paired in self.boilers else None
        return next(iter(self.boilers)) if len(self.boilers) == 1 else None

    def zones_of_boiler(self, boiler_mac: str) -> list[tuple[str, str]]:
        return [
            (tmac, zone_id)
            for tmac, zones in self.zones.items()
            if self.boiler_of(tmac) == boiler_mac and self.device_online(p.KIND_THERMOSTAT, tmac)
            for zone_id in zones
        ]

    def boiler_water_mode(self, boiler_mac: str) -> bool:
        """A boiler with room thermostats only heats the water: the rooms regulate themselves, so floor/room control
        (b4) does nothing there. A boiler that says it runs in room mode is never in this mode; otherwise the mode set
        on the hub decides (with only the boiler's Wi-Fi module the hub cannot see wired room thermostats), and when
        none is set, every thermostat the hub knows of counts (also one that is briefly offline)."""
        state = self.boilers.get(boiler_mac)
        if state and state.heat_mode == p.HEAT_MODE_ROOM:
            return False
        if self.boiler_mode != p.BOILER_MODE_UNSET:
            return self.boiler_mode == p.BOILER_MODE_WATER
        thermostats = set(self.zones) | {mac for kind, mac in (self.links or ()) if kind == p.KIND_THERMOSTAT}
        return any(self.boiler_of(t) == boiler_mac for t in thermostats)

    def boiler_away(self, boiler_mac: str) -> bool:
        """A boiler counts as 'away' when every room that is switched on is away (rooms that are off do not count)."""
        rooms = [self.zones[t][z] for t, z in self.zones_of_boiler(boiler_mac)]
        rooms = [zone for zone in rooms if zone.on or zone.away]
        return bool(rooms) and all(zone.away for zone in rooms)

    def _boiler_heats(self, boiler_mac: str) -> bool:
        boiler = self.boilers.get(boiler_mac)
        return boiler is None or (boiler.power and boiler.heat)

    def heating_rooms(self, boiler_mac: str) -> list[tuple[str, str]]:
        """Rooms that heat to a temperature now: switched on and not away, reserved or in time mode (what the room
        shows as heating). This is about the rooms, not the boiler's own heating switch; it is meant for an automation
        such as 'everyone left while a room still heats'."""
        heats = self._boiler_heats(boiler_mac)
        return [
            (tmac, zone_id)
            for tmac, zone_id in self.zones_of_boiler(boiler_mac)
            if heats and (zone := self.zones[tmac][zone_id]).on and not (zone.away or zone.reserved or zone.time_mode)
        ]

    def cold_rooms(self, boiler_mac: str) -> list[tuple[str, str]]:
        """Rooms at or below the low-temperature limit that are neither away nor in time mode (both keep a room from
        freezing). A room leaves the warning 1 °C above the limit or when it is set to away or time mode.
        With an outdoor condition the warning is given only while the outdoor temperature the hub reports is at or
        below it (it ends 1 °C above); with the outdoor temperature unknown the condition is ignored."""
        limit = self.cold_limit.get(boiler_mac, COLD_DEFAULT)
        gate = self.cold_outdoor_met(boiler_mac)
        heats = self._boiler_heats(boiler_mac)
        out = []
        for key in self.zones_of_boiler(boiler_mac):
            zone = self.zones[key[0]][key[1]]
            if not gate or zone.away or (heats and zone.on and zone.time_mode):
                self._cold.discard(key)
            elif zone.current <= limit:
                self._cold.add(key)
            elif zone.current >= limit + COLD_HYSTERESIS:
                self._cold.discard(key)
            if key in self._cold:
                out.append(key)
        return out

    def freeze_rooms(self) -> list[tuple[str, str]]:
        """(thermostat mac, zone id) of the rooms the hub is protecting from frost now."""
        by_a0 = {slot.number: zone_id for zone_id, slot in p.ZONE_SLOTS.items()}
        return [(mac, by_a0[a0]) for mac, a0 in (self.freeze.rooms if self.freeze else []) if a0 in by_a0]

    def set_cold_limit(self, boiler_mac: str, value: float) -> None:
        self.cold_limit[boiler_mac] = value
        self._on_update()

    def cold_outdoor_met(self, boiler_mac: str) -> bool:
        """Whether the outdoor condition of the low-temperature warning holds (same rule as the SmartThings driver)."""
        lim = self.cold_outdoor.get(boiler_mac, COLD_OUTDOOR_ANY)
        # the lower of the known ones (now / in 1 h): an outdoor probe without weather gives 'now' only
        outdoor = self.freeze.outdoor_low if self.freeze else None
        met = (outdoor is None or lim >= COLD_OUTDOOR_ANY or outdoor <= lim
               or (self._cold_gate.get(boiler_mac, False) and outdoor < lim + COLD_HYSTERESIS))
        self._cold_gate[boiler_mac] = met
        return met

    def set_cold_outdoor(self, boiler_mac: str, value: float) -> None:
        self.cold_outdoor[boiler_mac] = value
        self._on_update()

    # ---- commands ----

    async def _send(self, requests: list[str]) -> None:
        if not self.client:
            raise RuntimeError("hub client not started")
        try:
            for text in requests:
                await self.client.send_text(text)
        except HubError as err:              # shown to the user as a plain message, not "unknown error"
            raise HomeAssistantError(f"LYNNAI hub: {err}") from err

    async def refresh(self) -> None:
        await self._send(["refresh"])

    async def set_hub_mode(self, mode: str) -> None:
        await self._send([p.hub_mode_cmd(mode)])

    async def set_auto_fallback(self, on: bool) -> None:
        await self._send([p.hub_fallback_cmd(on)])

    async def set_preheat_off(self, minutes: int) -> None:
        await self._send([p.hub_preheat_off_cmd(minutes)])

    async def set_freeze_enabled(self, on: bool) -> None:
        await self._send([p.hub_freeze_enable_cmd(on)])

    async def set_freeze_act(self, celsius: float) -> None:
        """Protect a room at or below this. Checked here against the hub's protect temperature as well, so a value the
        hub would reject gives a message instead of silently snapping back."""
        c = int(round(celsius))
        lo, hi = p.FREEZE_ACT_RANGE
        protect = self.freeze.protect_c if self.freeze else None
        if not lo <= c <= hi or (protect is not None and protect < c + p.FREEZE_GAP):
            raise ServiceValidationError(
                translation_domain=DOMAIN, translation_key="freeze_act",
                translation_placeholders={"min": str(lo), "max": str(min(hi, protect - p.FREEZE_GAP) if protect is not None else hi)})
        await self._send([p.hub_freeze_act_cmd(c)])

    async def set_freeze_protect(self, celsius: float) -> None:
        """Heat a protected room to this (at least the act temperature + 2)."""
        c = int(round(celsius))
        lo, hi = p.FREEZE_PROTECT_RANGE
        act = self.freeze.act_c if self.freeze else None
        if not lo <= c <= hi or (act is not None and c < act + p.FREEZE_GAP):
            raise ServiceValidationError(
                translation_domain=DOMAIN, translation_key="freeze_protect",
                translation_placeholders={"min": str(max(lo, act + p.FREEZE_GAP) if act is not None else lo), "max": str(hi)})
        await self._send([p.hub_freeze_protect_cmd(c)])

    async def set_freeze_outdoor(self, celsius: float) -> None:
        """Protect only while the outdoor temperature is at or below this (-30..30, 30 = regardless of outdoor)."""
        c = int(round(celsius))
        lo, hi = p.FREEZE_OUTDOOR_RANGE
        if not lo <= c <= hi:
            raise ServiceValidationError(
                translation_domain=DOMAIN, translation_key="freeze_outdoor",
                translation_placeholders={"min": str(lo), "max": str(hi)})
        await self._send([p.hub_freeze_outdoor_cmd(c)])

    async def set_boiler_switch(self, mac: str, name: str, on: bool) -> None:
        _pos, code = p.BOILER_SWITCHES[name]
        await self._send([p.boiler_cmd(mac, code, p.onoff(on))])

    async def set_boiler_heating(self, mac: str, on: bool) -> None:
        """Heating on also takes the attached rooms out of away mode (as the vendor's app shows it)."""
        requests = []
        if on:
            requests += self._away_requests(mac, False)
        requests.append(p.boiler_cmd(mac, "b1", p.onoff(on)))
        await self._send(requests)

    async def set_boiler_away(self, mac: str, on: bool) -> None:
        """Away is a per-room setting on the thermostats; the boiler's own away code does nothing."""
        await self._send(self._away_requests(mac, on))

    def _away_requests(self, boiler_mac: str, on: bool) -> list[str]:
        """Rooms that are off are left alone: 'away' would switch them on, and they would stay on (heating) afterwards."""
        return [
            p.zone_cmd(tmac, zone_id, f"b3={p.onoff(on)}")
            for tmac, zone_id in self.zones_of_boiler(boiler_mac)
            if self.zones[tmac][zone_id].away != on and (self.zones[tmac][zone_id].on or not on)
        ]

    async def set_boiler_heat_mode(self, mac: str, mode: str) -> None:
        await self._send([p.boiler_cmd(mac, "b4", "1" if mode == p.HEAT_MODE_ROOM else "0")])

    def boiler_tables(self, mac: str) -> p.TempTables:
        """Temperature tables of this boiler's model (the measured ones while the hub does not tell the model)."""
        return p.tables_for(self.models.get((p.KIND_BOILER, mac)), p.KIND_BOILER)

    async def set_boiler_heat_setpoint(self, mac: str, value: float) -> None:
        state = self.boilers[mac]
        if state.heat_mode == p.HEAT_MODE_ROOM:
            v = p.snap(value, p.ROOM_TEMPS, state.room_setpoint)
            await self._send([p.boiler_cmd(mac, "d4", f"{int(v):02X}")])
        else:
            v = p.snap(value, self.boiler_tables(mac).heat or p.ONDOL_TEMPS, state.ondol_setpoint)
            await self._send([p.boiler_cmd(mac, "d2", f"{int(v):02X}")])

    async def set_hot_water_setpoint(self, mac: str, value: float) -> None:
        v = p.snap(value, self.boiler_tables(mac).hot_water, self.boilers[mac].hot_water_setpoint)
        await self._send([p.boiler_cmd(mac, "d1", p.hot_water_value(v))])

    async def set_zone_power(self, tmac: str, zone_id: str, on: bool, time_mode: bool = False) -> None:
        """Turning a room on means 'heat this room': wake its boiler and leave away mode first.
        time_mode=True heats it a few minutes every hour (b4=1); plain on goes back to a temperature (b4=0).
        Off is just off."""
        requests = []
        zone = self.zones.get(tmac, {}).get(zone_id)
        if on:
            bmac = self.boiler_of(tmac)
            boiler = self.boilers.get(bmac) if bmac else None
            if boiler and not boiler.power:
                requests.append(p.boiler_cmd(bmac, "80", "1"))
            if boiler and not boiler.heat:
                requests.append(p.boiler_cmd(bmac, "b1", "1"))
            if zone and zone.away:
                requests.append(p.zone_cmd(tmac, zone_id, "b3=0"))
        if not (on and zone and zone.on and (time_mode or zone.time_mode)):   # only switching time <-> temperature
            requests.append(p.zone_cmd(tmac, zone_id, f"b1={p.onoff(on)}"))
        if on and time_mode:
            requests.append(p.zone_cmd(tmac, zone_id, "b4=1"))
            want = self.time_minutes.get((tmac, zone_id))       # minutes picked while it was off: send them now
            if want and zone and p.time_minutes(want) != zone.time_minutes:
                requests.append(p.zone_cmd(tmac, zone_id, f"da={p.time_minutes(want):02x}"))
        elif on and zone and zone.time_mode:
            requests.append(p.zone_cmd(tmac, zone_id, "b4=0"))
        await self._send(requests)

    async def set_zone_target(self, tmac: str, zone_id: str, value: float) -> None:
        v = max(p.ZONE_MIN_TEMP, min(p.ZONE_MAX_TEMP, round(value)))
        await self._send([p.zone_cmd(tmac, zone_id, f"d4={v:02X}")])

    async def set_zone_away(self, tmac: str, zone_id: str, on: bool) -> None:
        await self._send([p.zone_cmd(tmac, zone_id, f"b3={p.onoff(on)}")])

    def zone_time_minutes(self, tmac: str, zone_id: str) -> int:
        """Time-mode minutes to show: the device's while the room heats in time mode, else the one picked last."""
        zone = self.zones.get(tmac, {}).get(zone_id)
        if zone and zone.on and zone.time_mode:
            self.time_minutes.pop((tmac, zone_id), None)
            return p.time_minutes(zone.time_minutes)
        return p.time_minutes(self.time_minutes.get((tmac, zone_id)) or (zone.time_minutes if zone else None))

    async def set_zone_time_minutes(self, tmac: str, zone_id: str, minutes: int) -> None:
        """In time mode the minutes go to the thermostat right away (like the Rinnai app). Otherwise only remember
        them and send them when time mode is switched on (same rule as the reservation length)."""
        if minutes not in p.TIME_MINUTES_CHOICES:
            return
        zone = self.zones.get(tmac, {}).get(zone_id)
        if zone and zone.on and zone.time_mode:
            await self._send([p.zone_cmd(tmac, zone_id, f"da={minutes:02x}")])
        else:
            self.time_minutes[(tmac, zone_id)] = minutes
            self._on_update()

    def zone_reserve_hours(self, tmac: str, zone_id: str) -> int:
        """Reservation length to show and to start with: the device's while it runs, else the one picked last."""
        zone = self.zones.get(tmac, {}).get(zone_id)
        if zone and zone.reserved and 1 <= zone.reserve_hours <= 24:
            self.reserve_hours[(tmac, zone_id)] = zone.reserve_hours
        return self.reserve_hours.get((tmac, zone_id)) or (
            zone.reserve_hours if zone and 1 <= zone.reserve_hours <= 24 else 1)

    async def set_zone_reserve_hours(self, tmac: str, zone_id: str, hours: int) -> None:
        """Changes a running reservation. While it is off only remember the length (no command: touching the slider
        by mistake must not start a reservation and switch the room on)."""
        h = max(1, min(24, int(hours)))
        self.reserve_hours[(tmac, zone_id)] = h
        zone = self.zones.get(tmac, {}).get(zone_id)
        if zone and zone.reserved:
            await self.set_zone_reservation(tmac, zone_id, h)
        else:
            self._on_update()

    async def set_zone_reservation(self, tmac: str, zone_id: str, hours: int | None) -> None:
        """hours = 1..24 starts a reservation of that length; None cancels it."""
        if hours is None:
            await self._send([p.zone_cmd(tmac, zone_id, "96=0")])
        else:
            h = max(1, min(24, int(hours)))
            await self._send([p.zone_cmd(tmac, zone_id, f"96=1,97={h:02x}")])
