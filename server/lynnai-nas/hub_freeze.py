"""
hub_freeze.py (대응 ESP32: hub_freeze.c · hub_freeze_calc.h) -- 동파 방지. ESP32 와 같은 판단·명령·업링크(0x11).

바깥이 영하일 때(Open-Meteo: 지금이나 1시간 뒤 기온 ≤ 0°C. 날씨를 못 받거나 1시간 넘게 묵으면 영하로 친다)
방 온도가 개입 온도(기본 5°C) 이하로 떨어지면 그 방(꺼짐·외출·예약·시간 난방)을 보호 온도(기본 10°C)로 난방하고,
닿으면 원래 상태로 되돌린다. 그 사이 누가 방을 바꾸면 손을 뗀다. 그냥 '난방 N°C' 인 방은 건드리지 않는다.
보호 때문에 깨운 보일러는 보호가 다 끝나고 켜진 방이 없으면 원래대로(꺼짐).

설정(ESP32 는 관리 화면, NAS 는 환경변수): FREEZE=1 · FREEZE_LAT · FREEZE_LON(위치 — 소수 첫째 자리만 보냄) ·
FREEZE_ON(개입 °C, 1~15) · FREEZE_SET(보호 °C, 5~25, 개입보다 2 이상) · FREEZE_EXCLUDE("aabbcc-1,ddeeff-7" 조절기 MAC끝3-a0).
보호 중인 방·깨운 보일러는 DATA_DIR/freeze.json 에 남겨 다시 시작해도 되돌린다.
"""
import json
import os
import threading
import time
import urllib.request

CMD_FREEZE = 0x11
FZ_ON, FZ_TIME, FZ_RESV, FZ_OUT = 0x02, 0x04, 0x08, 0x10
FZ_MODES = FZ_ON | FZ_TIME | FZ_RESV | FZ_OUT
CHECK_S, WX_EVERY_S, WX_RETRY_S, WX_STALE_S = 30, 900, 300, 3600
SETTLE_S, RESTORE_GAP_S, MAX_TRIES, MAX_REC = 180, 90, 3, 14
HOLD_S = 3600              # 손을 뗀 방(누가 바꿈·명령이 안 먹음)은 이만큼 다시 개입하지 않는다(사용자와 싸우지 않게)
NONE16 = 0x7FFF


# ---------------------------------------------------------------- 판단·명령(hub_freeze_calc.h 와 같다)

def stat_at(a0):
    return (a0 - 1) * 7


def plain_heating(st):
    return (st & FZ_MODES) == FZ_ON


def should_protect(st, cur, on_c, freezing, excluded):
    return bool(freezing and not excluded and (st & 0x01) and not plain_heating(st) and cur <= on_c)


KEEP, UNCHANGED, CHANGED = 0, 1, 2


def check(st, target, orig_st, orig_target, set_c):
    if plain_heating(st) and target == set_c:
        return KEEP
    # 모드는 원래대로인데 설정만 보호 온도 = 반만 먹음(제어기가 켜기를 1초 뒤 되돌린 일, 2026-12-03) → 안 먹음으로 친다
    if (st & FZ_MODES) == (orig_st & FZ_MODES) and target in (orig_target, set_c):
        return UNCHANGED
    return CHANGED


def protect_cmds(mac, a0, st, target, set_c):
    out = []
    if st & FZ_OUT:
        out.append(f"f09@{mac} a0={a0},b3=0")
    if st & FZ_RESV:
        out.append(f"f09@{mac} a0={a0},96=0")
    if not st & FZ_ON:
        out.append(f"f09@{mac} a0={a0},b1=1")
    if st & FZ_TIME:
        out.append(f"f09@{mac} a0={a0},b4=0")
    if target != set_c:
        out.append(f"f09@{mac} a0={a0},d4={set_c:02X}")
    return out


def restore_cmds(mac, a0, orig_st, orig_target, resv, set_c):
    out = []
    if orig_target != set_c and 5 <= orig_target <= 40:
        out.append(f"f09@{mac} a0={a0},d4={orig_target:02X}")
    if not orig_st & FZ_ON:
        if orig_st & FZ_OUT:
            out.append(f"f09@{mac} a0={a0},b3=1")
        out.append(f"f09@{mac} a0={a0},b1=0")
        return out
    if orig_st & FZ_TIME:
        out.append(f"f09@{mac} a0={a0},b4=1")
    if orig_st & FZ_RESV:
        out.append(f"f09@{mac} a0={a0},96=1,97={resv if 1 <= resv <= 24 else 1:02x}")
    if orig_st & FZ_OUT:
        out.append(f"f09@{mac} a0={a0},b3=1")
    return out


def parse_weather(body):
    """Open-Meteo 응답 → (지금, 1시간 뒤). 1시간 뒤 = 15분 단위 예보(지금 칸부터 5칸)의 마지막 값. 못 읽으면 None."""
    try:
        d = json.loads(body)
        now = float(d["current"]["temperature_2m"])
        q = [float(x) for x in d["minutely_15"]["temperature_2m"] if x is not None]
    except (ValueError, KeyError, TypeError):
        return None
    if not q:
        return None
    return now, q[-1]


def _nib(b, i):
    return b[i // 2] & 0xF if i % 2 else b[i // 2] >> 4


# ---------------------------------------------------------------- 실행

class Freeze:
    def __init__(self, core, data_dir, log=print, env=os.environ, fetch=None, clock=time.monotonic):
        self.core, self.log, self.clock = core, log, clock
        self.path = os.path.join(data_dir, "freeze.json") if data_dir else None
        self.enabled = env.get("FREEZE", "") not in ("", "0")
        self.lat = self.lon = None
        try:
            if env.get("FREEZE_LAT", "").strip() and env.get("FREEZE_LON", "").strip():
                self.lat, self.lon = float(env["FREEZE_LAT"]), float(env["FREEZE_LON"])
        except ValueError:
            log("[freeze] FREEZE_LAT/FREEZE_LON 이 숫자가 아님 — 날씨 없이(영하로 침)")
        self.on_c = int(env.get("FREEZE_ON", "5") or 5)
        self.set_c = int(env.get("FREEZE_SET", "10") or 10)
        if not (1 <= self.on_c <= 15 and 5 <= self.set_c <= 25 and self.set_c >= self.on_c + 2):
            log(f"[freeze] FREEZE_ON={self.on_c}·FREEZE_SET={self.set_c} 범위 밖 — 기본값 5·10")
            self.on_c, self.set_c = 5, 10
        self.excluded = set()
        for item in env.get("FREEZE_EXCLUDE", "").replace(" ", "").split(","):
            if "-" in item:
                mac, a0 = item.split("-", 1)
                if len(mac) == 6 and a0.isdigit():
                    self.excluded.add((mac.lower(), int(a0)))
        self.fetch = fetch or self._fetch_open_meteo
        self.recs = []            # {"mac","a0","st","target","resv","tries","t"}
        self.woke = None          # {"mac", "bits"} 1 전원 2 난방
        self.last_restore = -1e9
        self.hold = {}            # (mac, a0) -> 이때까지 다시 개입하지 않음
        self.wx = None            # (지금, 최저, 받은 때)
        self.wx_err = ""
        self.wx_next = 0.0
        self.sent = None
        self.lock = threading.Lock()
        self._load()

    # ---- 저장 ----
    def _load(self):
        if not self.path or not os.path.exists(self.path):
            return
        try:
            with open(self.path) as f:
                d = json.load(f)
            now = self.clock()
            self.recs = [dict(r, t=now) for r in d.get("recs", [])][:MAX_REC]
            self.woke = d.get("woke")
        except (OSError, ValueError) as e:
            self.log(f"[freeze] {self.path} 읽기 실패: {e}")

    def _save(self):
        if not self.path:
            return
        tmp = self.path + ".tmp"
        with open(tmp, "w") as f:
            json.dump({"recs": [{k: v for k, v in r.items() if k != "t"} for r in self.recs], "woke": self.woke}, f)
        os.replace(tmp, self.path)

    # ---- 날씨 ----
    def _fetch_open_meteo(self):
        url = ("https://api.open-meteo.com/v1/forecast?latitude=%.1f&longitude=%.1f&current=temperature_2m"
               "&minutely_15=temperature_2m&forecast_minutely_15=5&timezone=UTC" % (self.lat, self.lon))
        with urllib.request.urlopen(url, timeout=15) as r:
            return r.read(8192).decode("utf-8", "replace")

    def fetch_weather(self):
        now = self.clock()
        if self.lat is None:
            self.wx_err, self.wx_next = "위치(FREEZE_LAT/FREEZE_LON)가 없음", now + WX_RETRY_S
            return
        try:
            got = parse_weather(self.fetch())
        except Exception as e:                                  # 네트워크·TLS 오류
            got, self.wx_err = None, f"날씨를 받지 못함: {e}"[:60]
        with self.lock:
            if got:
                self.wx, self.wx_err, self.wx_next = (got[0], got[1], now), "", now + WX_EVERY_S
                self.log(f"[freeze] 바깥 {got[0]:.1f}°C, 1시간 뒤 {got[1]:.1f}°C")
            else:
                self.wx_err = self.wx_err or "날씨 응답을 읽지 못함"
                self.wx_next = now + WX_RETRY_S

    def freezing(self, now=None):
        now = self.clock() if now is None else now
        if not self.wx or now - self.wx[2] > WX_STALE_S:
            return True                                         # 모르면 영하로(동파를 놓치지 않게)
        return min(self.wx[0], self.wx[1]) <= 0.0           # 지금과 1시간 뒤 중 낮은 쪽

    # ---- 살피기 ----
    def control(self):
        now = self.clock()
        devs = self.core.snapshot()                             # [(kind, mac_hex, blob, linked)]
        boilers = [d for d in devs if d[0] == 6]
        boiler = boilers[0] if len(boilers) == 1 else None
        cmds, changed = [], False
        with self.lock:
            frz = self.freezing(now)
            for r in list(self.recs):
                d = next((x for x in devs if x[0] == 9 and x[1] == r["mac"]), None)
                if not d or not d[3]:
                    continue
                blob, sa = d[2], stat_at(r["a0"])
                if sa + 4 >= len(blob) or not blob[sa] & 0x01:
                    self.recs.remove(r)
                    changed = True
                    continue
                st, cur, target = blob[sa], blob[sa + 3], blob[sa + 4]
                seen = check(st, target, r["st"], r["target"], self.set_c)
                if seen == KEEP and (cur >= self.set_c or not self.enabled):
                    cmds += restore_cmds(r["mac"], r["a0"], r["st"], r["target"], r["resv"], self.set_c)
                    self.log(f"[freeze] 되돌림 {r['mac']} 방{r['a0']} ({cur}°C)")
                    self.recs.remove(r)
                    self.last_restore = now
                    changed = True
                elif seen == KEEP or now - r["t"] < SETTLE_S:
                    pass
                elif seen == UNCHANGED and self.enabled and r["tries"] < MAX_TRIES:
                    cmds += protect_cmds(r["mac"], r["a0"], st, target, self.set_c)
                    r["tries"] += 1
                    r["t"] = now
                    changed = True
                else:
                    if seen == UNCHANGED and target != r["target"] and 5 <= r["target"] <= 40:
                        cmds.append(f"f09@{r['mac']} a0={r['a0']},d4={r['target']:02X}")   # 설정만 남았으면 원래대로
                    self.log(f"[freeze] {'명령이 안 먹어 그만둠' if seen == UNCHANGED else '사용자가 바꿈 — 손 뗌'} "
                             f"{r['mac']} 방{r['a0']} — {HOLD_S // 60}분 동안 다시 개입하지 않음")
                    self.recs.remove(r)
                    self.hold[(r["mac"], r["a0"])] = now + HOLD_S
                    changed = True
            for kind, mac, blob, linked in devs:
                if not (self.enabled and frz) or kind != 9 or not linked:
                    continue
                for a0 in range(1, 8):
                    sa = stat_at(a0)
                    if sa + 4 >= len(blob) or len(self.recs) >= MAX_REC:
                        continue
                    if any(r["mac"] == mac and r["a0"] == a0 for r in self.recs) or self.hold.get((mac, a0), 0) > now:
                        continue
                    st, cur, target = blob[sa], blob[sa + 3], blob[sa + 4]
                    if not should_protect(st, cur, self.on_c, frz, (mac, a0) in self.excluded):
                        continue
                    if boiler and boiler[3] and len(boiler[2]) >= 8:
                        power, heat = _nib(boiler[2], 0) == 1, _nib(boiler[2], 2) == 1
                        if not power or not heat:
                            bits = (self.woke or {}).get("bits", 0) | (0 if power else 1) | (0 if heat else 2)
                            self.woke = {"mac": boiler[1], "bits": bits}
                        if not power:
                            cmds.append(f"f06@{boiler[1]} 80=1")
                        if not heat:
                            cmds.append(f"f06@{boiler[1]} b1=1")
                    cmds += protect_cmds(mac, a0, st, target, self.set_c)
                    self.recs.append({"mac": mac, "a0": a0, "st": st, "target": target, "resv": blob[sa + 1],
                                      "tries": 0, "t": now})
                    self.log(f"[freeze] 보호 시작 {mac} 방{a0}: {cur}°C ≤ {self.on_c}°C")
                    changed = True
            if not self.recs and self.woke and now - self.last_restore >= RESTORE_GAP_S:
                any_on = any((blob[stat_at(a0)] & 0x03) == 0x03 for kind, _, blob, _ in devs if kind == 9
                             for a0 in range(1, 8) if stat_at(a0) < len(blob))
                b = next((x for x in devs if x[0] == 6 and x[1] == self.woke["mac"]), None)
                if not any_on and b and b[3]:
                    if self.woke["bits"] & 2:
                        cmds.append(f"f06@{self.woke['mac']} b1=0")
                    if self.woke["bits"] & 1:
                        cmds.append(f"f06@{self.woke['mac']} 80=0")
                if any_on or (b and b[3]):
                    self.woke = None
                    changed = True
            if changed:
                self._save()
        for c in cmds:
            self.log(f"[freeze] → {c}")
            self.core.command(c)
        if changed:
            self.send()

    # ---- 스마트홈 쪽(0x11) ----
    def frame(self):
        now = self.clock()
        with self.lock:
            fresh = self.wx and now - self.wx[2] <= WX_STALE_S
            wn, wm = (round(self.wx[0] * 100), round(self.wx[1] * 100)) if fresh else (NONE16, NONE16)
            flags = (1 if self.enabled else 0) | (2 if self.freezing(now) else 0) | (4 if fresh else 0)
            b = bytearray([flags]) + wn.to_bytes(2, "little", signed=True) + wm.to_bytes(2, "little", signed=True)
            b += bytes([self.on_c, self.set_c, len(self.recs)])
            for r in self.recs:
                b += bytes([9]) + bytes.fromhex(r["mac"]) + bytes([r["a0"]])
        return bytes(b)

    def send(self, force=False):
        f = self.frame()
        if force or f != self.sent:
            self.sent = f
            self.core.emit(CMD_FREEZE, f)

    def state_json(self):
        now = self.clock()
        with self.lock:
            fresh = self.wx and now - self.wx[2] <= WX_STALE_S
            return {
                "test": False, "enabled": self.enabled, "freezing": self.freezing(now),
                "outdoor": round(self.wx[0], 1) if fresh else None, "outdoor_1h": round(self.wx[1], 1) if fresh else None,
                "weather_age_s": int(now - self.wx[2]) if self.wx else None, "weather_err": self.wx_err,
                "on_c": self.on_c, "set_c": self.set_c, "located": self.lat is not None, "excluded": len(self.excluded),
                "protecting": [{"mac": r["mac"], "a0": r["a0"], "orig_stat": r["st"], "orig_target": r["target"],
                                "tries": r["tries"], "since_s": int(now - r["t"])} for r in self.recs],
            }

    def metrics(self):
        now = self.clock()
        with self.lock:
            L = [f"# TYPE lynnai_freeze_enabled gauge\nlynnai_freeze_enabled {int(self.enabled)}",
                 f"# TYPE lynnai_freeze_protecting gauge\nlynnai_freeze_protecting {len(self.recs)}",
                 f"# TYPE lynnai_freeze_freezing gauge\nlynnai_freeze_freezing {int(self.freezing(now))}"]
            if self.wx and now - self.wx[2] <= WX_STALE_S:
                L += [f"# TYPE lynnai_outdoor_celsius gauge\nlynnai_outdoor_celsius {self.wx[0]:.1f}",
                      f"# TYPE lynnai_outdoor_1h_celsius gauge\nlynnai_outdoor_1h_celsius {self.wx[1]:.1f}"]
        return L

    def start(self):
        def loop():
            time.sleep(20)
            last = 0.0
            while True:
                try:
                    if self.lat is not None and self.clock() >= self.wx_next:   # 위치만 있으면 꺼져 있어도(저온 경고의 바깥 조건)
                        self.fetch_weather()
                    if self.enabled or self.recs or self.woke:
                        self.control()
                    if self.clock() - last >= 300:
                        self.send(force=True)
                        last = self.clock()
                except Exception as e:
                    self.log(f"[freeze] 오류: {e}")
                time.sleep(CHECK_S)
        threading.Thread(target=loop, daemon=True).start()
