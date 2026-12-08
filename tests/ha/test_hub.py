"""The hub object's bookkeeping without Home Assistant entities: pulse size, resets, limits, plugin notice."""

from __future__ import annotations

import struct

from custom_components.lynnai_hub import protocol as p
from custom_components.lynnai_hub.hub import MAX_DEVICES, LynnaiHub

from .conftest import F06_ON


def _gas(pulses: int, reading_l: int, step_l: int | None = None) -> bytes:
    b = struct.pack("<5I", pulses, reading_l, 0, 0, 0)
    return b + (struct.pack("<I", step_l) if step_l is not None else b"")


def test_pulse_size_from_the_hub():
    assert p.decode_gas(_gas(100, 0xFFFFFFFF, 100)).total_m3 == 10.0      # 100 L pulses
    assert p.decode_gas(_gas(100, 0xFFFFFFFF)).total_m3 == 1.0            # older firmware: 10 L


def test_meter_reading_set_starts_a_new_cycle():
    hub = LynnaiHub("X")
    hub.handle_message(p.CMD_GAS, _gas(100, 15040, 10))
    hub.handle_message(p.CMD_GAS, _gas(101, 15050, 10))                   # one pulse of real use
    assert hub.gas_reset is None
    hub.handle_message(p.CMD_GAS, _gas(101, 1694000, 10))                 # reading set on the hub: a jump
    assert hub.gas_reset is not None


def test_new_billing_period_resets():
    hub = LynnaiHub("X")
    hub.handle_message(p.CMD_BILL, bytes([1]) + struct.pack("<II", 30000, 33000))
    assert hub.bill_reset is None
    hub.handle_message(p.CMD_BILL, bytes([1]) + struct.pack("<II", 200, 250))
    assert hub.bill_reset is not None


def test_device_limit():
    hub = LynnaiHub("X")
    for i in range(MAX_DEVICES + 5):
        hub.handle_message(p.CMD_STATE, bytes([6]) + i.to_bytes(3, "big") + bytes.fromhex(F06_ON))
    assert len(hub.boilers) == MAX_DEVICES


def test_plugins_all_off_is_known():
    hub = LynnaiHub("X")
    assert not hub.plugins_seen
    hub.handle_message(p.CMD_PLUGINS, bytes([0]))
    assert hub.plugins_seen and hub.plugins.enabled == 0


def _rooms(z1: tuple[int, int], z2: tuple[int, int], living: tuple[int, int]) -> bytes:
    """Thermostat blob: (stat, current temperature) for room 1, room 2 and the living room."""
    b = bytearray(54)
    for stat, (st, cur) in ((0, z1), (7, z2), (42, living)):
        b[stat], b[stat + 3], b[stat + 4] = st, cur, 23
    return bytes([9]) + bytes.fromhex("d4e5f6") + bytes(b)


def test_rooms_heating_is_about_the_rooms_not_the_boiler_switch():
    hub = LynnaiHub("X")
    hub.connected = True
    hub.handle_message(p.CMD_STATE, bytes([6]) + bytes.fromhex("a1b2c3") + bytes.fromhex(F06_ON))   # boiler heating on
    hub.handle_message(p.CMD_STATE, _rooms((0x81, 20), (0x81, 21), (0x81, 22)))
    assert hub.heating_rooms("a1b2c3") == []                                   # every room off
    hub.handle_message(p.CMD_STATE, _rooms((0x83, 20), (0x81, 21), (0x83, 22)))
    assert hub.heating_rooms("a1b2c3") == [("d4e5f6", "z1"), ("d4e5f6", "z3")]
    hub.handle_message(p.CMD_STATE, _rooms((0x83 | 0x10, 20), (0x83 | 0x04, 21), (0x83 | 0x08, 22)))
    assert hub.heating_rooms("a1b2c3") == []                                   # away, time mode, reserved


def test_cold_rooms_with_limit_and_hysteresis():
    hub = LynnaiHub("X")
    hub.connected = True
    hub.handle_message(p.CMD_STATE, bytes([6]) + bytes.fromhex("a1b2c3") + bytes.fromhex(F06_ON))
    hub.handle_message(p.CMD_STATE, _rooms((0x81, 9), (0x83 | 0x04, 8), (0x81 | 0x10, 7)))
    assert hub.cold_rooms("a1b2c3") == [("d4e5f6", "z1")]                      # time mode and away keep a room safe
    hub.handle_message(p.CMD_STATE, _rooms((0x83, 10), (0x81, 21), (0x81, 22)))
    assert hub.cold_rooms("a1b2c3") == [("d4e5f6", "z1")]                      # heating but still at the limit
    hub.handle_message(p.CMD_STATE, _rooms((0x83, 11), (0x81, 21), (0x81, 22)))
    assert hub.cold_rooms("a1b2c3") == []                                      # 1 °C above the limit
    hub.set_cold_limit("a1b2c3", 15)
    assert hub.cold_rooms("a1b2c3") == [("d4e5f6", "z1")]
    hub.handle_message(p.CMD_STATE, _rooms((0x81 | 0x10, 11), (0x81, 21), (0x81, 22)))
    assert hub.cold_rooms("a1b2c3") == []


def _freeze(flags: int, now: int, low: int, rooms: list[tuple[str, int]]) -> bytes:
    b = struct.pack("<BhhBBB", flags, now, low, 5, 10, len(rooms))
    return b + b"".join(bytes([9]) + bytes.fromhex(mac) + bytes([a0]) for mac, a0 in rooms)


def test_freeze_frame():
    hub = LynnaiHub("X")
    hub.handle_message(p.CMD_FREEZE, _freeze(1 | 2 | 4, -120, -650, [("d4e5f6", 7), ("d4e5f6", 1)]))
    f = hub.freeze
    assert f.enabled and f.freezing and f.outdoor == -1.2 and f.outdoor_1h == -6.5 and (f.act_c, f.protect_c) == (5, 10)
    assert hub.freeze_rooms() == [("d4e5f6", "z3"), ("d4e5f6", "z1")]                 # a0 7 = living room
    hub.handle_message(p.CMD_FREEZE, _freeze(1 | 2, 0x7FFF, 0x7FFF, []))
    assert hub.freeze.outdoor is None and hub.freeze.outdoor_1h is None and hub.freeze_rooms() == []
    assert p.decode_freeze(b"\x01") is None                                           # too short
    assert hub.freeze.outdoor_c == 0                                                  # older hub: no outdoor condition byte
    hub.handle_message(p.CMD_FREEZE, _freeze(1 | 2 | 4, 760, 650, []) + bytes([30]))  # 30 = regardless of outdoor
    assert hub.freeze.outdoor_c == 30 and hub.freeze.freezing


def test_cold_rooms_outdoor_condition():
    hub = LynnaiHub("X")
    hub.connected = True
    hub.handle_message(p.CMD_STATE, bytes([6]) + bytes.fromhex("a1b2c3") + bytes.fromhex(F06_ON))
    hub.handle_message(p.CMD_STATE, _rooms((0x81, 9), (0x81, 21), (0x81, 22)))
    assert hub.cold_rooms("a1b2c3") == [("d4e5f6", "z1")]                      # default 30 °C: whatever the weather
    hub.set_cold_outdoor("a1b2c3", 0)
    hub.handle_message(p.CMD_FREEZE, _freeze(4, 760, 650, []))                 # freeze protection off, weather known
    assert hub.cold_rooms("a1b2c3") == []                                      # 7.6 °C now and 6.5 °C in an hour > 0 °C
    hub.handle_message(p.CMD_FREEZE, _freeze(4, -50, -50, []))
    assert hub.cold_rooms("a1b2c3") == [("d4e5f6", "z1")]
    hub.handle_message(p.CMD_FREEZE, _freeze(4, 50, 50, []))
    assert hub.cold_rooms("a1b2c3") == [("d4e5f6", "z1")]                      # below the condition + 1 °C
    hub.handle_message(p.CMD_FREEZE, _freeze(4, 100, 100, []))
    assert hub.cold_rooms("a1b2c3") == []
    hub.handle_message(p.CMD_FREEZE, _freeze(4, 150, -20, []))
    assert hub.cold_rooms("a1b2c3") == [("d4e5f6", "z1")]                      # 1.5 °C now but −0.2 °C in an hour
    hub.handle_message(p.CMD_FREEZE, _freeze(0, 0x7FFF, 0x7FFF, []))
    assert hub.cold_rooms("a1b2c3") == [("d4e5f6", "z1")]                      # outdoor unknown: condition ignored
    hub.handle_message(p.CMD_FREEZE, _freeze(4 | 8, -50, 0x7FFF, []))           # outdoor probe without weather: now only
    assert hub.cold_rooms("a1b2c3") == [("d4e5f6", "z1")]
    hub.handle_message(p.CMD_FREEZE, _freeze(4 | 8, 150, 0x7FFF, []))
    assert hub.cold_rooms("a1b2c3") == []                                      # 1.5 °C known, the hour unknown
    hub.handle_message(p.CMD_FREEZE, _freeze(0, 0x7FFF, -20, []))
    assert hub.cold_rooms("a1b2c3") == [("d4e5f6", "z1")]                      # only the forecast known


def test_room_pressure_keeps_its_last_value():
    hub = LynnaiHub("X")
    hub.handle_message(p.CMD_ROOM, struct.pack("<hhH", 2250, 4000, 10132))
    hub.handle_message(p.CMD_ROOM, struct.pack("<hhH", 2260, 4000, 0))             # pressure missing this time
    assert (hub.room.temperature, hub.room.pressure) == (22.6, 1013.2)
    hub.handle_message(p.CMD_ROOM, struct.pack("<hh", 2270, 4000))                 # a 4-byte frame keeps them too
    assert hub.room.pressure == 1013.2


def test_outdoor_probe_is_not_kept():
    hub = LynnaiHub("X")
    hub.handle_message(p.CMD_WATER, struct.pack("<hh", 6543, 5212))
    assert not hub.outdoor_seen
    hub.handle_message(p.CMD_WATER, struct.pack("<hhh", 6543, 5212, -350))
    assert hub.outdoor_seen and hub.water.outdoor == -3.5
    hub.handle_message(p.CMD_WATER, struct.pack("<hhh", 6543, 0x7FFF, 0x7FFF))
    assert hub.outdoor_seen and hub.water.outdoor is None and hub.water.ret == 52.1   # return kept, outdoor not
