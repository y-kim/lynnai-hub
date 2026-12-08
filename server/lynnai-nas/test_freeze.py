#!/usr/bin/env python3
"""동파 방지 시험(Freeze 만, 네트워크 없음 — 날씨·시계·코어는 가짜).

    python3 test_freeze.py

확인하는 것: 날씨 해석 / 영하·모름이면 보호, 영상이면 안 함 / 꺼진 방 → 켜고 10°C(보일러 깨움) / 보호 온도에 닿으면
원래대로(보일러도) / 누가 바꾸면 손 뗌 / 명령이 안 먹으면 3번 다시 / 제외 방 / 그냥 난방 중인 방은 안 건드림 /
다시 시작해도 되돌림 / 0x11 프레임이 ESP32 와 같은 모양(방 목록 뒤 바깥 조건 한 바이트) / 바깥 조건(FREEZE_OUT·
freeze_out, 30 = 늘).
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
env = {"FREEZE": "1", "HUB_LAT": "37.5", "HUB_LON": "127.0"}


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
      and f[5:8] == bytes([5, 10, 1]) and f[8:13] == bytes([9]) + bytes.fromhex("d4e5f6") + bytes([1])
      and f[13:] == bytes([0]), "0x11 프레임(방 목록 뒤 바깥 조건 0)")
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

# 허브 위치: 새 이름 HUB_LAT/HUB_LON, 예전 이름 FREEZE_LAT/FREEZE_LON 도 받는다(새 이름이 먼저)
_, _, fz_old = make(e={"FREEZE_LAT": "35.1", "FREEZE_LON": "129.0"})
check((fz_old.lat, fz_old.lon) == (35.1, 129.0), "예전 이름 FREEZE_LAT/FREEZE_LON 도 위치로")
_, _, fz_both = make(e={"HUB_LAT": "37.5", "HUB_LON": "127.0", "FREEZE_LAT": "1", "FREEZE_LON": "2"})
check((fz_both.lat, fz_both.lon) == (37.5, 127.0), "HUB_LAT/HUB_LON 이 먼저")

print("[스마트홈에서 설정 바꾸기] hub freeze_en·freeze_on·freeze_set — 검사·저장(환경변수보다 먼저)·0x11 다시")
tmp3 = tempfile.mkdtemp()


def make3(e):
    c, k = Core(), Clock()
    return c, hf.Freeze(c, tmp3, log=lambda *a: None, env=e, fetch=lambda: WARM, clock=k)


core3, fz3 = make3({"HUB_LAT": "37.5", "HUB_LON": "127.0"})
check(not fz3.enabled and (fz3.on_c, fz3.set_c) == (5, 10), "환경변수 기본: 꺼짐 · 5/10")
check(fz3.request("fallback=1") is False and core3.emitted == [], "다른 hub 요청은 우리 것 아님(hub_proxy 로)")
check(fz3.request("freeze_en=1") is True and fz3.enabled, "freeze_en=1 → 켜짐")
check(core3.emitted and core3.emitted[-1][0] == 0x11 and core3.emitted[-1][1][0] & 1, "바꾼 뒤 0x11(켜짐 비트)")
fz3.request("freeze_on=7")
fz3.request("freeze_set=13")
check((fz3.on_c, fz3.set_c) == (7, 13) and core3.emitted[-1][1][5:7] == bytes([7, 13]), "개입 7 · 보호 13 → 0x11 에도")
n = len(core3.emitted)
fz3.request("freeze_on=12")                                              # 13 < 12 + 2
check(fz3.on_c == 7 and len(core3.emitted) == n + 1 and core3.emitted[-1][1][5] == 7, "보호 < 개입 + 2 → 거절, 그래도 0x11 다시(옛 값)")
fz3.request("freeze_set=8")                                              # 8 < 7 + 2
check(fz3.set_c == 13, "보호 8 < 개입 7 + 2 → 거절")
fz3.request("freeze_on=0"); fz3.request("freeze_on=16"); fz3.request("freeze_set=26"); fz3.request("freeze_set=4")
fz3.request("freeze_on=x"); fz3.request("freeze_en=2")
check((fz3.enabled, fz3.on_c, fz3.set_c) == (True, 7, 13), "범위 밖·숫자 아님·0/1 아님 → 모두 거절")
fz3.request("freeze_on=11")
check(fz3.on_c == 11, "보호 13 = 개입 11 + 2 → 받아들임")
saved = json.load(open(os.path.join(tmp3, "freeze.json")))
check(saved.get("settings") == {"enabled": True, "on_c": 11, "set_c": 13, "out_c": 0}, "freeze.json 에 settings 저장: " + str(saved.get("settings")))
_, fz3b = make3({"FREEZE": "", "FREEZE_ON": "5", "FREEZE_SET": "10", "HUB_LAT": "37.5", "HUB_LON": "127.0"})
check((fz3b.enabled, fz3b.on_c, fz3b.set_c) == (True, 11, 13), "다시 시작: 저장한 설정이 환경변수보다 먼저")
fz3b.request("freeze_en=0")
_, fz3c = make3({"FREEZE": "1"})
check(fz3c.enabled is False and fz3c.on_c == 11, "끈 것도 남음(FREEZE=1 이어도 꺼짐)")
core4, fz4 = make3({"FREEZE": ""})                                       # 위치 없음(NAS 에는 실외 센서도 없음)
fz4.request("freeze_en=1")
check(not fz4.enabled and core4.emitted[-1][1][0] & 1 == 0, "허브 위치가 없으면 켜기 거절, 0x11 은 다시(꺼짐)")
fz4.request("freeze_en=0")
check(not fz4.enabled, "위치가 없어도 끄기는 됨")
os.remove(os.path.join(tmp3, "freeze.json"))
_, fz5 = make3({"FREEZE": "1", "FREEZE_ON": "6", "FREEZE_SET": "12"})
check((fz5.enabled, fz5.on_c, fz5.set_c) == (True, 6, 12), "settings 가 없으면 환경변수 그대로")

print("[바깥 조건] FREEZE_OUT·hub freeze_out(−30~30, 30 = 바깥과 상관없이) — 판단·0x11 끝 바이트·저장")
tmp6 = tempfile.mkdtemp()


def make6(e, weather=WARM):
    c, k = Core(), Clock()
    return c, k, hf.Freeze(c, tmp6, log=lambda *a: None, env=e, fetch=lambda: weather, clock=k)


core6, clk6, fz6 = make6(dict(env, FREEZE_OUT="7"))                     # 바깥 7.6·1시간 뒤 6.5°C
fz6.fetch_weather()
check(fz6.out_c == 7 and fz6.freezing(), "바깥 조건 7°C: 낮은 쪽 6.5 ≤ 7 → 보호 가능")
check(fz6.frame()[-1] == 7 and fz6.frame()[0] & 2 and fz6.state_json()["outdoor_c"] == 7, "0x11 끝 바이트 7 · 비트 2 · API outdoor_c")
core6.devs = [(9, "d4e5f6", rooms((0x81, 3, 22)), True)]
fz6.control()
check(fz6.recs and "f09@d4e5f6 a0=1,b1=1" in core6.cmds, "바깥 조건 맞음 → 영상이어도 보호")
_, _, fz6b = make6(dict(env, FREEZE_OUT="6"))
fz6b.fetch_weather()
check(not fz6b.freezing() and not fz6b.frame()[0] & 2, "바깥 조건 6°C: 6.5 > 6 → 쉼")
_, _, fz6c = make6(dict(env, FREEZE_OUT="-5"), weather=WX)               # 최저 −6.5
fz6c.fetch_weather()
check(fz6c.freezing() and struct.unpack_from("<b", fz6c.frame(), len(fz6c.frame()) - 1)[0] == -5, "바깥 조건 −5: −6.5 ≤ −5, 끝 바이트 s8 −5")
_, clk6d, fz6d = make6({"FREEZE": "1", "FREEZE_OUT": "30"})              # 위치 없음
check(fz6d.freezing() and fz6d.frame()[-1] == 30, "30 = 바깥과 상관없이(날씨 없어도) 늘 보호 가능")
_, _, fz6e = make6(dict(env, FREEZE_OUT="30"))
fz6e.fetch_weather()
check(fz6e.freezing(), "30 이면 바깥 7.6°C 라도 보호 가능")
for bad in ("31", "-31", "x"):
    _, _, fzb = make6({"FREEZE_OUT": bad})
    check(fzb.out_c == 0, f"FREEZE_OUT={bad} → 기본값 0")
core7, _, fz7 = make6({"FREEZE": ""})                                     # 위치 없음
fz7.request("freeze_en=1")
check(not fz7.enabled, "위치 없고 바깥 조건 0 → 켜기 거절")
check(fz7.request("freeze_out=30") is True and fz7.out_c == 30 and core7.emitted[-1][1][-1] == 30, "freeze_out=30 → 0x11 끝 바이트 30")
fz7.request("freeze_en=1")
check(fz7.enabled, "바깥 조건 30 이면 위치 없이도 켜기 받아들임")
fz7.request("freeze_out=-31"); fz7.request("freeze_out=31"); fz7.request("freeze_out=x")
check(fz7.out_c == 30, "바깥 조건 범위 밖·숫자 아님 → 거절")
fz7.request("freeze_out=-30")
check(fz7.out_c == -30 and core7.emitted[-1][1][-1] == 0xE2, "freeze_out=-30 → s8 0xE2")
saved7 = json.load(open(os.path.join(tmp6, "freeze.json")))
check(saved7["settings"]["out_c"] == -30, "바깥 조건도 settings 에 저장")
_, _, fz7b = make6({"FREEZE_OUT": "4"})
check(fz7b.out_c == -30, "다시 시작: 저장한 바깥 조건이 FREEZE_OUT 보다 먼저")
with open(os.path.join(tmp6, "freeze.json"), "w") as fh:
    json.dump({"recs": [], "woke": None, "settings": {"enabled": True, "on_c": 5, "set_c": 10}}, fh)
_, _, fz7c = make6({"FREEZE_OUT": "3"})
check(fz7c.out_c == 3 and fz7c.enabled, "바깥 조건이 없는 옛 settings → FREEZE_OUT 값, 나머지는 settings")

print(f"\n== {'통과' if not fails else '실패'} ({fails} 실패) ==")
sys.exit(1 if fails else 0)
