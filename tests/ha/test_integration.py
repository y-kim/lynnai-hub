"""The integration inside Home Assistant, talking to the fake hub over a real socket."""

from __future__ import annotations

import asyncio
import struct
from unittest.mock import patch

import pytest
from pytest_homeassistant_custom_component.common import MockConfigEntry

from homeassistant.core import HomeAssistant
from homeassistant.setup import async_setup_component
from homeassistant.util import dt as dt_util

from custom_components.lynnai_hub.const import DOMAIN
from custom_components.lynnai_hub.entity import _VIA_DEVICE_ID

from .conftest import BOILER, F06_OFF, F06_ON, HUB_ID, THERMO, f09

TOKEN = "ab" * 16


@pytest.fixture(autouse=True)
def _sockets(socket_enabled):
    yield


async def _settle(hass: HomeAssistant, done, timeout: float = 5.0) -> None:
    """Wait until `done()` holds (the client and the fake hub run on real sockets)."""
    for _ in range(int(timeout / 0.05)):
        await hass.async_block_till_done()
        if done():
            return
        await asyncio.sleep(0.05)
    raise AssertionError("timed out waiting for the hub's data")


@pytest.fixture
async def entry(hass: HomeAssistant, fake_hub):
    fake_hub.tokens.add(TOKEN)
    fake_hub.seed()
    e = MockConfigEntry(
        domain=DOMAIN, unique_id=HUB_ID, title="LYNNAI Hub",
        data={"host": "127.0.0.1", "port": fake_hub.port, "token": TOKEN, "hub_id": HUB_ID},
    )
    e.add_to_hass(hass)
    with patch("custom_components.lynnai_hub.discover", return_value={}):
        assert await hass.config_entries.async_setup(e.entry_id)
        await _settle(hass, lambda: hass.states.get("sensor.gas_meter_meter_reading") is not None)
        yield e
        await hass.config_entries.async_unload(e.entry_id)
        await hass.async_block_till_done()


async def test_floor_label_prefixes_room_names(hass: HomeAssistant, fake_hub):
    """A hub label (CMD_LABELS) is prefixed to the room device names ("1층 거실")."""
    from homeassistant.helpers import device_registry as dr

    fake_hub.tokens.add(TOKEN)
    fake_hub.seed()
    label = "1층"
    fake_hub.on_hello.insert(
        0, (0x0E, bytes([9]) + bytes.fromhex(THERMO) + bytes([len(label.encode())]) + label.encode())
    )
    e = MockConfigEntry(
        domain=DOMAIN, unique_id=HUB_ID, title="LYNNAI Hub",
        data={"host": "127.0.0.1", "port": fake_hub.port, "token": TOKEN, "hub_id": HUB_ID},
    )
    e.add_to_hass(hass)
    with patch("custom_components.lynnai_hub.discover", return_value={}):
        assert await hass.config_entries.async_setup(e.entry_id)
        await _settle(hass, lambda: hass.states.get("sensor.gas_meter_meter_reading") is not None)
        reg = dr.async_get(hass)
        names = {                                       # async_entries_for_config_entry: same on old and new HA
            i[1]: d.name
            for d in dr.async_entries_for_config_entry(reg, e.entry_id)
            for i in d.identifiers if i[0] == DOMAIN
        }
        assert names.get(f"{HUB_ID}_t{THERMO}_z3") == "1층 Living room"
        assert names.get(f"{HUB_ID}_t{THERMO}_z1") == "1층 Room 1"
        await hass.config_entries.async_unload(e.entry_id)
        await hass.async_block_till_done()


async def test_entities_show_the_hub_state(hass: HomeAssistant, entry, fake_hub):
    s = hass.states
    assert s.get(f"binary_sensor.lynnai_hub_{HUB_ID.lower()}_connection").state == "on"

    assert s.get(f"switch.boiler_{BOILER}_power").state == "on"
    assert s.get(f"switch.boiler_{BOILER}_heating").state == "on"
    assert s.get(f"switch.boiler_{BOILER}_away").state == "off"
    assert s.get(f"switch.boiler_{BOILER}_hot_water_preheat").state == "off"
    # with room thermostats the boiler only heats the water: no floor/room control, and the setpoint is the water's
    assert s.get(f"select.boiler_{BOILER}_heating_control") is None
    assert s.get(f"number.boiler_{BOILER}_heating_water_temperature").state == "65"
    assert s.get(f"select.boiler_{BOILER}_hot_water_preheat_auto_off").state == "unlimited"
    hot = s.get(f"water_heater.boiler_{BOILER}_hot_water")
    assert hot.state == "gas" and hot.attributes["temperature"] == 60
    assert s.get(f"binary_sensor.boiler_{BOILER}_heating_burner").state == "off"

    room1 = s.get("climate.room_1")
    assert room1.state == "heat"
    assert (room1.attributes["current_temperature"], room1.attributes["temperature"]) == (20, 23)
    assert room1.attributes["hvac_action"] == "idle" and room1.attributes["preset_mode"] == "none"
    assert s.get("climate.room_2").state == "off"
    assert s.get("climate.living_room").state == "heat"
    assert s.get("switch.living_room_reservation").state == "off"
    heating = s.get(f"binary_sensor.boiler_{BOILER}_rooms_heating")        # the rooms, not the boiler's switch
    assert heating.state == "on" and heating.attributes["rooms"] == ["Room 1", "Living room"]
    cold = s.get(f"binary_sensor.boiler_{BOILER}_low_room_temperature")
    assert cold.state == "off" and cold.attributes["rooms"] == []
    assert s.get(f"number.boiler_{BOILER}_low_temperature_warning").state == "10"
    assert s.get(f"number.boiler_{BOILER}_low_temperature_warning_outdoor_at_or_below").state == "30"
    assert s.get(f"binary_sensor.lynnai_hub_{HUB_ID.lower()}_freeze_protection") is None   # until the hub reports it

    assert s.get("sensor.room_sensor_temperature").state == "25.3"
    assert s.get("sensor.room_sensor_humidity").state == "34"
    total = s.get("sensor.gas_meter_meter_reading")
    assert total.state == "15.04" and total.attributes["state_class"] == "total"     # total + last_reset (meter set ≠ use)
    assert total.attributes["device_class"] == "gas"
    assert s.get("sensor.gas_meter_flow").state == "0.86"
    assert s.get("sensor.gas_meter_last_24_hours").state == "5.19"


async def test_updates_are_pushed(hass: HomeAssistant, entry, fake_hub):
    await fake_hub.push_state(9, THERMO, f09(z1=0x83 | 0x40, z2=0x83 | 0x10))
    await _settle(hass, lambda: hass.states.get("climate.room_1").attributes["hvac_action"] == "heating")
    room2 = hass.states.get("climate.room_2")
    assert room2.state == "heat" and room2.attributes["preset_mode"] == "away"

    # the boiler stops heating: rooms that are 'on' no longer count as heating
    await fake_hub.push_state(6, BOILER, F06_OFF)
    await _settle(hass, lambda: hass.states.get(f"switch.boiler_{BOILER}_power").state == "off")
    assert hass.states.get("climate.room_1").state == "off"

    await fake_hub.push(0x04, struct.pack("<5I", 1505, 0xFFFFFFFF, 220, 5200, 0))
    await _settle(hass, lambda: hass.states.get("sensor.gas_meter_meter_reading").state == "15.05")


async def test_commands_reach_the_hub(hass: HomeAssistant, entry, fake_hub):
    async def call(domain: str, service: str, entity_id: str, **data) -> None:
        await hass.services.async_call(domain, service, {"entity_id": entity_id, **data}, blocking=True)
        await _settle(hass, lambda: bool(fake_hub.requests))

    await call("climate", "set_temperature", "climate.living_room", temperature=25)
    assert fake_hub.requests.pop() == f"f09@{THERMO} a0=7,d4=19"

    await call("climate", "set_preset_mode", "climate.room_1", preset_mode="away")
    assert fake_hub.requests.pop() == f"f09@{THERMO} a0=1,b3=1"

    await call("climate", "set_hvac_mode", "climate.room_2", hvac_mode="heat")     # boiler already on: just the room
    assert fake_hub.requests == [f"f09@{THERMO} a0=2,b1=1"]
    fake_hub.requests.clear()

    await call("switch", "turn_off", f"switch.boiler_{BOILER}_heating")
    assert fake_hub.requests.pop() == f"f06@{BOILER} b1=0"

    await call("switch", "turn_on", f"switch.boiler_{BOILER}_away")               # away is set room by room,
    assert sorted(fake_hub.requests) == [f"f09@{THERMO} a0={n},b3=1" for n in (1, 7)]   # leaving room 2 (off) alone
    fake_hub.requests.clear()

    await call("select", "select_option", f"select.boiler_{BOILER}_hot_water_preheat_auto_off", option="30")
    assert fake_hub.requests.pop() == "hub preoff=30"
    await _settle(hass, lambda: hass.states.get(f"select.boiler_{BOILER}_hot_water_preheat_auto_off").state == "30")

    await call("number", "set_value", f"number.boiler_{BOILER}_heating_water_temperature", value=62)
    assert fake_hub.requests.pop() == f"f06@{BOILER} d2=3C"       # 62 is not allowed; below 65 it steps down to 60

    await call("water_heater", "set_temperature", f"water_heater.boiler_{BOILER}_hot_water", temperature=45)
    assert fake_hub.requests.pop() == f"f06@{BOILER} d1=2D,df=0"

    await hass.services.async_call("number", "set_value", {
        "entity_id": "number.living_room_reservation_hours", "value": 5}, blocking=True)
    await asyncio.sleep(0.1)
    assert not fake_hub.requests                  # reservation is off: only remembered (no accidental start)
    await _settle(hass, lambda: hass.states.get("number.living_room_reservation_hours").state == "5")
    await call("switch", "turn_on", "switch.living_room_reservation")
    assert fake_hub.requests.pop() == f"f09@{THERMO} a0=7,96=1,97=05"     # starts with the remembered length
    await call("climate", "set_temperature", "climate.living_room", temperature=5)
    assert fake_hub.requests.pop() == f"f09@{THERMO} a0=7,d4=05"          # rooms go down to 5 C
    await call("switch", "turn_off", "switch.living_room_reservation")
    assert fake_hub.requests.pop() == f"f09@{THERMO} a0=7,96=0"


async def test_room_on_wakes_the_boiler(hass: HomeAssistant, entry, fake_hub):
    await fake_hub.push_state(6, BOILER, F06_OFF)
    await _settle(hass, lambda: hass.states.get(f"switch.boiler_{BOILER}_power").state == "off")
    await hass.services.async_call("climate", "turn_on", {"entity_id": "climate.room_2"}, blocking=True)
    await _settle(hass, lambda: len(fake_hub.requests) >= 3)
    assert fake_hub.requests == [f"f06@{BOILER} 80=1", f"f06@{BOILER} b1=1", f"f09@{THERMO} a0=2,b1=1"]


async def test_unavailable_when_the_device_or_hub_goes_away(hass: HomeAssistant, entry, fake_hub):
    await fake_hub.push(0x02, bytes([6]) + bytes.fromhex(BOILER))          # the thermostat dropped off the hub
    await _settle(hass, lambda: hass.states.get("climate.room_1").state == "unavailable")
    assert hass.states.get(f"switch.boiler_{BOILER}_power").state == "on"

    no_pulse = "binary_sensor.gas_meter_no_meter_pulses"
    assert hass.states.get(no_pulse).state == "off"
    await fake_hub.push(0x05, bytes([3, 2, 0]))                            # boiler burns but the meter gives no pulses
    await _settle(hass, lambda: hass.states.get(no_pulse).state == "on")
    assert hass.states.get("sensor.gas_meter_flow").state == "0.86"       # only a warning: the values stay
    await fake_hub.push(0x05, bytes([3, 2, 2]))                            # gas meter paused on the hub
    await _settle(hass, lambda: hass.states.get("sensor.gas_meter_flow").state == "unavailable")
    assert hass.states.get(no_pulse).state == "unavailable"
    assert hass.states.get("sensor.room_sensor_temperature").state == "25.3"

    for w in fake_hub.writers:                                             # the hub itself goes away
        w.close()
    await _settle(hass, lambda: hass.states.get(f"switch.boiler_{BOILER}_power").state == "unavailable")
    assert hass.states.get(f"binary_sensor.lynnai_hub_{HUB_ID.lower()}_connection").state == "off"


@pytest.mark.skipif(not _VIA_DEVICE_ID,
                    reason="needs the Home Assistant (2026.8+) where deprecated device info fails on this path")
async def test_entities_survive_a_change_made_in_the_ui(hass: HomeAssistant, entry, fake_hub, hass_ws_client):
    """Renaming an entity (or assigning an area, which renames it on newer versions) makes Home Assistant add the
    entity again from inside its own `config` component. Deprecated device info is an error on that path — it once
    cost every entity of a device as soon as the user picked an area."""
    from homeassistant.helpers import area_registry as ar, device_registry as dr, entity_registry as er

    await async_setup_component(hass, "config", {})
    ws = await hass_ws_client(hass)
    old, new = f"switch.boiler_{BOILER}_power", "switch.kitchen_boiler_power"
    assert hass.states.get(old).state == "on"

    await ws.send_json_auto_id({"type": "config/entity_registry/update", "entity_id": old, "new_entity_id": new})
    assert (await ws.receive_json())["success"]
    await hass.async_block_till_done()
    assert hass.states.get(new).state == "on"          # still there under the new id, and still live

    devices, areas = dr.async_get(hass), ar.async_get(hass)
    by_ident = {i[1]: d for d in dr.async_entries_for_config_entry(devices, entry.entry_id)
                for i in d.identifiers if i[0] == DOMAIN}
    room, hub_device = by_ident[f"{HUB_ID}_t{THERMO}_z1"], by_ident[HUB_ID]
    assert room.via_device_id == hub_device.id         # the rooms hang off the hub device
    await ws.send_json_auto_id({"type": "config/device_registry/update", "device_id": room.id,
                                "area_id": areas.async_create("Bedroom").id})
    assert (await ws.receive_json())["success"]
    await hass.async_block_till_done()
    climates = [e.entity_id for e in er.async_entries_for_device(er.async_get(hass), room.id) if e.domain == "climate"]
    assert len(climates) == 1 and hass.states.get(climates[0]).state == "heat"


async def test_hub_temperature_appears_when_the_hub_sends_it(hass: HomeAssistant, entry, fake_hub):
    """The alive message carries the hub's chip temperature only when it is turned on for this channel."""
    hub = f"lynnai_hub_{HUB_ID.lower()}"
    temp = f"sensor.{hub}_internal_temperature"
    await fake_hub.push(0x0A, bytes([0]))                           # older firmware, or turned off: nothing to show
    await hass.async_block_till_done()
    assert hass.states.get(temp) is None
    await fake_hub.push(0x0A, bytes([0]) + struct.pack("<h", 3715))
    await _settle(hass, lambda: hass.states.get(temp) is not None)
    assert hass.states.get(temp).state in ("37.1", "37.2")          # 37.15 rounds to one decimal either way
    await fake_hub.push(0x0A, bytes([0]) + struct.pack("<h", 4020))
    await _settle(hass, lambda: hass.states.get(temp).state == "40.2")


async def test_gas_bill_on_the_boiler(hass: HomeAssistant, entry, fake_hub):
    """This billing period's gas and estimated bill (CMD 0x0F) appear on the boiler device; [0] makes them unavailable."""
    use = f"sensor.boiler_{BOILER}_gas_this_billing_period"
    cost = f"sensor.boiler_{BOILER}_estimated_gas_bill"
    assert hass.states.get(cost) is None                              # nothing until the hub sends it
    await fake_hub.push(0x0F, bytes([2]) + struct.pack("<II", 37000, 48720))
    await _settle(hass, lambda: hass.states.get(cost) is not None)
    assert float(hass.states.get(use).state) == 37
    assert hass.states.get(use).attributes["basis"] == "boiler"
    assert hass.states.get(use).attributes["unit_of_measurement"] == "m³"
    assert float(hass.states.get(cost).state) == 48720
    assert hass.states.get(cost).attributes["unit_of_measurement"] == "KRW"
    await fake_hub.push(0x0F, bytes([1]) + struct.pack("<II", 123456, 160300))
    await _settle(hass, lambda: hass.states.get(use).attributes.get("basis") == "meter")
    assert float(hass.states.get(use).state) == 123.46
    await fake_hub.push(0x0F, bytes([0]))
    await _settle(hass, lambda: hass.states.get(cost).state == "unavailable")


async def test_hub_mode_can_be_seen_and_changed(hass: HomeAssistant, entry, fake_hub):
    hub = f"lynnai_hub_{HUB_ID.lower()}"
    mode, fallback, auto = f"select.{hub}_operating_mode", f"binary_sensor.{hub}_running_without_the_cloud", \
        f"switch.{hub}_standalone_while_the_cloud_is_unreachable"
    await _settle(hass, lambda: hass.states.get(mode) is not None)
    assert hass.states.get(mode).state == "proxy"
    assert hass.states.get(fallback).state == "off"
    assert hass.states.get(auto).state == "on"

    await hass.services.async_call("select", "select_option", {"entity_id": mode, "option": "standalone"}, blocking=True)
    await _settle(hass, lambda: fake_hub.requests[-1:] == ["hub mode=standalone"])
    await _settle(hass, lambda: hass.states.get(mode).state == "standalone")     # shown once the hub confirms it

    await hass.services.async_call("switch", "turn_off", {"entity_id": auto}, blocking=True)
    await _settle(hass, lambda: fake_hub.requests[-1:] == ["hub fallback=0"])
    await _settle(hass, lambda: hass.states.get(auto).state == "off")

    status = f"sensor.{hub}_status"
    assert hass.states.get(status).state == "Standalone"

    # set to proxy, but the Rinnai server has been unreachable since 18:25 local time: the mode stays what it is set to
    await hass.config.async_set_time_zone("Asia/Seoul")
    since = int(dt_util.now().replace(hour=18, minute=25, second=0, microsecond=0).timestamp())
    await fake_hub.push(0x0B, bytes([0, 1, 1]) + struct.pack("<I", since))
    await _settle(hass, lambda: hass.states.get(fallback).state == "on")
    assert hass.states.get(mode).state == "proxy"
    assert hass.states.get(status).state == "Standalone (Rinnai server unreachable since 18:25)"
    await fake_hub.push(0x0B, bytes([0, 1, 1]))        # an older, shorter message: no time
    await _settle(hass, lambda: hass.states.get(status).state == "Standalone (Rinnai server unreachable)")
    # a newer hub also says what went wrong: [reason][refusal code] after the time
    for reason, text in ((1, "home Wi-Fi down"), (2, "cannot connect to the Rinnai server"),
                         (3, "secure connection to the Rinnai server fails"),
                         (4, "Rinnai server refuses the login (code 5)"),
                         (5, "Rinnai server does not answer the login"), (6, "Rinnai server closes the connection"),
                         (7, "cannot look up the Rinnai server's address")):
        await fake_hub.push(0x0B, bytes([0, 1, 1]) + struct.pack("<I", since) + bytes([reason, 5]))
        await _settle(hass, lambda: hass.states.get(status).state == f"Standalone ({text} since 18:25)")
    assert hass.states.get(status).attributes["reason"] == "dns"
    await fake_hub.push(0x0B, bytes([0, 1, 1]) + struct.pack("<I", since) + bytes([4, 5]))
    await _settle(hass, lambda: hass.states.get(status).attributes.get("refusal_code") == 5)
    await fake_hub.push(0x0B, bytes([0, 0, 1, 0, 0, 0, 0]))
    await _settle(hass, lambda: hass.states.get(status).state == "Proxy")
    assert hass.states.get(fallback).state == "off"


async def test_no_mode_entities_for_a_hub_that_does_not_report_it(hass: HomeAssistant, fake_hub):
    """Firmware before the mode message: the hub device keeps just its connection entity."""
    fake_hub.tokens.add(TOKEN)
    fake_hub.seed()
    fake_hub.on_hello = [m for m in fake_hub.on_hello if m[0] != 0x0B]
    e = MockConfigEntry(domain=DOMAIN, unique_id=HUB_ID, title="LYNNAI Hub",
                        data={"host": "127.0.0.1", "port": fake_hub.port, "token": TOKEN, "hub_id": HUB_ID})
    e.add_to_hass(hass)
    with patch("custom_components.lynnai_hub.discover", return_value={}):
        assert await hass.config_entries.async_setup(e.entry_id)
        await _settle(hass, lambda: hass.states.get("sensor.gas_meter_meter_reading") is not None)
        assert hass.states.get(f"select.lynnai_hub_{HUB_ID.lower()}_operating_mode") is None
        await hass.config_entries.async_unload(e.entry_id)
        await hass.async_block_till_done()


@pytest.fixture
async def boiler_only(hass: HomeAssistant, fake_hub):
    fake_hub.tokens.add(TOKEN)
    fake_hub.seed(thermostat=False)
    e = MockConfigEntry(
        domain=DOMAIN, unique_id=HUB_ID, title="LYNNAI Hub",
        data={"host": "127.0.0.1", "port": fake_hub.port, "token": TOKEN, "hub_id": HUB_ID},
    )
    e.add_to_hass(hass)
    with patch("custom_components.lynnai_hub.discover", return_value={}):
        assert await hass.config_entries.async_setup(e.entry_id)
        await _settle(hass, lambda: hass.states.get("sensor.gas_meter_meter_reading") is not None)
        yield e
        await hass.config_entries.async_unload(e.entry_id)
        await hass.async_block_till_done()


async def test_floor_or_room_control_only_without_room_thermostats(hass: HomeAssistant, boiler_only, fake_hub):
    s = hass.states
    assert s.get(f"select.boiler_{BOILER}_heating_control").state == "ondol"
    assert s.get(f"number.boiler_{BOILER}_heating_temperature").state == "65"
    await hass.services.async_call("select", "select_option", {
        "entity_id": f"select.boiler_{BOILER}_heating_control", "option": "room"}, blocking=True)
    await _settle(hass, lambda: bool(fake_hub.requests))
    assert fake_hub.requests.pop() == f"f06@{BOILER} b4=1"

    # a room thermostat joins the hub: the boiler now only heats the water, so floor/room control goes away
    await fake_hub.push(0x02, bytes([6]) + bytes.fromhex(BOILER) + bytes([9]) + bytes.fromhex(THERMO))
    await fake_hub.push_state(9, THERMO, f09())
    await _settle(hass, lambda: s.get(f"select.boiler_{BOILER}_heating_control") is None)



async def test_boiler_mode_set_on_the_hub(hass: HomeAssistant, boiler_only, fake_hub):
    s = hass.states
    sel = f"select.boiler_{BOILER}_heating_control"
    assert s.get(sel) is not None                                     # boiler alone, nothing set: floor/room
    await fake_hub.push(0x0C, bytes([0, 1]))                          # set on the hub: heating water
    await _settle(hass, lambda: s.get(sel) is None)
    await fake_hub.push_state(6, BOILER, F06_ON[:7] + "1" + F06_ON[8:])   # the boiler says it runs in room mode
    await _settle(hass, lambda: s.get(sel) is not None and s.get(sel).state == "room")
    await fake_hub.push_state(6, BOILER, F06_ON)
    await _settle(hass, lambda: s.get(sel) is None)
    await fake_hub.push(0x0C, bytes([0, 2]))                          # floor/room
    await _settle(hass, lambda: s.get(sel) is not None)


async def test_time_mode_and_preheat_time_left(hass: HomeAssistant, entry, fake_hub):
    s = hass.states
    assert s.get("switch.room_1_timed_heating").state == "off"

    async def press(domain, service, entity_id, **data):
        fake_hub.requests.clear()
        await hass.services.async_call(domain, service, {"entity_id": entity_id, **data}, blocking=True)
        await _settle(hass, lambda: bool(fake_hub.requests))
        await asyncio.sleep(0.05)
        return list(fake_hub.requests)

    # room 1 is on (temperature): time mode is only b4=1
    assert await press("switch", "turn_on", "switch.room_1_timed_heating") == [f"f09@{THERMO} a0=1,b4=1"]
    blob = bytearray(bytes.fromhex(f09()))
    blob[0] |= 0x04                                                   # the thermostat reports time mode
    await fake_hub.push_state(9, THERMO, blob.hex())
    await _settle(hass, lambda: s.get("switch.room_1_timed_heating").state == "on")
    assert s.get("climate.room_1").state == "off"                     # one of the two is on
    assert await press("climate", "turn_on", "climate.room_1") == [f"f09@{THERMO} a0=1,b4=0"]
    assert await press("switch", "turn_off", "switch.room_1_timed_heating") == [f"f09@{THERMO} a0=1,b1=0"]

    sel = f"select.boiler_{BOILER}_hot_water_preheat_auto_off"
    await fake_hub.push(0x0C, bytes([20, 0, 14]))                     # preheat on, 14 minutes left
    await _settle(hass, lambda: s.get(sel).state == "14")
    await fake_hub.push(0x0C, bytes([20, 0, 0]))                      # off again: the default
    await _settle(hass, lambda: s.get(sel).state == "20")
    assert await press("select", "select_option", sel, option="7") == ["hub preoff=7"]


async def test_time_mode_minutes(hass: HomeAssistant, entry, fake_hub):
    """Minutes per hour (f09 da): remembered while the room is not in time mode, sent when the time switch goes on."""
    s = hass.states
    sel = "select.room_1_timed_heating_minutes_per_hour"
    assert s.get(sel).state == "10"                                   # unknown (0) -> 10

    async def press(domain, service, entity_id, **data):
        fake_hub.requests.clear()
        await hass.services.async_call(domain, service, {"entity_id": entity_id, **data}, blocking=True)
        await _settle(hass, lambda: bool(fake_hub.requests))
        await asyncio.sleep(0.05)
        return list(fake_hub.requests)

    fake_hub.requests.clear()
    await hass.services.async_call("select", "select_option", {"entity_id": sel, "option": "30"}, blocking=True)
    await asyncio.sleep(0.2)
    assert fake_hub.requests == []                                    # not in time mode: only remembered
    await _settle(hass, lambda: s.get(sel).state == "30")
    assert await press("switch", "turn_on", "switch.room_1_timed_heating") == [
        f"f09@{THERMO} a0=1,b4=1", f"f09@{THERMO} a0=1,da=1e"]
    blob = bytearray(bytes.fromhex(f09()))
    blob[0] |= 0x04
    blob[5] = 30
    await fake_hub.push_state(9, THERMO, blob.hex())
    await _settle(hass, lambda: s.get("switch.room_1_timed_heating").state == "on")
    assert s.get(sel).state == "30"
    assert await press("select", "select_option", sel, option="5") == [f"f09@{THERMO} a0=1,da=05"]
    blob[5] = 5
    await fake_hub.push_state(9, THERMO, blob.hex())
    await _settle(hass, lambda: s.get(sel).state == "5")


async def test_boiler_model_picks_the_temperature_tables(hass: HomeAssistant, entry, fake_hub):
    hot = f"water_heater.boiler_{BOILER}_hot_water"
    heat = f"number.boiler_{BOILER}_heating_water_temperature"
    assert hass.states.get(hot).attributes["min_temp"] == 35          # no model code yet: the measured tables
    assert hass.states.get(heat).attributes["min"] == 40
    await fake_hub.push(0x0D, bytes([6]) + bytes.fromhex(BOILER) + b"\x06")   # model 06: 35-85 floor, 30-60 by halves
    await _settle(hass, lambda: hass.states.get(hot).attributes["min_temp"] == 30)
    from homeassistant.components import water_heater
    if hasattr(water_heater, "ATTR_TARGET_TEMP_STEP"):         # older HA (2025.1) has no step for water heaters
        assert hass.states.get(hot).attributes.get("target_temp_step") == 0.5
    assert hass.states.get(heat).attributes["min"] == 35
    await hass.services.async_call("water_heater", "set_temperature", {"entity_id": hot, "temperature": 37.5}, blocking=True)
    await _settle(hass, lambda: bool(fake_hub.requests))
    assert fake_hub.requests.pop() == f"f06@{BOILER} d1=25,df=5"


async def test_heating_water_sensor(hass: HomeAssistant, entry, fake_hub):
    """Hub plugin "water" (two DS18B20 on the boiler pipes): supply, return and their difference on their own device."""
    assert hass.states.get("sensor.heating_water_supply") is None          # nothing until the hub sends a reading
    await fake_hub.push(0x05, bytes([7, 0, 0]))                            # room sensor, gas meter and water sensor on
    await fake_hub.push(0x10, struct.pack("<hh", 6543, 5212))
    await _settle(hass, lambda: hass.states.get("sensor.heating_water_supply") is not None)
    s = hass.states
    assert s.get("sensor.heating_water_supply").state == "65.4"
    assert s.get("sensor.heating_water_return").state == "52.1"
    assert s.get("sensor.heating_water_supply_return").state == "13.3"
    assert s.get("sensor.heating_water_supply").attributes["unit_of_measurement"] == "°C"

    await fake_hub.push(0x10, struct.pack("<hh", 6000, 0x7FFF))            # the return probe did not answer this time
    await _settle(hass, lambda: s.get("sensor.heating_water_supply").state == "60.0")
    assert s.get("sensor.heating_water_return").state == "52.1"            # keeps its last value
    assert s.get("sensor.heating_water_supply_return").state == "7.9"

    await fake_hub.push(0x05, bytes([7, 4, 0]))                            # no probe answers: the hub's fault bit
    await _settle(hass, lambda: s.get("sensor.heating_water_supply").state == "unavailable")
    assert s.get("sensor.room_sensor_temperature").state == "25.3"         # the other plugins are not affected
    await fake_hub.push(0x05, bytes([7, 0, 0]))
    await _settle(hass, lambda: s.get("sensor.heating_water_supply").state == "60.0")


async def test_heating_water_single_probe(hass: HomeAssistant, entry, fake_hub):
    """One probe only (set as return on the hub): just that sensor; the others appear once a second probe reports."""
    await fake_hub.push(0x05, bytes([7, 0, 0]))
    await fake_hub.push(0x10, struct.pack("<hh", 0x7FFF, 4811))
    await _settle(hass, lambda: hass.states.get("sensor.heating_water_return") is not None)
    s = hass.states
    assert s.get("sensor.heating_water_return").state == "48.1"
    assert s.get("sensor.heating_water_supply") is None and s.get("sensor.heating_water_supply_return") is None
    await fake_hub.push(0x10, struct.pack("<hh", 6543, 4811))              # a second probe on the supply pipe
    await _settle(hass, lambda: s.get("sensor.heating_water_supply") is not None)
    assert s.get("sensor.heating_water_supply").state == "65.4"
    await _settle(hass, lambda: s.get("sensor.heating_water_supply_return") is not None)
    assert s.get("sensor.heating_water_supply_return").state == "17.3"


async def test_freeze_protection_from_the_hub(hass: HomeAssistant, entry, fake_hub):
    hub = f"lynnai_hub_{HUB_ID.lower()}"
    frame = struct.pack("<BhhBBB", 1 | 2 | 4, -120, -650, 5, 10, 1) + bytes([9]) + bytes.fromhex(THERMO) + bytes([7])
    await fake_hub.push(0x11, frame)
    await _settle(hass, lambda: hass.states.get(f"binary_sensor.{hub}_freeze_protection") is not None)
    guard = hass.states.get(f"binary_sensor.{hub}_freeze_protection")
    assert guard.state == "on" and guard.attributes["rooms"] == ["Living room"] and guard.attributes["freezing"] is True
    assert hass.states.get(f"sensor.{hub}_outdoor_temperature").state == "-1.2"
    assert hass.states.get(f"sensor.{hub}_outdoor_in_1_hour").state == "-6.5"
    await fake_hub.push(0x11, struct.pack("<BhhBBB", 1 | 2, 0x7FFF, 0x7FFF, 5, 10, 0))
    await _settle(hass, lambda: hass.states.get(f"binary_sensor.{hub}_freeze_protection").state == "off")
    assert hass.states.get(f"sensor.{hub}_outdoor_temperature").state == "unavailable"


async def test_freeze_outdoor_from_the_hubs_probe(hass: HomeAssistant, entry, fake_hub):
    """An outdoor probe without weather: 'now' is the probe (attribute source), 'in 1 hour' is unknown."""
    hub = f"lynnai_hub_{HUB_ID.lower()}"
    await fake_hub.push(0x11, struct.pack("<BhhBBB", 1 | 4 | 8, -120, 0x7FFF, 5, 10, 0))
    await _settle(hass, lambda: hass.states.get(f"sensor.{hub}_outdoor_temperature") is not None)
    now = hass.states.get(f"sensor.{hub}_outdoor_temperature")
    assert now.state == "-1.2" and now.attributes["source"] == "sensor"
    assert hass.states.get(f"sensor.{hub}_outdoor_in_1_hour").state == "unavailable"
    await fake_hub.push(0x11, struct.pack("<BhhBBB", 1 | 4, 760, 650, 5, 10, 0))
    await _settle(hass, lambda: hass.states.get(f"sensor.{hub}_outdoor_in_1_hour").state == "6.5")
    assert hass.states.get(f"sensor.{hub}_outdoor_temperature").attributes["source"] == "weather"


async def test_freeze_settings(hass: HomeAssistant, entry, fake_hub):
    """Freeze protection on/off and its two temperatures, on the hub device: shown from CMD_FREEZE, changed with
    'hub freeze_*=' requests (one key each); a pair the hub would reject is refused here with a message."""
    from homeassistant.exceptions import ServiceValidationError

    hub = f"lynnai_hub_{HUB_ID.lower()}"
    sw, act, prot = (f"switch.{hub}_freeze_protection", f"number.{hub}_freeze_protection_trigger_temperature",
                     f"number.{hub}_freeze_protection_heating_temperature")
    assert hass.states.get(sw) is None and hass.states.get(act) is None      # until the hub reports freeze protection
    await fake_hub.push(0x11, struct.pack("<BhhBBB", 4, 760, 650, 5, 10, 0))
    await _settle(hass, lambda: hass.states.get(prot) is not None and hass.states.get(sw) is not None)
    assert hass.states.get(sw).state == "off"
    assert hass.states.get(act).state == "5" and hass.states.get(prot).state == "10"
    assert hass.states.get(act).attributes["min"] == 1 and hass.states.get(act).attributes["max"] == 15
    assert hass.states.get(prot).attributes["min"] == 5 and hass.states.get(prot).attributes["max"] == 25

    async def press(domain, service, entity_id, **data):
        fake_hub.requests.clear()
        await hass.services.async_call(domain, service, {"entity_id": entity_id, **data}, blocking=True)
        await _settle(hass, lambda: bool(fake_hub.requests))
        await asyncio.sleep(0.05)
        return list(fake_hub.requests)

    assert await press("switch", "turn_on", sw) == ["hub freeze_en=1"]
    assert await press("number", "set_value", act, value=7) == ["hub freeze_on=7"]
    assert await press("number", "set_value", prot, value=12) == ["hub freeze_set=12"]
    await fake_hub.push(0x11, struct.pack("<BhhBBB", 1 | 4, 760, 650, 7, 12, 0))     # the hub answers with its settings
    await _settle(hass, lambda: hass.states.get(sw).state == "on")
    assert hass.states.get(act).state == "7" and hass.states.get(prot).state == "12"
    assert await press("switch", "turn_off", sw) == ["hub freeze_en=0"]

    fake_hub.requests.clear()
    for entity_id, value in ((act, 11), (prot, 8)):                  # protect must stay >= act + 2 (12 / 7 now)
        with pytest.raises(ServiceValidationError):
            await hass.services.async_call("number", "set_value", {"entity_id": entity_id, "value": value}, blocking=True)
    await asyncio.sleep(0.1)
    assert fake_hub.requests == []
    assert await press("number", "set_value", act, value=10) == ["hub freeze_on=10"]   # exactly 2 below: allowed


async def test_freeze_outdoor_condition(hass: HomeAssistant, entry, fake_hub):
    """The outdoor condition (protect only while outdoor ≤ it, 30 = always) on the hub device: from the byte after the
    room list (absent on older hubs → 0), changed with 'hub freeze_out='."""
    from homeassistant.exceptions import ServiceValidationError

    hub = f"lynnai_hub_{HUB_ID.lower()}"
    out = f"number.{hub}_freeze_protection_outdoor_condition"
    await fake_hub.push(0x11, struct.pack("<BhhBBB", 4, 760, 650, 5, 10, 0))          # older hub: no byte
    await _settle(hass, lambda: hass.states.get(out) is not None)
    st = hass.states.get(out)
    assert st.state == "0" and st.attributes["min"] == -30 and st.attributes["max"] == 30
    await fake_hub.push(0x11, struct.pack("<BhhBBBb", 1 | 2 | 4, 760, 650, 5, 10, 0, 30))
    await _settle(hass, lambda: hass.states.get(out).state == "30")
    assert hass.states.get(f"binary_sensor.{hub}_freeze_protection").attributes["freezing"] is True
    fake_hub.requests.clear()
    await hass.services.async_call("number", "set_value", {"entity_id": out, "value": -4}, blocking=True)
    await _settle(hass, lambda: bool(fake_hub.requests))
    assert fake_hub.requests == ["hub freeze_out=-4"]
    with pytest.raises(Exception):                   # out of range: HA's own number check (or ours) refuses it
        await hass.services.async_call("number", "set_value", {"entity_id": out, "value": 31}, blocking=True)
    fake_hub.requests.clear()
    with pytest.raises(ServiceValidationError):
        await entry.runtime_data.set_freeze_outdoor(-31)
    assert fake_hub.requests == []


async def test_room_pressure(hass: HomeAssistant, entry, fake_hub):
    """Pressure appears on the room sensor only once the hub sends it (older firmware never does)."""
    s = hass.states
    assert s.get("sensor.room_sensor_temperature").state == "25.3"
    assert s.get("sensor.room_sensor_pressure") is None
    await fake_hub.push(0x03, struct.pack("<hhH", 2534, 3410, 10132))
    await _settle(hass, lambda: s.get("sensor.room_sensor_pressure") is not None)
    pres = s.get("sensor.room_sensor_pressure")
    assert pres.state == "1013.2" and pres.attributes["unit_of_measurement"] == "hPa"
    assert pres.attributes["device_class"] == "atmospheric_pressure"
    assert s.get("sensor.room_sensor_humidity").state == "34"


async def test_room_sensor_without_humidity(hass: HomeAssistant, fake_hub):
    """A sensor without humidity but with pressure (MPL3115A2): temperature and pressure only."""
    fake_hub.tokens.add(TOKEN)
    fake_hub.seed()
    fake_hub.on_hello = [(c, struct.pack("<hhH", 2400, -32768, 9950) if c == 0x03 else b) for c, b in fake_hub.on_hello]
    e = MockConfigEntry(
        domain=DOMAIN, unique_id=HUB_ID, title="LYNNAI Hub",
        data={"host": "127.0.0.1", "port": fake_hub.port, "token": TOKEN, "hub_id": HUB_ID},
    )
    e.add_to_hass(hass)
    with patch("custom_components.lynnai_hub.discover", return_value={}):
        assert await hass.config_entries.async_setup(e.entry_id)
        await _settle(hass, lambda: hass.states.get("sensor.room_sensor_pressure") is not None)
        s = hass.states
        assert s.get("sensor.room_sensor_temperature").state == "24.0"
        assert s.get("sensor.room_sensor_pressure").state == "995.0"
        assert s.get("sensor.room_sensor_humidity") is None
        await hass.config_entries.async_unload(e.entry_id)
        await hass.async_block_till_done()


async def test_outdoor_probe_on_the_water_sensor(hass: HomeAssistant, entry, fake_hub):
    """A DS18B20 assigned 'outdoor' on the hub: its own temperature entity, unavailable while the hub has no value."""
    await fake_hub.push(0x05, bytes([7, 0, 0]))
    await fake_hub.push(0x10, struct.pack("<hh", 6543, 5212))              # older firmware: no outdoor entity
    await _settle(hass, lambda: hass.states.get("sensor.heating_water_supply") is not None)
    s = hass.states
    assert s.get("sensor.heating_water_outdoor") is None
    await fake_hub.push(0x10, struct.pack("<hhh", 6543, 5212, -350))
    await _settle(hass, lambda: s.get("sensor.heating_water_outdoor") is not None)
    out = s.get("sensor.heating_water_outdoor")
    assert out.state == "-3.5" and out.attributes["device_class"] == "temperature"
    await fake_hub.push(0x10, struct.pack("<hhh", 6543, 5212, 0x7FFF))     # the probe did not answer / was unassigned
    await _settle(hass, lambda: s.get("sensor.heating_water_outdoor").state == "unavailable")
    assert s.get("sensor.heating_water_supply").state == "65.4"
    await fake_hub.push(0x10, struct.pack("<hhh", 6543, 5212, -410))
    await _settle(hass, lambda: s.get("sensor.heating_water_outdoor").state == "-4.1")
