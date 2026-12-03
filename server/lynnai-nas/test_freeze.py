#!/usr/bin/env python3
"""동파 방지 시험(Freeze 만, 네트워크 없음 — 날씨·시계·코어는 가짜).

    python3 test_freeze.py

확인하는 것: 날씨 해석 / 영하·모름이면 보호, 영상이면 안 함 / 꺼진 방 → 켜고 10°C(보일러 깨움) / 보호 온도에 닿으면
원래대로(보일러도) / 누가 바꾸면 손 뗌 / 명령이 안 먹으면 3번 다시 / 제외 방 / 그냥 난방 중인 방은 안 건드림 /
다시 시작해도 되돌림 / 0x11 프레임이 ESP32 와 같은 모양.
"""
import json
import os
import struct
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import hub_freeze as hf                                          # noqa: E402

fails = 0


def check(ok, what):
    global fails
    print(("  OK   " if ok else "  FAIL ") + what)
    fails += 0 if ok else 1


class Clock:
    t = 1000.0

    def __call__(self):
        return self.t


class Core:
    def __init__(self):
        self.devs, self.cmds, self.emitted = [], [], []

    def snapshot(self):
        return list(self.devs)

    def command(self, text):
        self.cmds.append(text)

    def emit(self, cmd, data):
        self.emitted.append((cmd, data))


def rooms(z1, z2=(0x81, 21, 22), living=(0x81, 22, 23)):
    b = bytearray(54)
    for stat, (st, cur, target) in ((0, z1), (7, z2), (42, living)):
        b[stat], b[stat + 3], b[stat + 4] = st, cur, target
    return bytes(b)


BOILER_OFF = bytes.fromhex("00010000003c041001800fff0000055000000000000000000000000000000000")
WX = json.dumps({"current": {"temperature_2m": -1.2}, "minutely_15": {"temperature_2m": [-1.2, -2.0, 3.0, -6.5, None]}})
WARM = json.dumps({"current": {"temperature_2m": 7.6}, "minutely_15": {"temperature_2m": [7.6, 7.0, 6.8, 6.5, 6.5]}})
SOON = json.dumps({"current": {"temperature_2m": 1.5}, "minutely_15": {"temperature_2m": [1.5, 1.0, 0.5, 0.0, -0.4]}})

print("[날씨]")
check(hf.parse_weather(WX) == (-1.2, -6.5), "지금 -1.2, 1시간 뒤 -6.5 (마지막 숫자, None 건너뜀)")
check(hf.parse_weather('{"current":{"temperature_2m":1},"hourly":{"temperature_2m":[1]}}') is None, "15분 예보 없음 → None")
check(hf.parse_weather('{"error":true}') is None, "오류 응답 → None")

tmp = tempfile.mkdtemp()
env = {"FREEZE": "1", "FREEZE_LAT": "37.5", "FREEZE_LON": "127.0"}


def make(weather=WX, e=env):
    core, clk = Core(), Clock()
    fz = hf.Freeze(core, tmp, log=lambda *a: None, env=e, fetch=lambda: weather, clock=clk)
    return core, clk, fz


print("[보호 → 되돌림]")
if os.path.exists(os.path.join(tmp, "freeze.json")):
    os.remove(os.path.join(tmp, "freeze.json"))
core, clk, fz = make()
fz.fetch_weather()
check(fz.freezing(), "최저 -6.5 → 영하")
core.devs = [(6, "a1b2c3", BOILER_OFF, True), (9, "d4e5f6", rooms((0x81, 5, 22)), True)]
fz.control()
check(core.cmds == ["f06@a1b2c3 80=1", "f06@a1b2c3 b1=1", "f09@d4e5f6 a0=1,b1=1", "f09@d4e5f6 a0=1,d4=0A"],
      "꺼진 방1 5°C → 보일러 깨우고 켜고 10°C: " + str(core.cmds))
check(fz.state_json()["protecting"][0]["a0"] == 1, "API: 보호 중 방1")
f = core.emitted[-1][1]
check(core.emitted[-1][0] == 0x11 and f[0] == 7 and struct.unpack_from("<hh", f, 1) == (-120, -650)
      and f[5:8] == bytes([5, 10, 1]) and f[8:] == bytes([9]) + bytes.fromhex("d4e5f6") + bytes([1]), "0x11 프레임")
core.cmds = []
core.devs = [(6, "a1b2c3", bytes.fromhex("10110000003c041001800fff0000055000000000000000000000000000000000"), True),
             (9, "d4e5f6", rooms((0x43, 7, 10)), True)]
fz.control()
check(core.cmds == [], "보호 중 7°C → 그대로(조절기가 지킴)")
core.devs[1] = (9, "d4e5f6", rooms((0x43, 10, 10)), True)
fz.control()
check(core.cmds == ["f09@d4e5f6 a0=1,d4=16", "f09@d4e5f6 a0=1,b1=0"], "10°C 닿음 → 22°C 로, 끄기: " + str(core.cmds))
core.cmds = []
core.devs[1] = (9, "d4e5f6", rooms((0x81, 10, 22)), True)
fz.control()
check(core.cmds == [], "되돌린 직후엔 보일러를 아직 안 건드림(90초)")
clk.t += 100
fz.control()
check(core.cmds == ["f06@a1b2c3 b1=0", "f06@a1b2c3 80=0"], "보호가 끝나고 켜진 방이 없으면 깨운 보일러를 원래대로: " + str(core.cmds))

print("[누가 바꿈 / 안 먹음 / 제외 / 그냥 난방 / 영상]")
core, clk, fz = make()
fz.fetch_weather()
core.devs = [(9, "d4e5f6", rooms((0x11, 4, 22)), True)]                   # 꺼진 외출 방
fz.control()
check(core.cmds == ["f09@d4e5f6 a0=1,b3=0", "f09@d4e5f6 a0=1,b1=1", "f09@d4e5f6 a0=1,d4=0A"], "외출 방: 외출 풀고 켜고 10°C")
core.cmds = []
core.devs = [(9, "d4e5f6", rooms((0x43, 4, 24)), True)]                   # 누가 24°C 로
clk.t += 200
fz.control()
check(core.cmds == [] and not fz.recs, "누가 바꿈 → 손 뗌(되돌리지 않음)")
core.devs = [(9, "d4e5f6", rooms((0x81, 4, 22)), True)]
fz.control()
check(core.cmds == [], "누가 바꾼 뒤 그 사람이 꺼도 1시간은 다시 개입 안 함")
clk.t += 3600
fz.control()
core.cmds = []
for i in range(4):
    clk.t += 200
    fz.control()
check(len([c for c in core.cmds if c.endswith("b1=1")]) == 3 and not fz.recs, "명령이 안 먹으면 3번 다시 보내고 그만둠")
core.cmds = []
clk.t += 600
fz.control()
check(core.cmds == [] and not fz.recs, "그만둔 방은 1시간 동안 다시 개입하지 않음")
clk.t += 3600
fz.control()
check(core.cmds and fz.recs, "1시간 뒤엔 다시 보호")
devs_now = core.devs[0]
core.cmds = []
core.devs = [(9, "d4e5f6", rooms((0x01, devs_now[2][3], 10)), True)]   # 켜기는 되돌아가고 설정만 10°C 로 남음(12-03 실측)
for i in range(4):
    clk.t += 200
    fz.control()
check(len([c for c in core.cmds if c.endswith("b1=1")]) == 3 and "f09@d4e5f6 a0=1,d4=16" in core.cmds and not fz.recs,
      "반만 먹음(모드 그대로·설정만 10°C) → 안 먹음으로 다시 보내고, 그만둘 때 설정을 22°C 로: " + str(core.cmds))
core, clk, fz = make(e=dict(env, FREEZE_EXCLUDE="d4e5f6-1"))
fz.fetch_weather()
core.devs = [(9, "d4e5f6", rooms((0x81, 3, 22)), True)]
fz.control()
check(core.cmds == [], "제외한 방 → 안 함")
core, clk, fz = make()
fz.fetch_weather()
core.devs = [(9, "d4e5f6", rooms((0x43, 3, 22)), True)]
fz.control()
check(core.cmds == [], "그냥 난방 중인 방 → 안 건드림")
core, clk, fz = make(weather=WARM)
fz.fetch_weather()
core.devs = [(9, "d4e5f6", rooms((0x81, 3, 22)), True)]
fz.control()
check(core.cmds == [] and not fz.freezing(), "영상인 날 → 안 함")
core, clk, fz = make(weather=SOON)
fz.fetch_weather()
check(fz.freezing(), "지금 1.5°C 라도 1시간 뒤 −0.4°C → 영하로 봄")
clk.t += 3601
check(fz.freezing() and fz.frame()[0] & 4 == 0, "1시간 넘게 묵으면 모름 → 영하로 침")
core, clk, fz = make(weather="oops")
fz.fetch_weather()
check(fz.freezing() and fz.wx_err, "날씨 못 받음 → 영하로 침")

print("[다시 시작]")
for fn in os.listdir(tmp):
    os.remove(os.path.join(tmp, fn))
core, clk, fz = make()
fz.fetch_weather()
core.devs = [(9, "d4e5f6", rooms((0x81, 5, 22)), True)]
fz.control()
core2, clk2, fz2 = make()
check(len(fz2.recs) == 1 and fz2.recs[0]["target"] == 22, "보호 기록이 파일에 남음")
fz2.fetch_weather()
core2.devs = [(9, "d4e5f6", rooms((0x43, 11, 10)), True)]
fz2.control()
check(core2.cmds == ["f09@d4e5f6 a0=1,d4=16", "f09@d4e5f6 a0=1,b1=0"], "다시 시작한 뒤에도 원래대로 되돌림")

print(f"\n== {'통과' if not fails else '실패'} ({fails} 실패) ==")
sys.exit(1 if fails else 0)
