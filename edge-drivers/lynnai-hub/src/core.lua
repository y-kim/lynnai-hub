-- LYNNAI 허브 공통 로직(Zigbee 드라이버와 LAN 드라이버가 같이 쓴다).
--
-- 허브(ESP32/NAS)는 보일러(f06)·각방 조절기(f09)의 클라우드 연결을 중계하면서 상태를 엿보고 아래로 보낸다.
-- 기기는 종류(f06/f09)가 아니라 MAC 끝 3바이트(instance, 6 hex)로 식별한다 → 보일러 N대·써머스탯 N개.
--   허브 → ST  0x01 상태 [종류 6|9][MAC끝3(3B)][70 상태 블롭]
--              0x02 연결 ([종류][MAC끝3]) * n  (목록에 없으면 오프라인)
--              0x03 온습도 int16 x2(+ 기압 u16 1/10 hPa — 허브 v1.4~)   0x04 가스 u32 x5   0x05 플러그인 비트(+고장 비트)   0x06 노출 u32
--              0x0f 이번 청구 기간 가스 [기준][L u32][원 u32] → 보일러 카드 '가스 요금'
--   ST → 허브  0x00 명령 "f06@<mac> b1=1" / "f09@<mac> a0=7,d4=10" / "refresh" (여러 개는 ";")
--               "hub mode=proxy" / "hub mode=standalone" (허브의 동작 모드 — 이것만 단독으로 보낸다)
--
-- 자식 기기 키: 보일러 = "b"..mac, 존 = "t"..mac.."_"..slot. 센서는 "room"/"gas"/"water"/"outdoor"(허브 1개당 하나).
-- 짝(어느 f09가 어느 f06에 붙나)은 1단계에선 '보일러가 하나뿐이면 암묵 연동'. 2단계에서 관리 화면 수동 지정.
local capabilities = require "st.capabilities"
local log = require "log"

local CMD_STATE, CMD_LINKS, CMD_ROOM, CMD_GAS, CMD_PLUGINS, CMD_EXPOSE, CMD_PAIRS = 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07
local CMD_FORGET = 0x08
local CMD_TARIFF = 0x09
local CMD_MODE = 0x0b
local CMD_BOILCFG = 0x0c   -- 보일러 설정: [온수 예열 자동 끄기(분, 0 = 무제한)]. 바꾸기는 "hub preoff=<분>"
local CMD_ALIVE = 0x0a
local CMD_MODELS = 0x0d   -- 모델코드: ([종류][MAC끝3][모델코드 1바이트]) * n — 온수·난방수 온도 표를 고른다(허브 v0.8~)
local CMD_LABELS = 0x0e   -- 허브 라벨: ([종류][MAC끝3][len][UTF-8 라벨]) * n — 그 기기를 품은 허브 라벨("1층"/"2층"). 방 이름 앞에 붙인다(허브 v0.9~)
local CMD_WATER = 0x10    -- 난방수 온도계: [공급 s16][환수 s16]([실외 s16] 허브 v1.4~) 1/100 °C, 0x7FFF = 그 센서 없음(허브 플러그인 'water', DS18B20)
local CMD_FREEZE = 0x11   -- 동파 방지: [비트 1 켜짐 2 바깥 조건 맞음(보호 가능) 4 바깥 지금 앎 8 지금 값은 허브의 실외 센서][바깥 지금 s16][바깥 1시간 뒤 s16](1/100 °C, 0x7FFF 모름 — 따로따로)[개입 °C][보호 °C][n]([9][MAC끝3][a0])*n[바깥 조건 °C s8, 30 = 늘 — 없으면 0] (허브 v1.4~)
local CMD_BILL = 0x0f     -- 이번 청구 기간 가스: [기준 1 계량기|2 보일러][사용량 L u32][예상 청구액 원 u32], 모르면 [0] — 보일러 카드의 '가스 요금'(허브 v1.0~)
local KIND_F06, KIND_F09 = 6, 9

-- 한 f09 안의 방 슬롯(7바이트, 슬롯 s 는 byte[7s]). 상태 0x02=켜짐, 0x40=난방 중. 명령 선택자 a0=슬롯+1.
-- 기기가 리포트하는 슬롯만 보인다(decode_rooms 가 거른다). 이름은 슬롯(a0)대로 방1~방6/거실.
-- 슬롯 간격 7바이트(stat=base, cur=base+3, set=base+4). z1~z3 은 기존 그대로(기기 안 바뀌게).
local ZONES = {
  z1 = { label = "방1", stat = 0,  cur = 3,  set = 4,  a0 = 1, max = 40, n = 1 },
  z2 = { label = "방2", stat = 7,  cur = 10, set = 11, a0 = 2, max = 40, n = 2 },
  z3 = { label = "거실", stat = 42, cur = 45, set = 46, a0 = 7, max = 40, n = 3 },
  z4 = { label = "방3", stat = 14, cur = 17, set = 18, a0 = 3, max = 40, n = 4 },
  z5 = { label = "방4", stat = 21, cur = 24, set = 25, a0 = 4, max = 40, n = 5 },
  z6 = { label = "방5", stat = 28, cur = 31, set = 32, a0 = 5, max = 40, n = 6 },
  z7 = { label = "방6", stat = 35, cur = 38, set = 39, a0 = 6, max = 40, n = 7 },
}
local ZONE_ORDER = { "z1", "z2", "z3", "z4", "z5", "z6", "z7" }

local SWITCH = {
  power = { pos = 0, code = "80" },
  heat = { pos = 2, code = "b1" },
  hotwater = { pos = 3, code = "d7" },
  preheat = { pos = 5, code = "b6" },
}
-- 외출은 보일러(f06 b3) 가 아니라 각방 조절기의 방마다(f09 a0=<방>,b3=1) — f06 b3 는 실측으로 안 먹힘.
-- 보일러의 '외출' = 그 보일러에 붙은 방 가운데 켜진 방이 모두 외출(update_outing), 외출 명령은 방마다 보낸다(outing_cmds).
-- 꺼진 방은 세지도, 외출을 걸지도 않는다: 꺼진 방에 b3=1 을 보내면 조절기가 그 방을 '켜짐+외출'로 바꾸고, 외출을 풀면
-- 켜진 채 남아 난방이 돈다(2026-11-23 실측).
local SWITCH_COMPONENT = { power = "main", hotwater = "hotwater", preheat = "preheat" }
-- 화면에는 '난방' 스위치와 '외출' 스위치로 나온다(둘 중 하나만 켜짐). 붙은 방이 없는 보일러는 외출 스위치를 내놓지 않는다
-- (외출을 걸 방이 없다 — f06 b3 는 안 먹힘).
local HEAT_MODES = { [0] = "온돌", [1] = "실내" }
-- 온돌 설정: 보일러가 받는 값은 40, 45~60, 65~85(5도 단위). 35 는 받지 않는다(2026-11-23 실측 — 20초 뒤 40 으로 되돌아옴)
local ONDOL_TEMPS = { 40, 45 }
for t = 46, 60 do ONDOL_TEMPS[#ONDOL_TEMPS + 1] = t end
for _, t in ipairs({ 65, 70, 75, 80, 85 }) do ONDOL_TEMPS[#ONDOL_TEMPS + 1] = t end
local ROOM_TEMPS = {}
for t = 5, 40 do ROOM_TEMPS[#ROOM_TEMPS + 1] = t end
-- 온수 설정: 보일러가 받는 값은 35~47, 50, 55, 60 뿐(2026-11-23 실측 — 48·49·51~54 를 보내면 제어기가 20초쯤 그 값을
-- 보여 주다 원래 값으로 되돌린다).
local HW_TEMPS = {}
for t = 35, 47 do HW_TEMPS[#HW_TEMPS + 1] = t end
for _, t in ipairs({ 50, 55, 60 }) do HW_TEMPS[#HW_TEMPS + 1] = t end
local RANGE = { ["온돌"] = { 40, 85 }, ["실내"] = { 5, 40 } }

-- 모델코드별 온도 표 — 린나이 앱(v1.4.2)이 모델코드로 고르는 표와 같다(값은 앱 리소스, 고르는 규칙은 RinnaiUtil).
-- 모델코드는 기기 토픽 rinnai/RK/01/RK/f06/<두 자리>/<MAC> 의 두 자리(우리 집 보일러 23, 각방 03).
-- 허브가 모델코드를 알려 주지 않으면(옛 펌웨어) 위의 실측 표(ONDOL_TEMPS·HW_TEMPS)를 그대로 쓴다 — 23·03 의 표와 같다.
local function list_of(...)
  local out = {}
  for _, part in ipairs({ ... }) do
    if type(part) == "table" then
      for _, v in ipairs(part) do out[#out + 1] = v end
    else
      out[#out + 1] = part
    end
  end
  return out
end
local function span(a, b, step)
  local out = {}
  for v = a, b, step or 1 do out[#out + 1] = v end
  return out
end
local HALF_37_42 = list_of(37, 37.5, 38, 38.5, 39, 39.5, 40, 40.5, 41, 41.5, 42, 42.5)
local TABLES = {
  heat = {                                       -- 온돌(f06 d2)·난방수(f09 d2) 설정
    [22] = ONDOL_TEMPS,                          -- 40, 45~60, 65~85
    [23] = list_of(35, ONDOL_TEMPS),             -- 35, 40, 45~60, 65~85
    [13] = { 40, 45, 47, 50, 52, 55, 57, 60, 65, 70, 75, 80, 85 },
  },
  hw = {                                         -- 온수 설정(d1 + 소수 df). 3·7 은 온도가 아니라 '단'(1~3, 1~7)
    [16] = HW_TEMPS,                             -- 35~47, 50, 55, 60
    [21] = list_of(span(30, 47), 50, 55, 60),
    [22] = list_of(35, 36, HALF_37_42, span(43, 47), 50, 55, 60),
    [27] = list_of(span(30, 36), HALF_37_42, span(43, 47), 50, 55, 60),
    [3] = span(1, 3),
    [7] = span(1, 7),
  },
}
local function code_set(str)
  local t = {}
  for c in str:gmatch("%S+") do t[c] = true end
  return t
end
-- 보일러(f06): 온돌 표 23 인 모델(그 밖은 22), 온수 표(목록에 없으면 앱처럼 3단)
local F06_HEAT23 = code_set("04 05 06 0b 0c 21 24 25 28 29 2b 31 33 35 37 39 40 41 42")
local F06_HW = {}
for c in ("00 01 02 0a 0d 0f 20 23 26 2a 30 32 34 36"):gmatch("%S+") do F06_HW[c] = 16 end
for c in ("03 27 38"):gmatch("%S+") do F06_HW[c] = 22 end
for c in ("04 05 0c 21 25 28 2b 31 33 35 37"):gmatch("%S+") do F06_HW[c] = 21 end
for c in ("06 29 39"):gmatch("%S+") do F06_HW[c] = 27 end
-- 각방(f09): 십의 자리 = 난방수 표(2x → 23, 4x → 13, 그 밖 22), 일의 자리 = 온수 표(십의 자리가 0·2·4 일 때만 1→7 2→22
-- 3→16 4→21 5→27, 그 밖 3단). ff = 온수 전용(난방수 조절 없음).
local F09_HW_ONES = { ["1"] = 7, ["2"] = 22, ["3"] = 16, ["4"] = 21, ["5"] = 27 }

-- 그 기기의 표: { heat = 목록 또는 nil(난방수 조절 없음), hw = 목록, hw_level = 온도가 아니라 단인가, model = 코드 }
local function tables_for(model, kind)
  if not model then return { heat = ONDOL_TEMPS, hw = HW_TEMPS } end
  local heat, hw
  if kind == "f09" then
    local tens, ones = model:sub(1, 1), model:sub(2, 2)
    if model ~= "ff" then heat = tens == "2" and 23 or tens == "4" and 13 or 22 end   -- ff = 난방수 없음(nil)
    hw = (tens == "0" or tens == "2" or tens == "4") and F09_HW_ONES[ones] or 3
  else
    heat = F06_HEAT23[model] and 23 or 22
    hw = F06_HW[model] or 3
  end
  return { heat = heat and TABLES.heat[heat], hw = TABLES.hw[hw], hw_level = hw == 3 or hw == 7, model = model }
end

local status_cap = capabilities["connectbook02461.boilerStatus"]
local room_cap = capabilities["connectbook02461.roomStatus"]
-- 보일러의 조작 항목은 표준 capability 를 쓴다(앱이 표준 항목 전용 모양으로 그린다 — 린나이 공식 연동과 같은 구성):
--   난방 방식 = thermostatMode("ondol" 온돌 / "heat" 실내, 난방수 모드에서는 숨김), 온수 온도 설정 = thermostatWaterHeatingSetpoint
local tm_cap = capabilities.thermostatMode
local hw_cap = capabilities.thermostatWaterHeatingSetpoint
local TM_OF = { ["온돌"] = "ondol", ["실내"] = "heat" }
local cost_cap = capabilities["connectbook02461.gasBill"]
local usage_cap = capabilities["connectbook02461.gasUsed"]     -- 사용량 카드: 24시간 · 1시간 · 이번달
local flow_cap = capabilities["connectbook02461.gasFlowRate"]     -- 지금 유량
local alert_cap = capabilities["connectbook02461.gasAlert"]   -- 사용량 경고(normal/warning) — 루틴 조건용
local bill_cap = capabilities["connectbook02461.boilerGasBill"]   -- 보일러 카드 '가스 요금': 이번달 사용량(글자)·예상 요금(막대)
local signal_cap = capabilities["connectbook02461.gasMeterSignal"]   -- 계량기 신호(normal/noPulse) — 보일러를 쓰는데 펄스 없음

local driver

-- 허브(부모)별 상태. boilers[mac]=해독값, thermos[mac]={z1=..}, online={["6:mac"]=true}
local hubs = {}
local function hub_state(parent)
  hubs[parent.id] = hubs[parent.id] or { boilers = {}, thermos = {}, online = {} }
  return hubs[parent.id]
end

-- 보일러(kind "boiler" = f06, "vboiler" = 각방 조절기만 있는 집의 f09)의 온도 표
local function temps_of(parent, kind, mac)
  local models = hub_state(parent).models or {}
  if kind == "vboiler" then return tables_for(models["9:" .. mac], "f09") end
  return tables_for(models["6:" .. mac], "f06")
end

-- 노출(펌웨어 hub_expose.h). 0x06 = [u32 마스크] + ([종류][MAC끝3][숨김 비트])*n
--   마스크: 종류별 컨트롤(보일러 조절기 1~7, 방 8~10·12 예약) + 허브 칩 온도(11, Zigbee 허브 기기) + 플러그인 기기(29 온습도, 30 가스).
--   숨김 비트(기기별): bit0 = 기기 자신(보일러 조절기), bit1~7 = 온도 조절기의 방 z1~z7(ZONES[id].n)
local ALL_VISIBLE = 0x7FFFFFFF   -- 펌웨어 ALL_BITS 와 같게
local BIT = { power = 1, heat_mode = 2, heat_type = 3, heat_temp = 4, hw = 5, hw_temp = 6, preheat = 7,
  room_on = 8, room_set = 9, room_out = 10, hub_temp = 11, room_resv = 12, boil_bill = 13, water = 28, room = 29, gas = 30 }
local function parse_expose(s, raw)
  s.vis = string.unpack("<I4", raw)
  s.hidden = {}
  for i = 5, #raw - 4, 5 do
    s.hidden[raw:byte(i) .. ":" .. string.format("%02x%02x%02x", raw:byte(i + 1, i + 3))] = raw:byte(i + 4)
  end
end
local function vis_state(parent)
  local s = hub_state(parent)
  if not s.vis then
    local hex = parent:get_field("expose2")          -- 저장해 둔 마지막 0x06(16진) — 재시작 직후에도 같은 노출
    if type(hex) == "string" and #hex >= 8 then
      parse_expose(s, (hex:gsub("..", function(h) return string.char(tonumber(h, 16)) end)))
    else
      s.vis, s.hidden = ALL_VISIBLE, {}
    end
  end
  return s
end
local function visible(parent, bit) return ((vis_state(parent).vis >> bit) & 1) == 1 end
-- 이 기기(sub=0) / 이 방(sub=ZONES[id].n) 을 보이나
local function shown(parent, kind, mac, sub)
  local h = vis_state(parent).hidden[kind .. ":" .. mac] or 0
  return ((h >> sub) & 1) == 0
end

local function is_child(device) return device.parent_assigned_child_key ~= nil end
local function parent_of(device) return is_child(device) and device:get_parent_device() or device end

-- ------------------------------------------------------------------ 기기 키
local ROOM_KEY, GAS_KEY, WATER_KEY, OUTDOOR_KEY = "room", "gas", "water", "outdoor"
local function bkey(mac) return "b" .. mac end
local function vbkey(mac) return "v" .. mac end       -- 가상 보일러(단독 써머스탯용)
local function zkey(mac, id) return "t" .. mac .. "_" .. id end
-- 방이 '미설치'로 보고된 뒤 기기를 지우기까지(그동안은 오프라인). 뺀 방과 방 조절기 전원·배선 문제를 상태만으로는
-- 가를 수 없어 넉넉히 — 지우면 다시 생길 때 기기 ID 가 바뀌어 루틴·씬이 끊긴다(HA 통합 entity.py 와 같은 값)
local ZONE_GONE_S = 24 * 3600

local function parse_key(key)
  local mac = key:match("^b(%x+)$")
  if mac then return "boiler", mac end
  local vmac = key:match("^v(%x+)$")
  if vmac then return "vboiler", vmac end
  local m, id = key:match("^t(%x+)_(z%d)$")
  if m then return "zone", m, id end
  if key == ROOM_KEY or key == GAS_KEY or key == WATER_KEY or key == OUTDOOR_KEY then return key end
end
-- 보일러 명령 대상 토픽 접두어: 실보일러 → f06@, 가상(단독) → 그 써머스탯의 f09@
local function boiler_prefix(kind, mac) return (kind == "vboiler" and "f09@" or "f06@") .. mac end

-- ------------------------------------------------------------------ 해독
local function tohex(s) return (s:gsub(".", function(c) return string.format("%02x", c:byte()) end)) end

local function decode_boiler(blob)
  local raw = tohex(blob)
  if #raw < 32 then return nil end
  local function ch(i) return raw:sub(i + 1, i + 1) end
  local function hx(i, j) return tonumber(raw:sub(i + 1, j), 16) end
  local m = {}
  for k, s in pairs(SWITCH) do m[k] = ch(s.pos) == "1" end
  m.heat_mode = HEAT_MODES[ch(7) == "1" and 1 or 0]
  m.hw_set = hx(10, 12)
  local point = tonumber(ch(12), 16)                -- 온수 설정의 소수 자리(앱 hotWaterSettingTempPoint) — 0.5도 표 모델
  if m.hw_set and point and point > 0 and point < 10 then m.hw_set = m.hw_set + point / 10 end
  m.ondol_set = hx(13, 15)
  m.room_set = hx(15, 17)
  m.heat_temp = m.heat_mode == "실내" and m.room_set or m.ondol_set
  m.heat_burn = ch(8) == "1"                        -- 실제 연소 중(난방/온수) — 스펙 heatCombustionStatus/hotWaterCombustionStatus
  m.hw_burn = ch(9) == "1"
  -- 예약(읽기전용 표시용): 위치 40 reservationStatus, 41 reservationType(0 일반/1 24시간/2 패턴).
  -- 스펙 '위치'=문자열index+1 → ch(39)/ch(40). 명령은 안 보냄(코드 96 미검증).
  if #raw > 40 then
    m.reservation = ch(39) == "1"
    m.reservation_type = tonumber(ch(40)) or 0
  end
  return m
end

local function decode_rooms(blob)
  local out = {}
  for id, z in pairs(ZONES) do
    local st, cur, set = blob:byte(z.stat + 1), blob:byte(z.cur + 1), blob:byte(z.set + 1)
    if st and cur and set and (st & 0x01) ~= 0 then         -- stat 비트0(0x01) = 지금 이 자리에 조절기가 응답함(린나이 서버/앱 기준).
                                                            -- 방 번호를 바꾸면 뺀 자리에 찌꺼기(0x42 처럼 켜짐·난방만 남거나 현재온도만 남음)가 남는데 비트0 이 꺼져 방 아님
      -- stat 비트: 0x01 응답함, 0x02 켜짐, 0x40 난방 중, 0x10 외출, 0x08 반복예약, 0x80 중앙(Wi-Fi) 조절기. stat 다음 바이트 = 저장된 예약 값(97)
      -- (실기기: 예약 켬 → 0x8b·다음 01 유지, 96=0 → 0x83·다음 01 그대로, 방 끔 → 0x81·다음 00)
      local resv = blob:byte(z.stat + 2) or 0
      -- 0x04 = 시간 모드(한 시간에 몇 분씩 난방, 조절기에서 분을 정함) — 2026-11-23 앱이 방1 에 f09 a0=1,b4=1 을 보내자 0x43 → 0x47
      -- 슬롯 6번째 바이트 = 시간 모드의 '1시간에 몇 분'(f09 da, 꺼져 있어도 기억된 값 — 기본 0a; 2026-11-23 거실 조절기에서 05 → 0a)
      out[id] = { on = (st & 0x02) ~= 0, heating = (st & 0x40) ~= 0, outing = (st & 0x10) ~= 0,
                  reserve = (st & 0x08) ~= 0, time = (st & 0x04) ~= 0, resv = resv, current = cur, target = set,
                  tmin = blob:byte(z.stat + 6) }
    end
  end
  return out
end

-- 단독 써머스탯용 '가상 보일러' 상태: f09 블롭에서 뽑을 수 있는 보일러 레벨 값.
-- 지금은 온수 설정(byte 49, 예전 실측) + 난방 중 여부(존 집계)만. 나머지(전원·모드·난방온도)는
-- 실제 단독 f09 로 자리 확인 필요 → 명령은 write-through, 표시는 best-effort.
local function decode_vboiler(blob, rooms)
  local vb = { heating = false }
  if #blob >= 50 then vb.hw_set = blob:byte(50) end
  local point = #blob >= 51 and (blob:byte(51) >> 4) or 0   -- 니블 100 = 온수 소수 자리
  if vb.hw_set and point > 0 and point < 10 then vb.hw_set = vb.hw_set + point / 10 end
  for _, z in pairs(rooms or {}) do if z.heating then vb.heating = true end end
  return vb
end

-- 짝 보일러: 관리 화면에서 이 써머스탯에 지정한 보일러(2단계). 없으면 보일러가 하나뿐일 때 암묵 연동(1단계).
-- tmac 생략 시(보일러 자신 등) 암묵만.
local function the_boiler(parent, tmac)
  local s = hub_state(parent)
  local bmac = tmac and s.pairs and s.pairs[tmac]
  if bmac and s.boilers[bmac] ~= nil then return bmac, s.boilers[bmac] end
  if bmac then return nil, nil end        -- 짝을 '단독'으로 지정했거나 짝 보일러가 아직 없음
  local only, cnt = nil, 0
  for mac in pairs(s.boilers) do only = mac; cnt = cnt + 1 end
  if cnt == 1 then return only, s.boilers[only] end
  return nil, nil
end

-- 이 보일러(실 f06 / 가상 = 그 f09)에 붙은 써머스탯 mac 목록
local function thermos_of(parent, kind, mac)
  if kind == "vboiler" then return { mac } end
  local out = {}
  local s = hub_state(parent)
  for tmac in pairs(s.thermos) do                 -- 연결 목록을 받은 뒤엔 지금 연결된 조절기만(끊긴 것의 옛 상태는 빼고)
    if the_boiler(parent, tmac) == mac and (not s.linked or s.linked["9:" .. tmac]) then out[#out + 1] = tmac end
  end
  return out
end

local function outing_of(parent, kind, mac)
  local any, all = false, true
  for _, tmac in ipairs(thermos_of(parent, kind, mac)) do
    for _, z in pairs(hub_state(parent).thermos[tmac] or {}) do
      if z.on or z.outing then                                          -- 꺼진 방은 세지 않는다
        any = true
        if not z.outing then all = false end
      end
    end
  end
  return any and all
end

-- 난방수 모드: 각방 온도 조절기가 붙은 보일러. 방 온도는 방마다 조절기가 맡고 보일러는 난방수(와 온수)만 데운다 —
-- 온돌/실내 고르기(b4)가 먹지 않는다(2026-11-23 실측). 그래서 '온도조절 모드'를 숨기고 온도 설정을 '난방수 온도'로 보인다.
-- 조절기가 붙지 않은 보일러는 온돌/실내 모드(보일러 조절기가 방 온도 조절기 노릇).
-- 조절기 연결이 잠깐 끊겨도 화면이 바뀌지 않게, 아는 조절기(끊긴 것 포함)로 판단하고 재시작 직후에는 기억해 둔 값을 쓴다.
-- 보일러 Wi-Fi 하나만 달린 집은 조절기가 있는지 알 길이 없어서, 허브 설정(초기 설정·관리 화면의 '보일러 모드')을 먼저 따른다
-- (허브 메시지 0x0c 둘째 바이트: 1 난방수, 2 온돌·실내, 0/없음 = 정하지 않음 → 아래처럼 조절기 연결로 짐작).
-- 보일러가 '실내' 로 동작 중이라고 알려 오면 무조건 온돌·실내 모드(사용자 결정 2026-11-23).
local all_reported                                  -- 아래에서 정의
local function bmode_of(parent)
  local s = hub_state(parent)
  if s.bmode == nil then s.bmode = parent:get_field("bmode") or 0 end
  return s.bmode
end
local function water_mode(parent, mac)
  local s = hub_state(parent)
  local b = s.boilers[mac]
  if b and b.heat_mode == "실내" then return false end
  local set = bmode_of(parent)
  if set == 1 then return true elseif set == 2 then return false end
  local known = false
  for tmac in pairs(s.thermos) do
    if the_boiler(parent, tmac) == mac then known = true end
  end
  local saved = parent:get_field("water_" .. mac) == true
  if not all_reported(parent) then return known or saved end
  if saved ~= known then parent:set_field("water_" .. mac, known, { persist = true }) end
  return known
end

-- 온수 예열 자동 끄기(허브가 시간을 재고 끈다). 화면은 온수 예열 구역의 표준 mode 목록 "자동 끄기".
-- 허브가 이 설정을 알려 준 적이 있을 때만 칸을 내놓는다(옛 펌웨어에서는 안 보임). 값은 허브 기기 필드에 기억(재시작 대비).
-- 목록은 1~60분과 무제한. 예열이 꺼져 있으면 다음에 켜질 때의 기본값을 보이고(고르면 기본값이 바뀜), 켜져 있으면 허브가
-- 1분마다 알려 주는 남은 분을 보인다(고르면 이번 예열을 지금부터 그만큼 — 사용자 결정 2026-11-23). 정하는 것은 허브가 한다.
local PREOFF_CHOICES = {}
for v = 1, 60 do PREOFF_CHOICES[#PREOFF_CHOICES + 1] = v end
PREOFF_CHOICES[#PREOFF_CHOICES + 1] = 0
local function preoff_label(m) return (m == 0 or m == 255) and "무제한" or (m .. "분") end
local function preoff_of(parent)
  local s = hub_state(parent)
  if s.preoff == nil then s.preoff = parent:get_field("preoff") end
  return s.preoff
end

local function update_outing(parent)
  local s = hub_state(parent)
  for bmac, m in pairs(s.boilers) do
    m.outing = outing_of(parent, "boiler", bmac)
    m.water = water_mode(parent, bmac)
  end
  for tmac, vb in pairs(s.vboilers or {}) do vb.outing = outing_of(parent, "vboiler", tmac) end
end

-- 재시작 직후 판단 막기: 연결 목록을 받았고, 목록의 기기가 모두 한 번씩 상태를 보냈나
-- (그 전엔 자동화·가상 보일러 만들기/지우기를 하지 않는다 — 일부만 보고 '전부 꺼짐'·'단독'으로 오판하지 않게)
-- 단, 목록에는 있는데 REPORT_WAIT_S 가 지나도록 상태를 못 보내는 기기는 더 기다리지 않는다(그 하나가 전체를 막지 않게).
local REPORT_WAIT_S = 120
function all_reported(parent)
  local s = hub_state(parent)
  if not s.linked then return false end
  local now = os.time()
  for key in pairs(s.linked) do
    if not (s.seen and s.seen[key]) and now - ((s.link_since and s.link_since[key]) or now) < REPORT_WAIT_S then
      return false
    end
  end
  return true
end

-- ------------------------------------------------------------------ 허브로 명령
local send_hook
local SUFFIX = ""
local function send_text(parent, text)
  log.info("→ 허브 명령: " .. text)
  send_hook(parent, text)
end

local function snap(v, allowed, cur)
  if cur and v > cur then
    for _, a in ipairs(allowed) do if a >= v then return a end end
  end
  if cur and v < cur then
    for i = #allowed, 1, -1 do if allowed[i] <= v then return allowed[i] end end
  end
  local best = allowed[1]
  for _, a in ipairs(allowed) do if math.abs(a - v) < math.abs(best - v) then best = a end end
  return best
end

-- ------------------------------------------------------------------ 화면 갱신
local sent = {}
-- 값 → 비교용 문자열(표는 키 순서대로 펼침 — 설정 범위처럼 값이 표인 이벤트도 중복 억제가 되게)
local function ser(v)
  if type(v) ~= "table" then return tostring(v) end
  local kv = {}
  for k, x in pairs(v) do kv[#kv + 1] = { tostring(k), x } end
  table.sort(kv, function(a, b) return a[1] < b[1] end)
  local out = {}
  for _, e in ipairs(kv) do out[#out + 1] = e[1] .. "=" .. ser(e[2]) end
  return "{" .. table.concat(out, ",") .. "}"
end
local function emit(device, comp, ev)
  if not device:supports_capability_by_id(ev.capability.ID, comp) then return end
  local key = table.concat({ device.id, comp, ev.capability.ID, ev.attribute.NAME }, "|")
  local val = ser(ev.value)
  if sent[key] == val then return end
  sent[key] = val
  device:emit_component_event(device.profile.components[comp], ev)
end

-- 측정값용: 묶음(items = { {attr_fn, payload}, … })을 같이 보낸다.
--   · 하나라도 값이 바뀌면 나머지도 같이 다시 보낸다(온도·습도가 같은 시각의 기록으로 남는다).
--   · 값이 다 그대로여도 KEEP_S 초마다 한 번은 다시 보낸다. 앱의 그래프는 한 시간 동안 기록이 하나도 없으면 그 시간대를
--     빈칸으로 그린다 — 습도가 몇 시간 같은 값이면 그래프가 끊겨 보였다.
-- 값이 그대로인 것은 state_change 를 붙여 보낸다(안 붙이면 같은 값은 기록에 안 남는다).
local KEEP_S = 20 * 60
local sent_at = {}
local function emit_group(device, comp, items)
  local now, changed, due, list = os.time(), false, false, {}
  for _, it in ipairs(items) do
    local ev = it[1](it[2])
    if device:supports_capability_by_id(ev.capability.ID, comp) then
      local key = table.concat({ device.id, comp, ev.capability.ID, ev.attribute.NAME }, "|")
      local same = sent[key] == ser(ev.value)
      if not same then changed = true end
      if now - (sent_at[key] or 0) >= KEEP_S then due = true end
      list[#list + 1] = { it = it, ev = ev, key = key, same = same }
    end
  end
  if not (changed or due) then return end
  for _, e in ipairs(list) do
    if e.same then
      sent[e.key] = nil
      e.ev = e.it[1](e.it[2], { state_change = true })
    end
    sent_at[e.key] = now
    emit(device, comp, e.ev)
  end
end

local function deg(v) return tonumber(v) and string.format("%d°C", math.floor(tonumber(v) + 0.5)) or "?" end
local function setpoint(v) return capabilities.thermostatHeatingSetpoint.heatingSetpoint({ value = v, unit = "C" }) end
local function sp_range(r)
  return capabilities.thermostatHeatingSetpoint.heatingSetpointRange({ value = { minimum = r[1], maximum = r[2], step = 1 }, unit = "C" })
end
local function has_half(list)
  for _, v in ipairs(list) do if v % 1 ~= 0 then return true end end
  return false
end
-- 온수 설정 범위: 그 모델의 표 처음~끝(0.5도 표면 0.5 단위, 3단·7단 모델은 1~3·1~7)
local function hw_range(t)
  return hw_cap.heatingSetpointRange({ value = { minimum = t.hw[1], maximum = t.hw[#t.hw],
    step = has_half(t.hw) and 0.5 or 1 }, unit = "C" })
end
-- 난방 설정 범위: 실내는 5~40, 온돌·난방수는 그 모델의 표 처음~끝
local function heat_range(t, mode)
  if mode ~= "실내" and t.heat then return sp_range({ t.heat[1], t.heat[#t.heat] }) end
  return sp_range(RANGE[mode] or RANGE["온돌"])
end

local RES_LABEL = { [0] = "예약", [1] = "예약(24시간)", [2] = "예약(패턴)" }
-- 상태 글의 불꽃 🔥 는 타고 있는 항목 이름 바로 뒤에: 보일러는 실제 연소(니블 8 난방 → 난방 항목, 9 온수 → 온수 항목),
-- 방은 그 방 밸브가 열려 난방수가 돌 때(stat 0x40) 방 항목 — 예 "난방수🔥 75°C · 온수 60°C", "꺼짐 · 온수🔥 60°C", "21°C · 난방🔥 23°C".
-- (최상위 지역 변수가 한도 200 에 닿아 있어 새 지역 변수를 만들지 않는다)
local function main_text(m)
  local function t(v) return (tonumber(v) or 0) > 0 and (" " .. deg(v)) or "" end
  local function res(s) return m.reservation and (s .. " · " .. (RES_LABEL[m.reservation_type] or "예약")) or s end
  if not m.power then return res("꺼짐") end
  local hf = m.heat_burn and "🔥" or ""
  local heat
  if m.outing then heat = "외출" .. hf
  elseif m.heat then heat = (m.water and "난방수" or m.heat_mode) .. hf .. t(m.heat_temp)
  else heat = "꺼짐" end
  if m.hotwater then return res(heat .. " · 온수" .. (m.hw_burn and "🔥" or "") .. t(m.hw_set)) end
  if heat == "꺼짐" then return res("대기") end
  return res(heat)
end

-- 예약(각방, f09): 96 = 예약 켜기/끄기, 97 = 예약 시간(1~24시간, 16진 2자리 — 12시간 = 0c). 0시간 예약은 없다
-- (97=00 을 보내면 예약이 풀리고 바로 난방한다 — 2026-11-22 린나이 앱 명령 캡처).
-- 예약을 걸면 기기가 그 방을 켜짐으로 바꾼다(켜는 명령을 따로 보내지 않는다 — 앱도 96·97 만 보낸다).
-- 예약 시간 슬라이더(1~24시간). 앱은 우리가 만든 슬라이더를 한 줄짜리(숫자 옆 슬라이더)로 그린다 — 표준
-- thermostatHeatingSetpoint 와 똑같은 구조로 만들어도 두 줄짜리(−/+ 버튼)가 되지 않았다(2026-11-22 시험).
local rh_cap = capabilities["connectbook02461.reserveHours"]
local function resv_hours(n)                                   -- 기억해 둔 값 → 1~24(없거나 0 이면 1)
  n = math.floor((tonumber(n) or 0) + 0.5)
  return n < 1 and 1 or n > 24 and 24 or n
end

-- 시간 모드의 '1시간에 몇 분'(f09 da = 분 16진 2자리). 린나이 앱 목록과 같게 5·10·20·30·40·50·60분
local TIME_CHOICES = { 5, 10, 20, 30, 40, 50, 60 }
local function time_min(n)                                     -- 기기·기억 값 → 목록에서 가장 가까운 값(없으면 10분)
  n = tonumber(n)
  if not n or n < 1 then return 10 end
  local best = TIME_CHOICES[1]
  for _, v in ipairs(TIME_CHOICES) do
    if math.abs(v - n) < math.abs(best - n) then best = v end
  end
  return best
end
local function time_label(n) return time_min(n) .. "분" end
-- 보여 줄 분: 시간 모드가 꺼져 있을 때 고른 값(기억)이 있으면 그것, 없으면 기기 값
local function zone_tmin(child, z) return time_min(child and child:get_field("tmin") or (z and z.tmin)) end

local function zone_text(m, z)
  local what
  if z.outing then what = "외출"                                    -- 존별 외출(f09)
  elseif z.reserve then what = "예약 " .. resv_hours(z.resv) .. "시간"   -- 존별 예약(f09 96, 시간 97)
  elseif (m and (not m.power or not m.heat)) or not z.on then what = "꺼짐"
  elseif z.time then what = "시간 난방 " .. time_label(z.tmin)
  else what = "난방 " .. deg(z.target) end
  if z.heating then                                    -- 밸브 열림: 첫 낱말(난방·시간 난방·예약…) 바로 뒤에 불꽃
    local sp = what:find(" ", 1, true)
    if what:sub(1, 7) == "시간 난방" then sp = what:find(" ", 8, true) end
    what = sp and (what:sub(1, sp - 1) .. "🔥" .. what:sub(sp)) or (what .. "🔥")
  end
  return deg(z.current) .. " · " .. what
end

local last_text = {}
local function emit_text(device, text, is_zone)
  if last_text[device.id] == text then return end
  last_text[device.id] = text
  local ev = is_zone and room_cap.roomStatus(text, { state_change = true }) or status_cap.status(text, { state_change = true })
  device:emit_component_event(device.profile.components.main, ev)
end

-- 오프라인은 3초 뒤에(글자가 먼저 보이게). 그 사이 돌아오면(mark_online) 예약을 무른다.
local pending_off, off_seq = {}, 0
local function mark_online(device)
  pending_off[device.id] = nil
  device:online()
end
local function go_offline(device, is_zone, no_text)
  if not no_text then emit_text(device, "연결 끊김", is_zone) end
  off_seq = off_seq + 1
  local my = off_seq
  pending_off[device.id] = my
  driver:call_with_delay(3, function()
    if pending_off[device.id] == my then
      pending_off[device.id] = nil
      device:offline()
    end
  end)
end

-- 자동화(상태 기반, 양방향): 보일러에 붙은 방들의 on/off 집계가 바뀌는 '순간'에 보일러를 맞춘다.
--   · 일부 켜짐 → 전부 꺼짐  : 보일러 난방 끔 (보일러는 이 방향을 스스로 안 해줌)
--   · 전부 꺼짐 → 일부 켜짐  : 보일러 깨움(전원·외출해제·난방)
-- 상태로 들어오므로 ST 앱뿐 아니라 Rinnai 리모컨·스케줄로 방이 바뀌어도 동작한다. 전환 순간에만 1회라
-- 재시작(첫 관찰 씨딩)·사용자가 수동으로 보일러를 켜거나 끈 경우엔 되돌리지 않는다(안 싸움).
-- (ST 앱에서 방 켤 때 즉시 깨우는 건 on_switch 에 그대로 두고, 여기선 보조/비-ST 경로를 커버.)
local prev_all_off = {}        -- bmac -> 직전 '전부 꺼짐' 여부
local prev_set = {}            -- bmac -> 직전에 집계한 조절기 목록(바뀌면 기준을 다시 잡는다)
local function auto_boiler(parent, bmac)
  local s = hub_state(parent)
  local m = s.boilers[bmac]
  if not m or not all_reported(parent) then return end                  -- 재시작 직후 일부 상태로는 판단 안 함
  local has_thermo, all_off, set = false, true, {}
  for tmac, zones in pairs(s.thermos) do
    -- 지금 연결된 조절기만 센다(끊긴 조절기의 옛 '켜짐'으로 보일러를 깨우지 않게)
    if the_boiler(parent, tmac) == bmac and (not s.linked or s.linked["9:" .. tmac]) then
      if next(zones) == nil then return end                              -- 방 정보 없음 = 모름(꺼짐으로 치지 않음)
      for _, id in ipairs(ZONE_ORDER) do                                 -- 있던 방이 방금 안 보임(1~2번) = 모름: 판단 보류
        local a = s.absent and s.absent[zkey(tmac, id)]
        if a and a < 3 and s.had and s.had[zkey(tmac, id)] then return end
      end
      has_thermo = true
      set[#set + 1] = tmac
      for _, z in pairs(zones) do if z.on then all_off = false end end   -- z.on = 방 자신의 on/off
    end
  end
  if not has_thermo then prev_all_off[bmac] = nil; prev_set[bmac] = nil; return end   -- 붙은 방 없음 → 건드리지 않음
  table.sort(set)
  local sig = table.concat(set, ",")
  local was = prev_all_off[bmac]
  if prev_set[bmac] ~= sig then was = nil end                            -- 집계 대상이 바뀜(조절기가 붙거나 끊김) → 다시 씨딩
  prev_set[bmac] = sig
  prev_all_off[bmac] = all_off
  if was == nil then return end                                          -- 첫 관찰은 씨딩만(재시작 안전)
  if all_off and not was then                                            -- 전부 꺼짐
    if m.power and m.heat and not m.outing then
      log.info("모든 방 꺼짐 → 보일러 " .. bmac .. " 난방 끔")
      send_text(parent, "f06@" .. bmac .. " b1=0")
    end
  elseif not all_off and was then                                        -- 방 켜짐
    local list = {}
    if not m.power then list[#list + 1] = "f06@" .. bmac .. " 80=1" end
    if not m.heat then list[#list + 1] = "f06@" .. bmac .. " b1=1" end
    if #list > 0 then
      log.info("방 켜짐 → 보일러 " .. bmac .. " 깨움")
      send_text(parent, table.concat(list, ";"))
    end
  end
end

local apply_caps                       -- 전방 선언(아래 '보이는 컨트롤' 절에서 정의)
local room_watch                       -- 전방 선언(방 이름을 쓰므로 zone_label 뒤에서 정의)

local function refresh_boiler(parent, mac)
  local child = parent:get_child_by_parent_assigned_key(bkey(mac))
  if not child then return end
  local s = hub_state(parent)
  if not s.online["6:" .. mac] then return go_offline(child) end
  local m = s.boilers[mac]
  if not m then return end
  mark_online(child)
  apply_caps(parent, child)            -- 붙은 방이 생기거나 없어지면 외출 스위치를 내놓거나 거둔다(바뀔 때만 실제로 적용)
  for key, comp in pairs(SWITCH_COMPONENT) do
    emit(child, comp, m[key] and capabilities.switch.switch.on() or capabilities.switch.switch.off())
  end
  -- 난방·외출은 스위치 둘로 보인다. 외출 중이면 난방 스위치는 꺼짐으로(보일러의 난방 비트는 그대로라 외출을 풀면 돌아온다)
  local on, off = capabilities.switch.switch.on, capabilities.switch.switch.off
  emit(child, "heat", (m.heat and not m.outing) and on() or off())
  emit(child, "outing", m.outing and on() or off())
  emit(child, "heat", tm_cap.supportedThermostatModes({ "ondol", "heat" }, { visibility = { displayed = false } }))
  emit(child, "heat", tm_cap.thermostatMode(TM_OF[m.heat_mode] or "ondol"))
  local t = temps_of(parent, "boiler", mac)
  emit(child, "heat", heat_range(t, m.heat_mode))
  if m.heat_temp then emit(child, "heat", setpoint(m.heat_temp)) end
  emit(child, "hotwater", hw_range(t))
  if m.hw_set then emit(child, "hotwater", hw_cap.heatingSetpoint({ value = m.hw_set, unit = "C" })) end
  local preoff = preoff_of(parent)
  if preoff ~= nil and child:supports_capability_by_id("mode", "preheat") then
    local list = {}
    for _, v in ipairs(PREOFF_CHOICES) do list[#list + 1] = preoff_label(v) end
    emit(child, "preheat", capabilities.mode.supportedModes(list, { visibility = { displayed = false } }))
    emit(child, "preheat", capabilities.mode.supportedArguments(list, { visibility = { displayed = false } }))
    local left = hub_state(parent).preleft                          -- 예열이 켜져 있으면 남은 분(255 = 무제한)
    emit(child, "preheat", capabilities.mode.mode(preoff_label((left and left > 0) and left or preoff)))
  end
  local bill = s.bill
  if bill and child:supports_capability_by_id("connectbook02461.boilerGasBill", "gas") then
    -- 허브가 센 이번 청구 기간 값(관리 화면 그래프의 마지막 달과 같은 숫자). 보일러 누계는 정수 ㎥ 라 소수점 없이
    local m3 = bill.use_l / 1000
    emit(child, "gas", bill_cap.usage({ value = math.floor(m3 * 100 + 0.5) / 100, unit = "m^3" }))
    emit(child, "gas", bill_cap.usageText(bill.src == 2 and string.format("%d ㎥ · 보일러 누계", math.floor(m3 + 0.5))
      or string.format("%.2f ㎥ · 계량기", m3)))
    -- 막대 끝값 = 값이 들어가는 둥근 수(1·2·5×10ⁿ, 최소 5만 원) — 앱이 숫자를 끝값으로 잘라 보여 주지 않게
    local top = 50000
    while top < bill.won do top = top * ((tostring(top):sub(1, 1) == "2") and 2.5 or 2) end
    emit(child, "gas", bill_cap.costRange({ value = { minimum = 0, maximum = math.floor(top + 0.5) }, unit = "원" }))
    emit(child, "gas", bill_cap.cost({ value = bill.won, unit = "원" }))
  end
  room_watch(parent, child, "boiler", mac)
  emit_text(child, main_text(m))
end

local function refresh_zone(parent, mac, id)
  local child = parent:get_child_by_parent_assigned_key(zkey(mac, id))
  if not child then return end
  local s = hub_state(parent)
  if not s.online["9:" .. mac] then return go_offline(child, true) end
  local z = s.thermos[mac] and s.thermos[mac][id]
  if not z then return go_offline(child, true) end   -- 설치 비트가 꺼짐(방을 뺌) → 장치 해제(오프라인). 삭제는 on_state 에서 10분 뒤
  mark_online(child)
  local _, m = the_boiler(parent, mac)   -- 짝 보일러(지정 or 암묵)
  local heating = z.on and (not m or (m.power and m.heat))
  -- 난방(온도)과 시간은 하나만 켜짐으로: 시간 모드면 난방 스위치는 꺼짐, 시간 스위치가 켜짐
  emit(child, "main", (heating and not z.time) and capabilities.switch.switch.on() or capabilities.switch.switch.off())
  emit(child, "timemode", (heating and z.time) and capabilities.switch.switch.on() or capabilities.switch.switch.off())
  -- 1시간에 몇 분: 시간 모드면 기기 값(기억도 그 값으로), 아니면 기억한 값 — 꺼져 있을 때 고르면 기억만 했다가 켤 때 보낸다
  if z.time and z.on and z.tmin then child:set_field("tmin", nil, { persist = true }) end
  if child:supports_capability_by_id("mode", "timemode") then
    local list = {}
    for _, v in ipairs(TIME_CHOICES) do list[#list + 1] = time_label(v) end
    emit(child, "timemode", capabilities.mode.supportedModes(list, { visibility = { displayed = false } }))
    emit(child, "timemode", capabilities.mode.supportedArguments(list, { visibility = { displayed = false } }))
    emit(child, "timemode", capabilities.mode.mode(time_label(zone_tmin(child, z))))
  end
  emit(child, "main", sp_range({ 5, ZONES[id].max }))
  emit(child, "main", setpoint(z.target))
  emit_group(child, "main", { { capabilities.temperatureMeasurement.temperature, { value = z.current, unit = "C" } } })
  emit(child, "outing", z.outing and capabilities.switch.switch.on() or capabilities.switch.switch.off())  -- 존별 외출(f09 stat bit 0x10)
  emit(child, "reserve", z.reserve and capabilities.switch.switch.on() or capabilities.switch.switch.off())  -- 존별 예약(stat 0x08)
  -- 예약 시간: 예약 중이면 기기 값(다음 바이트)을 기억해 두고, 꺼져 있으면 기억한 값(없으면 1시간)을 보여 준다
  if z.reserve and (z.resv or 0) >= 1 then child:set_field("resv_iv", z.resv, { persist = true }) end
  emit(child, "reserve", rh_cap.hours({ value = resv_hours(child:get_field("resv_iv")), unit = "시간" }))
  emit_text(child, zone_text(m, z), true)
end

-- 단독(붙은 보일러도 짝도 없음) 써머스탯엔 가상 보일러를 둔다. 짝이 생기면 가상 보일러를 지운다.
local create_vboiler, refresh_vboiler, delete_child
local function is_standalone(parent, mac) return (the_boiler(parent, mac)) == nil end

local function refresh_all(parent)
  local s = hub_state(parent)
  for mac in pairs(s.boilers) do refresh_boiler(parent, mac) end
  for mac in pairs(s.thermos) do
    for _, id in ipairs(ZONE_ORDER) do refresh_zone(parent, mac, id) end
    local vchild = parent:get_child_by_parent_assigned_key(vbkey(mac))
    if not all_reported(parent) then
      refresh_vboiler(parent, mac)  -- 다 모이기 전엔 만들거나 지우지 않고 있는 것만 갱신
    elseif is_standalone(parent, mac) then
      create_vboiler(parent, mac)
      refresh_vboiler(parent, mac)
    elseif vchild then
      delete_child(vchild)        -- 실보일러에 연결됨 → 가상 보일러 불필요
    end
  end
end

-- ------------------------------------------------------------------ 자식 기기 만들기
local creating = {}             -- [parent.id|key] = 만들기 요청한 시각(만들어지는 동안 같은 요청을 또 보내지 않게)
local function create_child(parent, key, label, profile, model)
  if parent:get_child_by_parent_assigned_key(key) then creating[parent.id .. "|" .. key] = nil; return end
  local ck = parent.id .. "|" .. key
  if creating[ck] and os.time() - creating[ck] < 60 then return end
  creating[ck] = os.time()
  log.info("자식 기기 만들기: " .. key .. " " .. label)
  label = label .. SUFFIX
  driver:try_create_device({
    type = "EDGE_CHILD", label = label, profile = profile, parent_device_id = parent.id,
    parent_assigned_child_key = key, vendor_provided_label = label, manufacturer = "Lynnai", model = model,
  })
end

local function create_boiler(parent, mac) create_child(parent, bkey(mac), "보일러", "lynnai-boiler", "boiler") end
-- 방 이름: 그 서머스탯을 품은 허브 라벨(층)이 있으면 앞에 붙인다("1층 거실")
local function zone_label(parent, mac, id)
  local s = hub_state(parent)
  local lbl = s.labels and s.labels[mac]
  if lbl and lbl ~= "" then return lbl .. " " .. ZONES[id].label end
  return ZONES[id].label
end
-- 방 상태(보일러의 'rooms' 구역, 루틴 알림용 — 드라이버는 휴대폰 알림을 못 보낸다):
--   · 난방 중인 방: 방 화면에 '난방 N°'로 보이는 방(외출·예약·시간 난방·꺼짐이 아님)이 하나라도 있으면 on.
--     보일러의 난방 스위치(보일러 난방 비트)와는 다르다 — 방 기준(사용자 정의 2026-12-03).
--   · 저온 경고: 방 온도가 기준(보일러 설정 coldTemp, 기본 10°C) 이하인데 외출도 시간 난방도 아닌 방.
--     기준 + 1°C 를 넘어야 풀린다(경계에서 알림이 오락가락하지 않게). 연결이 끊긴 조절기의 방은 셈하지 않는다.
--     바깥 조건(보일러 설정 coldOutdoor, 기본 30 = 늘): 바깥 온도(CMD 0x11 — 허브가 받는 Open-Meteo 나 허브의 실외 센서,
--     지금과 1시간 뒤 가운데 아는 것 중 낮은 쪽. 실외 센서만 있으면 지금 값뿐)가 이 값 이하일 때만
--     경고한다(1°C 더 올라야 꺼짐). 바깥 온도를 하나도 모르면(허브에 위치·실외 센서가 없거나 못 받음) 조건 없이 경고한다.
-- (메인 청크의 지역 변수가 Lua 한도 200 에 가까워 방 상태·동파 방지 것은 한 테이블에 둔다)
local RW = { watch = capabilities["connectbook02461.roomWatch"], guard = capabilities["connectbook02461.freezeGuard"],
             cold_def = 10, hyst = 1, cold_on = {}, out_def = 30, gate = {} }   -- cold_on: zkey -> 저온 경고 중, gate: 기기 -> 바깥 조건 맞음
-- 저온 경고의 바깥 조건에 쓰는 값: 지금·1시간 뒤 가운데 아는 것 중 낮은 쪽(하나도 모르면 nil)
function RW.outdoor_low(f)
  if not f then return nil end
  if f.now and f.next then return math.min(f.now, f.next) end
  return f.now or f.next
end
-- 동파 방지(허브가 판단·명령, CMD 0x11) → 방 상태 구역의 '동파 방지' 한 줄 + 루틴용 상태
function RW.freeze_view(parent)
  local f = hub_state(parent).freeze
  if not f or not f.enabled then return "off", "꺼짐" end
  local names = {}
  for _, r in ipairs(f.rooms) do
    local id
    for zid, z in pairs(ZONES) do if z.a0 == r.a0 then id = zid end end
    names[#names + 1] = id and zone_label(parent, r.mac, id) or ("방 " .. r.a0)
  end
  -- 상태만 보인다(사용자 요청 2026-12-04 — 온도·조건·바깥 온도는 빼고). 허브의 실제 설정값은 허브 관리 화면에서 본다
  if #names > 0 then return "active", "보호 중: " .. table.concat(names, " · ") end
  if f.freezing then return "ready", "보호 가능" end     -- 바깥 조건 맞음(비트 2), 개입 온도 이하인 방은 없음
  return "idle", "대기"                                 -- 바깥 조건 아님
end
-- 보일러 설정 화면의 동파 방지(freezeEnable·freezeOn·freezeSet·freezeOutdoor) → 허브 요청 "hub freeze_en=0|1" 등(펌웨어 v1.4~).
-- 바뀐 설정만 하나씩 보낸다: 다 보내면 허브 관리 화면에서 바꾼 값을 옛 설정값(기본값)으로 덮어쓴다.
-- 옛 값을 모르면(새 설정이 처음 생김 — 드라이버 갱신 직후) 보내지 않는다. 허브는 검사·저장한 뒤(거절해도) 0x11 을
-- 다시 보내 표시가 맞춰진다. 옛 펌웨어는 모르는 요청을 무시한다.
RW.prefs = { { "freezeEnable", "freeze_en" }, { "freezeOn", "freeze_on" }, { "freezeSet", "freeze_set" }, { "freezeOutdoor", "freeze_out" } }
function RW.send_prefs(parent, device, args)
  local old = args and args.old_st_store and args.old_st_store.preferences
  local new = device.preferences
  if not old or not new then return end
  for _, p in ipairs(RW.prefs) do
    local o, n = old[p[1]], new[p[1]]
    if o ~= nil and n ~= nil and o ~= n then
      if type(n) == "boolean" then send_text(parent, "hub " .. p[2] .. "=" .. (n and 1 or 0))
      elseif tonumber(n) then send_text(parent, string.format("hub %s=%d", p[2], math.floor(tonumber(n) + 0.5))) end
    end
  end
end
function room_watch(parent, child, kind, mac)
  if not child:supports_capability_by_id("connectbook02461.roomWatch", "rooms") then return end
  local s = hub_state(parent)
  local m = kind == "boiler" and s.boilers[mac] or nil
  local limit = tonumber(child.preferences and child.preferences.coldTemp) or RW.cold_def
  local olim = tonumber(child.preferences and child.preferences.coldOutdoor) or RW.out_def
  local f = s.freeze
  local out = RW.outdoor_low(f)
  local gk = kind .. ":" .. mac
  local gate = out == nil or olim >= RW.out_def or out <= olim or (RW.gate[gk] and out < olim + RW.hyst) or false
  RW.gate[gk] = gate
  local heat, cold = {}, {}
  for _, tmac in ipairs(thermos_of(parent, kind, mac)) do
    local zones = s.online["9:" .. tmac] and s.thermos[tmac] or {}
    for _, id in ipairs(ZONE_ORDER) do
      local z, k = zones[id], zkey(tmac, id)
      if not z then
        RW.cold_on[k] = nil
      else
        local name = zone_label(parent, tmac, id)
        local on = z.on and (not m or (m.power and m.heat))
        if on and not z.time and not z.outing and not z.reserve then heat[#heat + 1] = name end
        if not gate or z.current == nil or z.outing or (on and z.time) then RW.cold_on[k] = nil
        elseif z.current <= limit then RW.cold_on[k] = true
        elseif z.current >= limit + RW.hyst then RW.cold_on[k] = nil end
        if RW.cold_on[k] then cold[#cold + 1] = name .. " " .. deg(z.current) end
      end
    end
  end
  emit(child, "rooms", RW.watch.heating(#heat > 0 and "on" or "off"))
  emit(child, "rooms", RW.watch.heatingRooms(#heat > 0 and table.concat(heat, " · ") or "없음"))
  emit(child, "rooms", RW.watch.cold(#cold > 0 and "alert" or "normal"))
  emit(child, "rooms", RW.watch.coldRooms(#cold > 0 and table.concat(cold, " · ") or "없음"))   -- 경고가 없으면 '없음'만(바깥 조건 등은 안 붙임)
  if child:supports_capability_by_id("connectbook02461.freezeGuard", "rooms") then
    local g, detail = RW.freeze_view(parent)
    emit(child, "rooms", RW.guard.guard(g))
    emit(child, "rooms", RW.guard.detail(detail))
  end
end
local function create_zone(parent, mac, id) create_child(parent, zkey(mac, id), zone_label(parent, mac, id), "lynnai-zone", "zone") end
function create_vboiler(parent, mac) create_child(parent, vbkey(mac), "보일러", "lynnai-boiler", "vboiler") end

function delete_child(child)
  log.info("기기 빼기: " .. tostring(child.parent_assigned_child_key))
  for ck in pairs(creating) do                 -- 지운 뒤 다시 보이면 곧바로 다시 만들 수 있게
    if ck:sub(-(#child.parent_assigned_child_key + 1)) == "|" .. child.parent_assigned_child_key then creating[ck] = nil end
  end
  if driver.try_delete_device then driver:try_delete_device(child.id) end
end

function refresh_vboiler(parent, mac)
  local child = parent:get_child_by_parent_assigned_key(vbkey(mac))
  if not child then return end
  local s = hub_state(parent)
  if not s.online["9:" .. mac] then return go_offline(child) end
  local vb = s.vboilers and s.vboilers[mac]
  mark_online(child)
  apply_caps(parent, child)            -- 모델코드를 알게 되면 온수 전용(ff)은 난방수 설정을 거둔다(바뀔 때만 실제로 적용)
  if vb and vb.hw_set and vb.hw_set > 0 then
    emit(child, "hotwater", hw_range(temps_of(parent, "vboiler", mac)))
    emit(child, "hotwater", hw_cap.heatingSetpoint({ value = vb.hw_set, unit = "C" }))
  end
  room_watch(parent, child, "vboiler", mac)
  emit_text(child, vb and vb.heating and "난방 중" or "대기")
end

-- 켤 optional 능력(나머지는 숨김). key 로 보일러/존 판별.
local function wanted_caps(parent, key)
  local function pick(list)
    local out = {}
    for _, e in ipairs(list) do if visible(parent, e[1]) then out[#out + 1] = e[2] end end
    return out
  end
  local kind, mac, id = parse_key(key)
  if kind == "boiler" or kind == "vboiler" then
    -- 난방수 모드(각방 조절기가 붙은 보일러)에서는 온도조절 모드를 내놓지 않고, 프로필도 '난방수 온도 설정'으로 나오는 것을 쓴다
    local water = kind == "boiler" and water_mode(parent, mac)
    local heat = { { BIT.heat_mode, "switch" } }
    if not water then heat[#heat + 1] = { BIT.heat_type, "thermostatMode" } end
    if temps_of(parent, kind, mac).heat then             -- 온수 전용 각방 모델(ff)은 난방수 설정이 없다
      heat[#heat + 1] = { BIT.heat_temp, "thermostatHeatingSetpoint" }
    end
    local comps = {
      { "main", { { BIT.power, "switch" } } },
      { "heat", heat },
      -- 외출 스위치는 외출을 걸 방이 붙어 있을 때만
      { "outing", #thermos_of(parent, kind, mac) > 0 and { { BIT.heat_mode, "switch" } } or {} },
      { "hotwater", { { BIT.hw, "switch" }, { BIT.hw_temp, "thermostatWaterHeatingSetpoint" } } },
      { "preheat", (kind == "boiler" and preoff_of(parent) ~= nil)
        and { { BIT.preheat, "switch" }, { BIT.preheat, "mode" } } or { { BIT.preheat, "switch" } } },
      -- 가스 요금: 허브가 이번 기간 값을 보내올 때만(계량기도 보일러 누계도 없거나 아직 모르면 숨김). 실보일러만
      { "gas", (kind == "boiler" and hub_state(parent).bill) and { { BIT.boil_bill, "connectbook02461.boilerGasBill" } } or {} },
      -- 방 상태(난방 중인 방·저온 경고): 방이 붙어 있을 때만, 방 켜기 노출을 따른다
      { "rooms", #thermos_of(parent, kind, mac) > 0 and { { BIT.room_on, "connectbook02461.roomWatch" },
        -- 동파 방지: 허브에서 켰을 때만(허브 관리 화면)
        hub_state(parent).freeze and hub_state(parent).freeze.enabled and { BIT.room_on, "connectbook02461.freezeGuard" } or nil } or {} },
    }
    local out = {}
    for _, c in ipairs(comps) do
      local caps = pick(c[2])
      if #caps > 0 then out[#out + 1] = { c[1], caps } end
    end
    return water and "lynnai-boiler-water" or "lynnai-boiler", out
  elseif kind == "zone" then
    local out = { { "main", pick({ { BIT.room_on, "switch" }, { BIT.room_set, "thermostatHeatingSetpoint" } }) } }
    local timemode = pick({ { BIT.room_on, "switch" }, { BIT.room_on, "mode" } })   -- 시간 모드(분 목록 포함)는 켜기 스위치와 같이 보이고 숨긴다
    if #timemode > 0 then out[#out + 1] = { "timemode", timemode } end
    local outing = pick({ { BIT.room_out, "switch" } })
    if #outing > 0 then out[#out + 1] = { "outing", outing } end
    local reserve = pick({ { BIT.room_resv, "switch" }, { BIT.room_resv, "connectbook02461.reserveHours" } })
    if #reserve > 0 then out[#out + 1] = { "reserve", reserve } end
    return "lynnai-zone", out
  end
end

local applied = {}
function apply_caps(parent, child)
  local profile, list = wanted_caps(parent, child.parent_assigned_child_key)
  if not profile then return end
  local parts = {}
  for _, c in ipairs(list) do parts[#parts + 1] = c[1] .. ":" .. table.concat(c[2], ",") end
  local sig = profile .. "|" .. table.concat(parts, ";")
  if applied[child.id] == sig then return end
  applied[child.id] = sig
  log.info("보이는 컨트롤: " .. child.parent_assigned_child_key .. " → " .. sig)
  child:try_update_metadata({ profile = profile, optional_component_capabilities = list })
  for k in pairs(sent) do
    if k:sub(1, #child.id) == child.id then sent[k] = nil end
  end
end

-- ------------------------------------------------------------------ 허브에서 온 것
local function mac_of(b) return string.format("%02x%02x%02x", b:byte(2), b:byte(3), b:byte(4)) end

local function on_state(parent, b)
  local kind = b:byte(1)
  local mac = mac_of(b)
  local blob = b:sub(5)
  local s = hub_state(parent)
  -- 연결 목록을 받은 뒤엔 목록에 있는 기기만 온라인으로(허브가 끊긴 기기의 옛 상태를 보내도 온라인으로 되돌리지 않게)
  if not s.linked or s.linked[kind .. ":" .. mac] then s.online[kind .. ":" .. mac] = true end
  s.seen = s.seen or {}
  s.seen[kind .. ":" .. mac] = true
  if kind == KIND_F06 then
    local m = decode_boiler(blob)
    if not m then return end                                          -- 짧은(깨진) 상태 하나로 보일러를 표에서 빼지 않는다
    local was = s.boilers[mac]
    s.boilers[mac] = m
    update_outing(parent)                                             -- 새로 만든 상태에 외출 집계를 먼저(화면 갱신 전에)
    if shown(parent, KIND_F06, mac, 0) then create_boiler(parent, mac) end
    refresh_boiler(parent, mac)
    if was and (was.power ~= m.power or was.heat ~= m.heat) then      -- 보일러 전원·난방이 바뀌면 붙은 방 카드도(다음 방 보고까지 '난방'으로 남지 않게)
      for tmac, zones in pairs(s.thermos) do
        if the_boiler(parent, tmac) == mac then
          for _, id in ipairs(ZONE_ORDER) do
            if zones[id] then refresh_zone(parent, tmac, id) end
          end
        end
      end
    end
  elseif kind == KIND_F09 then
    s.thermos[mac] = decode_rooms(blob)
    s.vboilers = s.vboilers or {}
    s.vboilers[mac] = decode_vboiler(blob, s.thermos[mac])
    update_outing(parent)                                             -- 방 상태가 바뀌었으니 외출 집계부터
    s.absent = s.absent or {}
    s.gone_at = s.gone_at or {}                                       -- 방이 미설치로 바뀐 시각(os.time) — 10분 뒤 삭제
    for _, id in ipairs(ZONE_ORDER) do
      local zk = zkey(mac, id)
      local c = parent:get_child_by_parent_assigned_key(zk)
      if not shown(parent, KIND_F09, mac, ZONES[id].n) then           -- 숨긴 방(노출 설정): 바로 정리
        s.absent[zk], s.gone_at[zk] = nil, nil
        if c then delete_child(c) end
      elseif s.thermos[mac][id] then                                  -- 설치된 방(stat 0x01)만 생성·유지
        s.absent[zk], s.gone_at[zk] = nil, nil
        s.had = s.had or {}
        s.had[zk] = true
        create_zone(parent, mac, id)
      else                                                            -- 미설치(설치 비트 꺼짐) 또는 빈 슬롯
        s.absent[zk] = (s.absent[zk] or 0) + 1                        -- auto_boiler 가 '방금 안 보임=모름'으로 1~2회 판단 보류하는 데만 씀
        if s.absent[zk] >= 3 and s.had then s.had[zk] = nil end
        if c then                                                     -- 전에 있던 방이 미설치로 바뀜: refresh_zone 이 오프라인(장치 해제), ZONE_GONE_S 뒤 삭제
          s.gone_at[zk] = s.gone_at[zk] or os.time()
          if os.time() - s.gone_at[zk] >= ZONE_GONE_S then
            s.gone_at[zk] = nil
            delete_child(c)
          end
        end
      end
      refresh_zone(parent, mac, id)
    end
    if is_standalone(parent, mac) and all_reported(parent) then
      create_vboiler(parent, mac)
      refresh_vboiler(parent, mac)
    end
  end
  update_outing(parent)
  for bmac in pairs(s.boilers) do auto_boiler(parent, bmac) end   -- 방 집계 바뀌면 보일러 맞춤(끔/깸)
  if kind == KIND_F09 then for bmac in pairs(s.boilers) do refresh_boiler(parent, bmac) end end   -- 외출 표시
end

-- 보일러↔써머스탯 짝(관리 화면 수동): ([f09 mac3][f06 mac3])*n
local function on_pairs(parent, b)
  local s = hub_state(parent)
  s.pairs = {}
  for i = 1, #b, 6 do
    if b:byte(i + 5) then
      local f09 = string.format("%02x%02x%02x", b:byte(i), b:byte(i + 1), b:byte(i + 2))
      local f06 = string.format("%02x%02x%02x", b:byte(i + 3), b:byte(i + 4), b:byte(i + 5))
      s.pairs[f09] = f06
    end
  end
  update_outing(parent)
  refresh_all(parent)
end

-- 모델코드: ([종류][MAC끝3][모델]) * n — 바뀌면 표(설정 범위·고를 수 있는 값)를 다시 그린다
local function on_models(parent, b)
  local s = hub_state(parent)
  s.models = s.models or {}
  local changed = false
  for i = 1, #b - 4, 5 do
    local kind = b:byte(i)
    if kind == KIND_F06 or kind == KIND_F09 then
      local key = kind .. ":" .. string.format("%02x%02x%02x", b:byte(i + 1), b:byte(i + 2), b:byte(i + 3))
      local code = string.format("%02x", b:byte(i + 4))
      if s.models[key] ~= code then
        s.models[key] = code
        changed = true
      end
    end
  end
  if changed then refresh_all(parent) end
end

-- 허브 라벨: ([종류][MAC끝3][len][UTF-8 라벨]) * n — 그 기기를 품은 허브 라벨(층). 방 이름 앞에 붙인다.
local function on_labels(parent, b)
  local s = hub_state(parent)
  s.labels = s.labels or {}
  local changed = false
  local i = 1
  while i + 4 <= #b do
    local kind = b:byte(i)
    local mac = string.format("%02x%02x%02x", b:byte(i + 1), b:byte(i + 2), b:byte(i + 3))
    local ln = b:byte(i + 4)
    if i + 5 + ln - 1 > #b then break end
    local lbl = ln > 0 and b:sub(i + 5, i + 5 + ln - 1) or ""
    if kind == KIND_F09 and s.labels[mac] ~= lbl then
      s.labels[mac] = lbl
      changed = true
    end
    i = i + 5 + ln
  end
  if changed then refresh_all(parent) end   -- 라벨은 자식기기 생성 때 이름에 쓰인다(생성 뒤 바뀜은 ST 라벨 캐시로 재생성 전엔 안 바뀔 수 있음)
end

-- 이번 청구 기간 가스(CMD 0x0f): 보일러 카드의 '가스 요금' 구역. 허브가 연결 목록과 같이 5분마다·refresh 때 보낸다.
-- [0] 이면(허브가 셀 기준이 없거나 아직 모름) 구역을 거둔다.
local function on_bill(parent, b)
  local s = hub_state(parent)
  local src = b:byte(1) or 0
  if (src == 1 or src == 2) and #b >= 9 then
    local use_l, won = string.unpack("<I4I4", b, 2)
    s.bill = { src = src, use_l = use_l, won = won }
  else
    s.bill = nil
  end
  for bmac in pairs(s.boilers) do refresh_boiler(parent, bmac) end   -- 구역을 내놓거나 거두고(apply_caps) 값을 채운다
end

local function on_links(parent, b)
  local s = hub_state(parent)
  s.online = {}
  s.linked = {}
  local since = {}                                   -- 목록에 들어온 시각(all_reported 의 기한)
  for i = 1, #b - 3, 4 do
    local kind = b:byte(i)
    if kind == KIND_F06 or kind == KIND_F09 then
      local key = kind .. ":" .. string.format("%02x%02x%02x", b:byte(i + 1), b:byte(i + 2), b:byte(i + 3))
      s.online[key] = true
      s.linked[key] = true
      since[key] = (s.link_since and s.link_since[key]) or os.time()
    end
  end
  s.link_since = since
  update_outing(parent)
  refresh_all(parent)
  -- 드라이버가 재시작해 상태를 모르는 자식(메모리에 없음)은 refresh_all 이 안 돈다: 목록에 없는 기기의 자식은 여기서 오프라인
  -- (허브는 끊긴 기기의 옛 상태를 더 보내지 않으므로, 이게 없으면 옛 값으로 계속 온라인이었다)
  for _, d in ipairs(driver:get_devices()) do
    local p = is_child(d) and d:get_parent_device()
    if p and p.id == parent.id then
      local kind, mac = parse_key(d.parent_assigned_child_key)
      local key = (kind == "boiler" and "6:" or (kind == "zone" or kind == "vboiler") and "9:" or nil)
      local known = (kind == "boiler" and s.boilers[mac]) or ((kind == "zone" or kind == "vboiler") and s.thermos[mac])
      if key and not s.linked[key .. mac] and not known then
        go_offline(d, kind == "zone", true)
      end
    end
  end
end

-- 허브에 직접 꽂은 센서(허브 1개당 하나) — 식별 MAC 없음, 키 고정
-- 허브가 고장으로 본 센서(플러그인 알림의 둘째 바이트: 1 온습도계 응답 없음, 2 보일러를 쓰는데 가스 펄스 없음).
-- 온습도계는 오프라인. 가스 계량기의 '펄스 없음'은 경고라 온라인 그대로 두고 알린다(멈춤만 오프라인).
local FAULT_ROOM, FAULT_GAS, FAULT_WATER = 1, 2, 4
local function faulty(parent, bit) return ((hub_state(parent).plug_fault or 0) & bit) ~= 0 end

-- 온습도계(허브 플러그인 'room'): 온도는 늘, 습도·기압은 허브가 보내는 것만. 허브가 값마다 어느 센서(SHT31·BME280·
-- MPL3115A2)를 쓸지 고르게 해서 어느 것이든 빠질 수 있다(습도 없음 = -32768, 기압 없음 = 0, 옛 펌웨어는 온습도 4바이트뿐).
-- 고도(잠깐 있던 8바이트 판의 뒤 2바이트)는 뺐다 — 와도 무시한다.
-- 카드에는 한 번이라도 온 것만 보인다(lynnai-room 의 optional capability 를 켜고 끈다) — 잠깐 빠져도 칸은 그대로 두려고
-- 본 것은 기기에 기억한다(water_both 와 같은 방식). 첫 값에 습도가 없으면 습도 칸도 숨긴다(습도 없는 센서).
local ROOM_OPT = { { "hum", "relativeHumidityMeasurement" }, { "pres", "atmosphericPressureMeasurement" } }
local function show_room(parent)
  local child = parent:get_child_by_parent_assigned_key(ROOM_KEY)
  if child and faulty(parent, FAULT_ROOM) then return go_offline(child, false, true) end   -- 글자 칸이 없는 기기
  local s = hub_state(parent)
  local v = s.room
  if not child or not v then return end
  local caps = {}
  for _, o in ipairs(ROOM_OPT) do
    local seen = (s.room_seen and s.room_seen[o[1]]) or child:get_field("room_" .. o[1]) == true
    if seen and child:get_field("room_" .. o[1]) ~= true then child:set_field("room_" .. o[1], true, { persist = true }) end
    if seen then caps[#caps + 1] = o[2] end
  end
  local sig = "lynnai-room|" .. table.concat(caps, ",")
  if applied[child.id] ~= sig then                         -- 센서가 보내는 값에 맞는 칸 구성(바뀔 때만)
    applied[child.id] = sig
    child:try_update_metadata({ profile = "lynnai-room", optional_component_capabilities = { { "main", caps } } })
  end
  mark_online(child)
  local items = { { capabilities.temperatureMeasurement.temperature, { value = math.floor(v[1] / 10 + 0.5) / 10, unit = "C" } } }
  if v[2] ~= -32768 then      -- 습도가 없는 센서(MPL3115A2 등)는 허브가 습도 자리에 -32768 을 보낸다 → 습도는 안 보낸다
    items[2] = { capabilities.relativeHumidityMeasurement.humidity, { value = math.floor(v[2] / 100 + 0.5) } }
  end
  emit_group(child, "main", items)
  -- 기압은 따로 보낸다(기압이 0.1 hPa 씩 흔들릴 때마다 온습도를 다시 보내지 않게)
  if v[3] then emit_group(child, "main", { { capabilities.atmosphericPressureMeasurement.atmosphericPressure, { value = v[3] / 10, unit = "hPa" } } }) end
end

local function on_room(parent, b)
  if #b < 4 then return end
  local s = hub_state(parent)
  local t, h = string.unpack("<i2i2", b)
  local pres
  if #b >= 6 then
    pres = string.unpack("<I2", b, 5)
    if pres == 0 then pres = nil end
  end
  s.room = { t, h, pres }
  s.room_seen = s.room_seen or {}
  if h ~= -32768 then s.room_seen.hum = true end
  if pres then s.room_seen.pres = true end
  if not visible(parent, BIT.room) then return end
  create_child(parent, ROOM_KEY, "다용도실 온습도", "lynnai-room", "sht31")
  show_room(parent)
end

-- 난방수 온도계(허브 플러그인 'water'): 공급(main)·환수(ret)·차이(diff).
-- 프로브를 하나만 달면(허브가 없는 쪽을 0x7FFF 로 보냄) 그 하나만 보이는 lynnai-water1 — 대표 칸에 그 온도.
-- 한 번이라도 둘 다 온 적이 있으면 lynnai-water(둘 중 하나가 잠깐 안 읽혀도 칸 구성은 그대로). 기기에 기억해 둔다.
-- 하나도 응답하지 않거나(허브의 고장 비트 4) 멈추면 오프라인.
local WATER_NONE = 0x7FFF
local function water_both(parent, child)
  local s = hub_state(parent)
  return s.water_both or (child and child:get_field("water_both") == true) or false
end
local function create_water(parent)
  create_child(parent, WATER_KEY, "난방수 온도", water_both(parent) and "lynnai-water" or "lynnai-water1", "ds18b20")
end
-- 실외 온도(같은 플러그인에 단 DS18B20 하나를 허브에서 '실외'로 정한 것, 0x10 셋째 값): 따로 '실외 온도' 기기(lynnai-outdoor).
-- 값이 한 번 와야 만든다. 노출은 난방수 온도계와 같은 비트(28), 고장(4)도 같이 오프라인. 나중에 값이 빠지면(0x7FFF —
-- 프로브가 안 읽히거나 역할을 풀었음) 지우지 않고 오프라인으로 둔다(루틴·기록이 끊기지 않게).
local function create_outdoor(parent)
  create_child(parent, OUTDOOR_KEY, "실외 온도", "lynnai-outdoor", "ds18b20")
end
local function show_outdoor(parent)
  local child = parent:get_child_by_parent_assigned_key(OUTDOOR_KEY)
  if not child then return end
  local v = hub_state(parent).water
  if faulty(parent, FAULT_WATER) or (v and (v[3] or WATER_NONE) == WATER_NONE) then return go_offline(child, false, true) end
  if not v then return end
  mark_online(child)
  emit_group(child, "main", { { capabilities.temperatureMeasurement.temperature, { value = math.floor(v[3] / 10 + 0.5) / 10, unit = "C" } } })
end
local function show_water(parent)
  show_outdoor(parent)                                    -- 같은 플러그인: show_water 를 부르는 곳(고장·노출·재시작)마다 같이
  local child = parent:get_child_by_parent_assigned_key(WATER_KEY)
  if child and faulty(parent, FAULT_WATER) then return go_offline(child, false, true) end
  local v = hub_state(parent).water
  if not child or not v then return end
  local both = water_both(parent, child)
  if both and not child:get_field("water_both") then child:set_field("water_both", true, { persist = true }) end
  local profile = both and "lynnai-water" or "lynnai-water1"
  if applied[child.id] ~= profile then                     -- 프로브 수에 맞는 칸 구성(바뀔 때만)
    applied[child.id] = profile
    child:try_update_metadata({ profile = profile })
  end
  mark_online(child)
  -- 표준 temperatureMeasurement(앱이 기록 그래프를 그려 줌). 집 온도에 안 섞이게 하는 건 프로필 범주(WaterHeater) 몫.
  local function temp(comp, x)
    emit_group(child, comp, { { capabilities.temperatureMeasurement.temperature, { value = math.floor(x / 10 + 0.5) / 10, unit = "C" } } })
  end
  if both then
    if v[1] ~= WATER_NONE then temp("main", v[1]) end
    if v[2] ~= WATER_NONE then temp("ret", v[2]) end
    if v[1] ~= WATER_NONE and v[2] ~= WATER_NONE then temp("diff", v[1] - v[2]) end
  else
    local one = v[1] ~= WATER_NONE and v[1] or v[2]       -- 하나뿐: 공급이든 환수든 대표 칸에
    if one ~= WATER_NONE then temp("main", one) end
  end
end

local function on_freeze(parent, b)
  if #b < 8 then return end
  local flags, now, min, on_c, set_c, n = string.unpack("<Bi2i2BBB", b)
  -- 지금·1시간 뒤는 따로 알거나 모른다(0x7FFF): 허브의 실외 센서만 있고 날씨가 없으면 지금 = 센서 값, 1시간 뒤 = 모름.
  -- 비트 8 = 지금 값이 날씨가 아니라 허브의 실외 센서(난방수 온도계 플러그인의 '실외' 프로브)에서 왔다.
  -- 비트 2(freezing) = 바깥 조건 맞음(보호 가능) — 바깥이 허브의 바깥 조건(out_c) 이하, 30 이면 늘
  local f = { enabled = flags & 1 ~= 0, freezing = flags & 2 ~= 0, sensor = flags & 8 ~= 0,
              now = (flags & 4 ~= 0 and now ~= WATER_NONE) and now / 100 or nil,
              next = min ~= WATER_NONE and min / 100 or nil, on_c = on_c, set_c = set_c, rooms = {} }
  for i = 0, n - 1 do
    local p = 9 + i * 5
    if #b < p + 4 then break end
    f.rooms[#f.rooms + 1] = { mac = string.format("%02x%02x%02x", b:byte(p + 1, p + 3)), a0 = b:byte(p + 4) }
  end
  local tail = 9 + n * 5                       -- 방 목록 뒤 한 바이트: 바깥 조건 °C(s8, 30 = 바깥과 상관없이). 옛 허브는 없음 → 0
  f.out_c = #b >= tail and string.unpack("<i1", b, tail) or 0
  hub_state(parent).freeze = f
  for bmac in pairs(hub_state(parent).boilers) do refresh_boiler(parent, bmac) end   -- 방 상태 구역(보이기·글)
  for tmac in pairs(hub_state(parent).thermos) do refresh_vboiler(parent, tmac) end
end

local function on_water(parent, b)
  if #b < 4 then return end
  local s = hub_state(parent)
  local sup, ret = string.unpack("<i2i2", b)
  local out = #b >= 6 and string.unpack("<i2", b, 5) or WATER_NONE   -- 옛 펌웨어는 공급·환수 둘뿐
  s.water = { sup, ret, out }
  if sup ~= WATER_NONE and ret ~= WATER_NONE then s.water_both = true end
  if sup ~= WATER_NONE or ret ~= WATER_NONE then s.water_seen = true end   -- 실외 프로브만 단 허브엔 난방수 기기를 안 만든다
  if out ~= WATER_NONE then s.outdoor_seen = true end
  if not visible(parent, BIT.water) then return end
  if s.water_seen then create_water(parent) end
  if s.outdoor_seen then create_outdoor(parent) end
  show_water(parent)
end

-- 도시가스 요금(기본값: 서울 코원, 한국도시가스협회 ’26.11 주택난방 · 각 시·도 보정계수 고시)
-- 수동 기본값(자동 조회 꺼짐·실패 시 폴백). SD07 경기 중부1 코원 기준.
local GAS_PREF = {
  vcf     = { key = "gasVcf",     def = 0.9939,  api = "api_vcf" },   -- 온압보정계수
  heat    = { key = "gasHeat",    def = 42.576,  api = "api_heat" },  -- 월평균 열량 MJ/N㎥
  rate    = { key = "gasRate",    def = 22.6226, api = "api_rate" },  -- 주택난방 단가 원/MJ
  base    = { key = "gasBaseFee", def = 1250,    api = "api_base" },  -- 기본료 원/월
  billday = { key = "gasBillDay", def = 8, api = "api_billday" },   -- 검침일(1~31 — 그 날이 없는 달은 마지막 날, 허브는 말일을 32 로 보냄). 허브가 알려 주면 그 값
  vat     = { key = "gasVat",     def = true },      -- 부가세 10% 포함
}
-- 요금 요소: 허브가 중계한 값(CMD 0x09)이 있으면 그 값, 아니면 수동 설정값.
local function pref(dev, p)
  if p.api then
    local a = dev and dev:get_field(p.api)
    if a ~= nil then return a end
  end
  local v = dev and dev.preferences and dev.preferences[p.key]
  if v == nil then return p.def end
  return v
end

-- 청구월 태그 "YYYY-MM": 이번 기간이 끝나는 달. 기간 = 전달 검침일 다음 날 ~ 이번 달 검침일(당일 포함).
-- 검침일이 그 달에 없는 날(말일 = 31 포함)이면 그 달 마지막 날 → "말일"이면 기간이 1일 ~ 말일이 된다. 허브(hub_tariff.c)와 같은 규칙.
local function month_days(y, m) return os.date("*t", os.time({ year = y, month = m + 1, day = 0, hour = 12 })).day end
local function period_tag(billday)
  local t = os.date("*t")
  local y, m = t.year, t.month
  if t.day > math.min(billday, month_days(y, m)) then
    m = m + 1
    if m > 12 then m, y = 1, y + 1 end
  end
  return string.format("%04d-%02d", y, m)
end
-- 옛 규칙의 태그(기간이 시작하는 달, 검침일 당일부터 새 기간) — 드라이버를 올린 직후 이번 달 기준을 잃지 않게 견줄 때만 쓴다
local function old_period_tag(billday)
  local t = os.date("*t")
  local y, m = t.year, t.month
  if t.day < billday then
    m = m - 1
    if m < 1 then m, y = 12, y - 1 end
  end
  return string.format("%04d-%02d", y, m)
end

-- 사용량 m³ → 요금(원). with_base 면 기본료 포함(이번 달), 아니면 사용요금만(지난 하루).
local function gas_won(dev, m3, with_base)
  local won = m3 * pref(dev, GAS_PREF.vcf) * pref(dev, GAS_PREF.heat) * pref(dev, GAS_PREF.rate)
  if with_base then won = won + pref(dev, GAS_PREF.base) end
  if pref(dev, GAS_PREF.vat) ~= false then won = won * 1.1 end
  return math.floor(won + 0.5)
end

local show_gas                          -- 전방 선언(위에서 먼저 쓴다)
function show_gas(parent)
  local child = parent:get_child_by_parent_assigned_key(GAS_KEY)
  if not child then return end
  local paused = ((hub_state(parent).plug_pause or 0) & FAULT_GAS) ~= 0
  if paused then
    emit(child, "main", status_cap.status("멈춤"))
    return go_offline(child, false, true)
  end
  -- 보일러를 쓰는데(연소 10분) 펄스가 없음: 기기는 온라인 그대로, 신호 칸과 요약 글자로 알린다. 휴대폰 알림은 루틴으로.
  local no_pulse = faulty(parent, FAULT_GAS)
  emit(child, "main", signal_cap.signal(no_pulse and "noPulse" or "normal"))
  local v = hub_state(parent).gas
  if not v then
    if no_pulse then emit(child, "main", status_cap.status("⚠ 계량기 펄스 없음 — 센서 확인")) end
    return
  end
  local count, reading, hour, day, flow = table.unpack(v)
  mark_online(child)
  local step_m3 = (hub_state(parent).gas_step or 10) / 1000                   -- 1펄스 = 몇 ㎥
  local m3 = (reading ~= 0xFFFFFFFF) and reading / 1000 or count * step_m3
  local function f(l) return string.format("%.2f㎥", l / 1000) end
  local function r2(l) return math.floor(l / 10 + 0.5) / 100 end     -- 리터 → ㎥, 0.01 자리로
  -- 가스 기기는 구역(component)이 main 하나다 — 구역이 여럿이면 앱이 구역마다 제목 줄(main·유량·요금)을 붙인다.
  -- 글자 상태(1D · 1H)는 팝업·기기 카드용 요약이고, 상세 화면에는 아래 숫자 카드들이 나온다(화면 구성은 프로필의 vid).
  emit(child, "main", capabilities.gasMeter.gasMeterVolume({ value = m3, unit = "m^3" }))
  -- 숫자(day·hour·flow)는 루틴 조건용이고, 화면에는 두 자리로 맞춘 글자(…Text)를 보여 준다 — 숫자는 4.70 이 4.7 로 나온다.
  local function t2(x) return string.format("%.2f", x) end
  emit(child, "main", usage_cap.day({ value = r2(day), unit = "m^3" }))
  emit(child, "main", usage_cap.dayText(t2(r2(day))))
  emit(child, "main", usage_cap.hour({ value = r2(hour), unit = "m^3" }))
  emit(child, "main", usage_cap.hourText(t2(r2(hour))))
  emit(child, "main", flow_cap.flow({ value = r2(flow), unit = "m³/h" }))
  emit(child, "main", flow_cap.flowText(t2(r2(flow))))

  -- 요금: 이번 달(청구일 기준 리셋) + 지난 하루. 누적 계량값은 펌웨어 NVS 에 남아 재부팅해도 이어진다.
  local billday = pref(child, GAS_PREF.billday)
  local tag = period_tag(billday)
  local base_m3 = child:get_field("gas_month_base")
  if child:get_field("gas_tag_v") ~= 2 then        -- 옛 규칙(기간이 시작하는 달)으로 적어 둔 태그를 한 번만 새 규칙으로 옮긴다
    if base_m3 ~= nil and child:get_field("gas_month_tag") == old_period_tag(billday) then
      -- 같은 기간이다: 이름만 바꾸고 기준은 그대로(이번 달 사용량을 0 으로 돌리지 않는다)
      child:set_field("gas_month_tag", tag, { persist = true })
    end
    child:set_field("gas_tag_v", 2, { persist = true })
  end
  -- 계량기 숫자 맞추기(관리 화면): 지침이 펄스 수와 안 맞게 뛰면 쓴 가스가 아니라 숫자를 고친 것이다 → 이번 달 기준도
  -- 그만큼 옮겨, 이번 달 사용량·요금이 이어지게 한다(안 옮기면 15㎥ → 1694㎥ 로 맞춘 순간 이번 달에 1679㎥ 를 쓴 것이 된다).
  -- 허브가 "차이를 사용량에 넣음"으로 맞추면 그만큼 펄스 수도 같이 늘려 보내므로 여기서는 뛴 것으로 보이지 않는다(쓴 것으로 센다).
  local last = child:get_field("gas_last")
  if base_m3 ~= nil and last then
    local jump = m3 - (last.m3 + (count - last.count) * step_m3)
    if math.abs(jump) > 0.5 then
      log.info(string.format("가스 계량기 지침이 %.2f㎥ 만큼 맞춰짐 — 이번 달 기준도 옮김", jump))
      base_m3 = base_m3 + jump
      child:set_field("gas_month_base", base_m3, { persist = true })
    end
  end
  child:set_field("gas_last", { m3 = m3, count = count })
  if child:get_field("gas_month_tag") ~= tag or base_m3 == nil or m3 < base_m3 then
    base_m3 = m3                                   -- 새 청구 기간·재설치·계량기 교체 → 이번 달 기준 재설정
    child:set_field("gas_month_tag", tag, { persist = true })
    child:set_field("gas_month_base", base_m3, { persist = true })
  end
  local month_m3 = m3 - base_m3
  if month_m3 < 0 then month_m3 = 0 end
  month_m3 = math.floor(month_m3 * 100 + 0.5) / 100     -- 0.01㎥ 로 반올림(부동소수점 꼬리 제거)
  -- 금액은 숫자만 보낸다(서버가 capability 의 기본 단위 "원"을 붙인다). 단위를 같이 보내면 허브가 거부한다 — 허브가
  -- 들고 있는 capability 정의가 옛것(KRW 만)이라서다. 2026-11-22 에 두 번 확인: 정의를 고친 지 2시간이 지나고 드라이버를
  -- 다시 설치해도 "Given 원 for unit. Incorrect string given" 으로 그 뒤의 요금 갱신이 전부 멈췄다.
  local month_won = gas_won(child, month_m3, true)
  local hub_period = hub_state(parent).gas_period
  if hub_period then          -- 허브가 센 값이 있으면 그것을 쓴다: 따로 세면 시작점이 달라 관리 화면과 숫자가 어긋난다
    month_m3 = math.floor(hub_period[1] / 10 + 0.5) / 100
    month_won = hub_period[2]
  end
  local day_won = gas_won(child, day / 1000, false)
  -- 사용량 경고: 이번달 예상 금액 또는 지난 24시간 요금이 설정한 기준(원) 이상이면. 기준 0 = 끔. 금액이 기준 아래로
  -- 내려가면(새 청구 기간, 하루치가 줄어듦) 저절로 풀린다. 드라이버는 휴대폰 알림을 못 보낸다 — 요약 글자에 표시하고,
  -- 알림은 루틴(조건: 사용량 경고 = 경고)으로 받는다.
  local function limit(key) return tonumber(child.preferences and child.preferences[key]) or 0 end
  local lim_m, lim_d = limit("gasWarnCost"), limit("gasWarnDayCost")
  local warn = (lim_m > 0 and month_won >= lim_m) or (lim_d > 0 and day_won >= lim_d)
  emit(child, "main", status_cap.status((no_pulse and "⚠ 계량기 펄스 없음 · " or "") .. (warn and "⚠ 사용량 경고 · " or "")
    .. "1D " .. f(day) .. " · 1H " .. f(hour)))
  emit(child, "main", alert_cap.alert(warn and "warning" or "normal"))
  -- 요금 칸 막대의 끝값 = 경고 기준. 기준이 없으면 값이 들어가는 둥근 수(1·2·5×10ⁿ, 최소 off_min). 값이 끝값을 넘으면
  -- 끝값을 값에 맞춘다(앱이 숫자를 끝값으로 잘라 보여 주지 않게).
  local function top(won, lim, off_min)
    if lim > 0 then return math.max(lim, won) end
    local n = off_min
    while n < won do
      local lead = n / 10 ^ math.floor(math.log(n, 10) + 1e-9)
      n = math.floor(n * (lead < 1.5 and 2 or lead < 3 and 2.5 or 2) + 0.5)
    end
    return n
  end
  emit(child, "main", cost_cap.monthRange({ value = { minimum = 0, maximum = top(month_won, lim_m, 50000) }, unit = "원" }))
  emit(child, "main", cost_cap.todayRange({ value = { minimum = 0, maximum = top(day_won, lim_d, 5000) }, unit = "원" }))
  emit(child, "main", cost_cap.month({ value = month_won, unit = "원" }))
  emit(child, "main", cost_cap.today({ value = day_won, unit = "원" }))
  emit(child, "main", usage_cap.period({ value = month_m3, unit = "m^3" }))     -- 이번달 사용량은 사용량 카드에
  emit(child, "main", usage_cap.periodText(t2(month_m3)))

end

local apply_tariff                     -- 아래(요금 중계)에서 정의 — 가스 기기를 만들 때 두었던 요금 메시지를 쓰려고
local function on_gas(parent, b)
  hub_state(parent).gas = { string.unpack("<I4I4I4I4I4", b) }
  -- 여섯째(있으면) = 1펄스 양(L). 옛 펌웨어는 다섯만 보낸다 → 10 L 로 본다
  hub_state(parent).gas_step = (#b >= 24) and string.unpack("<I4", b, 21) or 10
  -- 일곱째·여덟째(있으면) = 허브가 센 이번 청구 기간 사용량(L)·예상 청구액(원). 관리 화면과 같은 숫자다.
  -- v0.5 까지의 펌웨어는 안 보낸다 → 드라이버가 스스로 센다(show_gas)
  hub_state(parent).gas_period = (#b >= 32) and { string.unpack("<I4I4", b, 25) } or nil
  if not visible(parent, BIT.gas) then return end
  create_child(parent, GAS_KEY, "가스 계량기", "lynnai-gas", "gasmeter")
  local stash = hub_state(parent).tariff_msg
  if stash and parent:get_child_by_parent_assigned_key(GAS_KEY) then apply_tariff(parent, stash) end
  show_gas(parent)
end

local PLUGIN_CHILD = { { bit = 1, key = ROOM_KEY, field = "room", also = "room_seen" }, { bit = 2, key = GAS_KEY, field = "gas" },
  { bit = 4, key = WATER_KEY, field = "water", also = "water_seen" }, { bit = 4, key = OUTDOOR_KEY, field = "outdoor_seen" } }
local function on_plugins(parent, b)
  if #b == 0 then return end                         -- 빈 알림 하나로 온습도·가스 기기를 지우지 않는다
  local m = b:byte(1) or 0
  local s = hub_state(parent)
  local was = s.plug_fault or 0
  local was_pause = s.plug_pause or 0
  s.plug_fault = b:byte(2) or 0                      -- 옛 펌웨어는 첫 바이트만 보낸다 → 고장 없음
  s.plug_pause = b:byte(3) or 0                      -- 그 가운데 사용자가 멈춘 것(관리 화면의 ⏸) — 이유 글자만 다르다
  for _, p in ipairs(PLUGIN_CHILD) do
    if (m & p.bit) == 0 then
      s[p.field] = nil
      if p.also then s[p.also] = nil end
      local child = parent:get_child_by_parent_assigned_key(p.key)
      if child then delete_child(child) end
    end
  end
  if s.plug_fault ~= was or s.plug_pause ~= was_pause then                        -- 바뀐 순간에만(5분마다 오는 알림으로 값을 다시 내보내지 않게)
    show_room(parent)
    show_gas(parent)
    show_water(parent)
  end
end

-- 허브 기기 자체에 무엇을 보일지 — 허브 펌웨어가 하는 만큼만.
--   상태·모드 칸: 허브가 동작 모드를 알려 준 적이 있을 때만(v0.5 까지의 펌웨어는 알려 주지 않는다 — 빈 칸과 눌러도
--     아무 일 없는 모드 목록을 보이지 않게). 한 번 받으면 기억한다.
--   허브 온도(ESP32 칩 온도 — 방 온도와 다름): 노출 설정에서 켰을 때. LAN 허브 기기엔 온도 구역이 없다.
-- LAN 허브 기기의 목록 글(boilerStatus)은 "연결됨"·"연결 끊김"에도 쓰므로 늘 있다.
local function apply_hub_caps(parent)
  local zigbee = parent.network_type == "DEVICE_ZIGBEE"
  local main = {}
  if parent:get_field("mode_seen") then
    main = zigbee and { "connectbook02461.boilerStatus", "connectbook02461.roomStatus", "mode" }
      or { "connectbook02461.roomStatus", "mode" }
  end
  local list = { { "main", main } }
  if zigbee then
    list[#list + 1] = { "chip", visible(parent, BIT.hub_temp) and { "temperatureMeasurement" } or {} }
  end
  local sig = table.concat(main, ",") .. "|" .. (list[2] and table.concat(list[2][2], ",") or "")
  if applied[parent.id] == sig then return end
  applied[parent.id] = sig
  log.info("허브 기기 구성: " .. sig)
  parent:try_update_metadata({ profile = zigbee and "lynnai-hub" or "lynnai-hub-lan", optional_component_capabilities = list })
end

-- 이 통로에 무엇을 보일지(관리 화면 '노출'). 종류별 컨트롤 마스크 + 기기·방별 숨김.
local function on_expose(parent, b)
  if #b < 4 then return end
  local s = hub_state(parent)
  local hex = (b:gsub(".", function(c) return string.format("%02x", c:byte()) end))
  local changed = s.expose_hex ~= hex
  s.expose_hex = hex
  parse_expose(s, b)
  if changed then
    parent:set_field("expose2", hex, { persist = true })
    log.info("노출 바뀜: " .. hex)
  end
  -- show = 보여야 하나(true/false)
  local function sync(key, show, has_data, create)
    local child = parent:get_child_by_parent_assigned_key(key)
    if not show then
      if child then delete_child(child) end
    elseif not child then
      if has_data then create() end
    else
      apply_caps(parent, child)
    end
  end
  for mac in pairs(s.boilers) do
    sync(bkey(mac), shown(parent, KIND_F06, mac, 0), true, function() create_boiler(parent, mac) end)
  end
  for mac in pairs(s.thermos) do
    for _, id in ipairs(ZONE_ORDER) do
      sync(zkey(mac, id), shown(parent, KIND_F09, mac, ZONES[id].n), s.thermos[mac][id] ~= nil,
        function() create_zone(parent, mac, id) end)
    end
    local vc = parent:get_child_by_parent_assigned_key(vbkey(mac))   -- 가상 보일러도 보일러 컨트롤 노출을 따름
    if vc then apply_caps(parent, vc) end
  end
  apply_hub_caps(parent)
  sync(ROOM_KEY, visible(parent, BIT.room), s.room ~= nil, function() create_child(parent, ROOM_KEY, "다용도실 온습도", "lynnai-room", "sht31") end)
  sync(GAS_KEY, visible(parent, BIT.gas), s.gas ~= nil, function() create_child(parent, GAS_KEY, "가스 계량기", "lynnai-gas", "gasmeter") end)
  sync(WATER_KEY, visible(parent, BIT.water), s.water ~= nil and s.water_seen == true, function() create_water(parent) end)
  sync(OUTDOOR_KEY, visible(parent, BIT.water), s.water ~= nil and s.outdoor_seen == true, function() create_outdoor(parent) end)
  if changed then
    driver:call_with_delay(3, function()
      refresh_all(parent)
      show_room(parent)
      show_gas(parent)
      show_water(parent)
    end)
  end
end

-- ------------------------------------------------------------------ 명령
local function boiler_cmds(parent, list)
  send_text(parent, table.concat(list, ";"))
end

-- 보일러 레벨 상태(실보일러 or 가상보일러). 가상은 아는 필드만(온수 설정 등).
local function bstate(parent, kind, mac)
  local s = hub_state(parent)
  return kind == "vboiler" and (s.vboilers or {})[mac] or s.boilers[mac]
end

-- 이 보일러에 붙은 방들의 외출을 on 으로(이미 그 상태인 방은 빼고). 방마다 한 줄. 외출을 걸 때 꺼진 방은 건드리지 않는다.
local function outing_cmds(parent, kind, mac, on, list)
  for _, tmac in ipairs(thermos_of(parent, kind, mac)) do
    for _, id in ipairs(ZONE_ORDER) do
      local z = (hub_state(parent).thermos[tmac] or {})[id]
      if z and z.outing ~= on and (z.on or not on) then
        list[#list + 1] = string.format("f09@%s a0=%d,b3=%s", tmac, ZONES[id].a0, on and "1" or "0")
      end
    end
  end
  return list
end

local function on_switch(on)
  return function(_, device, cmd)
    local parent = parent_of(device)
    local kind, mac, id = parse_key(device.parent_assigned_child_key)
    if kind == "boiler" or kind == "vboiler" then
      if cmd.component == "heat" or cmd.component == "outing" then
        local pre, list = boiler_prefix(kind, mac), {}
        if cmd.component == "heat" then
          -- 난방 켜기 = 방들의 외출을 풀고 난방 켬(외출 스위치는 저절로 꺼짐으로 보인다). 끄기 = 난방만 끔
          if on then outing_cmds(parent, kind, mac, false, list) end
          list[#list + 1] = pre .. " b1=" .. (on and "1" or "0")
        else
          -- 외출 = 붙은 방마다 f09 a0,b3(방마다 따로 — 한 메시지가 길어지지 않게). 켜면 난방 스위치는 꺼짐으로 보인다
          outing_cmds(parent, kind, mac, on, list)
          if on and #list == 0 then log.warn("외출을 걸 방이 없음(붙은 조절기 없음, 켜진 방 없음 또는 이미 모두 외출) — 보낸 명령 없음") end
        end
        for _, c in ipairs(list) do send_text(parent, c) end
        return
      end
      for key, c in pairs(SWITCH_COMPONENT) do
        if c == cmd.component then
          return boiler_cmds(parent, { string.format("%s %s=%s", boiler_prefix(kind, mac), SWITCH[key].code, on and "1" or "0") })
        end
      end
      return
    end
    if kind ~= "zone" then return end
    if cmd.component == "reserve" then
      -- 예약은 f09 에 a0(존)+96(켜기/끄기). 켤 때는 앱처럼 97(예약 시간)도 같이 — 기억해 둔 시간, 없으면 1시간.
      -- 꺼진 방이어도 켜는 명령은 따로 보내지 않는다(예약을 걸면 기기가 켜짐으로 바꾼다).
      local z = ZONES[id]
      local zs = (hub_state(parent).thermos[mac] or {})[id] or {}
      local v = resv_hours(device:get_field("resv_iv") or (zs.reserve and zs.resv))
      local list = {}
      if on then
        list[#list + 1] = string.format("f09@%s a0=%d,96=1,97=%02x", mac, z.a0, v)
      else
        list[#list + 1] = string.format("f09@%s a0=%d,96=0", mac, z.a0)
      end
      return boiler_cmds(parent, list)
    end
    if cmd.component == "outing" then
      -- 외출은 f09(각방 조절기)에 a0(존 선택)+b3 로 보낸다(실제 앱 캡처: f09 a0=7,b3=1).
      -- f06 b3 는 이 보일러에서 안 먹힌다(실측). a0 는 이 존의 선택자.
      local z = ZONES[id]
      return boiler_cmds(parent, { string.format("f09@%s a0=%d,b3=%s", mac, z.a0, on and "1" or "0") })
    end
    -- 시간 모드(f09 b4): 켜면 그 방을 시간 모드로(꺼진 방이면 먼저 켬, 앱 캡처 f09 a0=1,b4=1). 끄면 그냥 방을 끈다.
    -- 난방(main)을 켜면 시간 모드를 풀고 온도로(b4=0). 화면에서는 둘 중 하나만 켜짐.
    local z = ZONES[id]
    local zs = (hub_state(parent).thermos[mac] or {})[id]
    local list = {}
    local time = cmd.component == "timemode"
    if on then
      -- 방을 켜면 '이 방 난방' 뜻: 짝 보일러(지정 or 하나뿐)가 꺼져 있으면 같이 켠다
      local bmac, m = the_boiler(parent, mac)
      if bmac then
        m = m or {}
        if m.power == false then list[#list + 1] = "f06@" .. bmac .. " 80=1" end
        if m.heat == false then list[#list + 1] = "f06@" .. bmac .. " b1=1" end
      end
      if zs and zs.outing then list[#list + 1] = string.format("f09@%s a0=%d,b3=0", mac, z.a0) end   -- 이 방 외출 풀기
    end
    if not (on and zs and zs.on and (time or zs.time)) then          -- 켜진 방에서 시간↔온도만 바꿀 때는 b1 을 안 보냄
      list[#list + 1] = string.format("f09@%s a0=%d,b1=%s", mac, z.a0, on and "1" or "0")
    end
    if on and time then
      list[#list + 1] = string.format("f09@%s a0=%d,b4=1", mac, z.a0)
      local want = device:get_field("tmin")                       -- 꺼져 있을 때 고른 분이 있으면 켜면서 보낸다
      if want and zs and time_min(want) ~= zs.tmin then
        list[#list + 1] = string.format("f09@%s a0=%d,da=%02x", mac, z.a0, time_min(want))
      end
    elseif on and zs and zs.time then
      list[#list + 1] = string.format("f09@%s a0=%d,b4=0", mac, z.a0)   -- 시간 → 온도
    end
    boiler_cmds(parent, list)
    driver:call_with_delay(8, function()
      sent[table.concat({ device.id, "main", "switch", "switch" }, "|")] = nil
      sent[table.concat({ device.id, "timemode", "switch", "switch" }, "|")] = nil
      refresh_zone(parent, mac, id)
    end)
  end
end

local function set_heating_setpoint(_, device, cmd)
  local parent = parent_of(device)
  local v = math.floor(cmd.args.setpoint + 0.5)
  local kind, mac, id = parse_key(device.parent_assigned_child_key)
  if kind == "zone" then
    v = math.max(5, math.min(ZONES[id].max, v))          -- 방 조절기는 5~40도
    return boiler_cmds(parent, { string.format("f09@%s a0=%d,d4=%02X", mac, ZONES[id].a0, v) })
  end
  if (kind ~= "boiler" and kind ~= "vboiler") or cmd.component ~= "heat" then return end
  local m = bstate(parent, kind, mac) or {}
  if m.heat_mode == "실내" then
    boiler_cmds(parent, { string.format("%s d4=%02X", boiler_prefix(kind, mac), snap(v, ROOM_TEMPS, m.room_set)) })
  else
    local heat = temps_of(parent, kind, mac).heat
    if not heat then return end                          -- 온수 전용 모델(ff): 난방수 조절 없음
    boiler_cmds(parent, { string.format("%s d2=%02X", boiler_prefix(kind, mac), snap(v, heat, m.ondol_set)) })
  end
end

-- 예약 시간 슬라이더: 고른 시간으로 예약을 건다(앱과 같다 — 시간만 바꾸고 예약은 안 거는 명령은 없다)
-- 예약이 꺼져 있으면 시간만 기억하고 보내지 않는다(잘못 건드려 예약이 걸리고 방이 켜지지 않게 — 사용자 결정 2026-11-23).
-- 기억한 시간은 예약을 켤 때 쓴다.
local function set_reserve_hours(_, device, cmd)
  local parent = parent_of(device)
  local kind, mac, id = parse_key(device.parent_assigned_child_key)
  if kind ~= "zone" then return end
  local v = resv_hours(cmd.args.hours)
  device:set_field("resv_iv", v, { persist = true })
  local zs = (hub_state(parent).thermos[mac] or {})[id]
  if not (zs and zs.reserve) then
    emit(device, "reserve", rh_cap.hours({ value = v, unit = "시간" }))
    return
  end
  return boiler_cmds(parent, { string.format("f09@%s a0=%d,96=1,97=%02x", mac, ZONES[id].a0, v) })
end

-- 시간 모드의 분(5~60): 시간 모드로 켜져 있으면 바로 보내고(f09 a0,da — 린나이 앱과 같다),
-- 아니면 기억만 했다가 시간 스위치를 켤 때 보낸다(예약 시간과 같은 규칙 — 잘못 건드려 방이 켜지지 않게).
local function set_time_minutes(parent, device, want)
  local kind, mac, id = parse_key(device.parent_assigned_child_key)
  if kind ~= "zone" then return end
  local v
  for _, c in ipairs(TIME_CHOICES) do
    if time_label(c) == want then v = c end
  end
  if not v then
    log.warn("모르는 시간 난방 분 무시: " .. tostring(want))
    return
  end
  local zs = (hub_state(parent).thermos[mac] or {})[id]
  if not (zs and zs.on and zs.time) then
    device:set_field("tmin", v, { persist = true })
    emit(device, "timemode", capabilities.mode.mode(time_label(v)))
    return
  end
  return boiler_cmds(parent, { string.format("f09@%s a0=%d,da=%02x", mac, ZONES[id].a0, v) })
end

local function set_heat_type(_, device, cmd)
  local kind, mac = parse_key(device.parent_assigned_child_key)
  if kind ~= "boiler" and kind ~= "vboiler" then return end
  local want = cmd.args.mode
  if want ~= "ondol" and want ~= "heat" then                    -- 표준 목록의 다른 값은 무시(난방 방식을 바꾸지 않게)
    log.warn("모르는 난방 방식 무시: " .. tostring(want))
    return
  end
  boiler_cmds(parent_of(device), { string.format("%s b4=%s", boiler_prefix(kind, mac), want == "heat" and "1" or "0") })
end

local function set_hw_setpoint(_, device, cmd)
  local parent = parent_of(device)
  local kind, mac = parse_key(device.parent_assigned_child_key)
  if kind ~= "boiler" and kind ~= "vboiler" then return end
  local m = bstate(parent, kind, mac) or {}
  local t = temps_of(parent, kind, mac)
  local want = cmd.args.setpoint
  want = has_half(t.hw) and math.floor(want * 2 + 0.5) / 2 or math.floor(want + 0.5)
  local v = snap(want, t.hw, m.hw_set)
  local whole = math.floor(v)
  -- 앱과 같이 정수 부분은 d1, 소수 자리(0.5 → 5)는 df 로(3단·7단 모델은 d1 = 단)
  boiler_cmds(parent, { string.format("%s d1=%02X,df=%X", boiler_prefix(kind, mac), whole, math.floor((v - whole) * 10 + 0.5)) })
end

local function do_refresh(_, device)
  local parent = parent_of(device)
  send_text(parent, "refresh")
  refresh_all(parent)
end

-- ------------------------------------------------------------------ 수명
local on_hub_init

local function device_init(_, device)
  if is_child(device) then
    local parent = device:get_parent_device()
    if parent then
      apply_caps(parent, device)
      refresh_all(parent)
      show_room(parent)
      show_gas(parent)
      show_water(parent)
    end
    return
  end
  on_hub_init(device)
end

-- 허브에서 기기 삭제 알림: [종류][mac3] → 그 mac 의 자식 기기(보일러·존·가상)를 모두 지운다.
local function on_forget(parent, b)
  local kind = b:byte(1)
  local mac = string.format("%02x%02x%02x", b:byte(2) or 0, b:byte(3) or 0, b:byte(4) or 0)
  local s = hub_state(parent)
  if kind == KIND_F06 then
    s.boilers[mac] = nil
  elseif kind == KIND_F09 then
    s.thermos[mac] = nil
    if s.vboilers then s.vboilers[mac] = nil end
  end
  s.online[kind .. ":" .. mac] = nil
  for _, d in ipairs(driver:get_devices()) do
    local key = d.parent_assigned_child_key
    if key then
      local _, m2 = parse_key(key)
      if m2 == mac then delete_child(d) end
    end
  end
  refresh_all(parent)
end

-- ------------------------------------------------------------------ 밖으로
local M = {}
M.is_child = is_child

function M.setup(drv, opts)
  driver = drv
  send_hook = opts.send
  on_hub_init = opts.on_hub_init
  SUFFIX = opts.suffix or ""
end

-- 허브가 중계한 가스 요금 요소(CMD 0x09): u32 x4 (보정계수·열량·단가 ×1e6, 기본료 원). 가스 기기에 캐시.
local function on_tariff(parent, b)
  return apply_tariff(parent, b)
end
apply_tariff = function(parent, b)
  if #b < 16 then return end
  local vcf_e6, heat_e6, rate_e6, base = string.unpack("<I4I4I4I4", b)
  local billday = (#b >= 20) and string.unpack("<I4", b, 17) or nil      -- 다섯째(있으면) = 허브에 설정한 검침일
  local child = parent:get_child_by_parent_assigned_key(GAS_KEY)
  if not child then                     -- 가스 기기가 아직 없으면 두었다가 만들 때 쓴다(값이 바뀔 때만 오므로 버리면 기본 요금으로 셈)
    hub_state(parent).tariff_msg = b
    return
  end
  hub_state(parent).tariff_msg = nil
  child:set_field("api_vcf", vcf_e6 / 1e6, { persist = true })
  child:set_field("api_heat", heat_e6 / 1e6, { persist = true })
  child:set_field("api_rate", rate_e6 / 1e6, { persist = true })
  child:set_field("api_base", base, { persist = true })
  if billday and billday >= 1 and billday <= 32 then child:set_field("api_billday", billday, { persist = true }) end   -- 32 = 말일
  log.info(string.format("가스 요금 중계 수신: 보정 %.4f 열량 %.3f 단가 %.4f 기본 %d",
    vcf_e6 / 1e6, heat_e6 / 1e6, rate_e6 / 1e6, base))
  show_gas(parent)
end

-- 허브의 동작 모드(CMD 0x0b): [정해 둔 모드 0 프록시|1 단독][폴백 중 0|1][자동 폴백 설정 0|1][폴백 시작 시각 u32]
--   [까닭][로그인 거절 코드]. 까닭: 1 집 Wi-Fi 끊김 · 2 서버 연결 안 됨 · 3 보안 연결 실패 · 4 로그인 거절 · 5 로그인 응답 없음
--   · 6 서버가 끊음 · 7 서버 주소 조회(DNS) 실패 (없거나 0 이면 "접속 불가"). 펌웨어 hub_proxy.c 의 fb_why_text 와 같은 말이어야 한다.
-- 허브 기기의 "모드" 는 정해 둔 모드(프록시·단독 둘뿐)이고, 지금 어떻게 동작하는지는 "상태" 글로 보인다.
--   기기 목록(boilerStatus): 프록시 모드 / 단독 모드 / 임시 단독 모드 ← 짧게, 까닭은 넣지 않는다
--   상세 화면(roomStatus):   프록시 모드 / 단독 모드 / 단독 모드 (18:25부터 린나이 서버 연결 안 됨) ← 까닭까지(줄바꿈은 앱이 안 그려서 한 줄)
--   "임시" = 프록시로 정해 뒀는데 서버에 닿지 않아 허브가 직접 받는 중(자동 폴백)
local MODE_PROXY, MODE_STANDALONE = "프록시", "단독"
local KST = 9 * 3600                         -- 허브는 한국 시각으로 동작한다(펌웨어도 KST 고정)
local function since_text(since)
  if not since or since == 0 then return "" end
  local same_day = os.date("!%Y%m%d", since + KST) == os.date("!%Y%m%d", os.time() + KST)
  local t = os.date("!*t", since + KST)
  if same_day then return string.format("%02d:%02d부터 ", t.hour, t.min) end
  return string.format("%d/%d %02d:%02d부터 ", t.month, t.day, t.hour, t.min)
end
local WHY = { "집 Wi-Fi 끊김", "린나이 서버 연결 안 됨", "린나이 서버 보안 연결 실패", "린나이 서버 로그인 거절",
  "린나이 서버 로그인 응답 없음", "린나이 서버가 연결을 끊음", "린나이 서버 주소 조회 실패" }
local function why_text(why, rc)
  local t = WHY[why]
  if not t then return "린나이 서버 접속 불가" end
  if why == 4 then return t .. "(코드 " .. rc .. ")" end
  return t
end
local function on_mode(parent, b)
  if #b < 3 then return end
  local main = parent.profile.components.main
  if not main then return end
  local standalone, fallback = b:byte(1) == 1, b:byte(2) ~= 0
  local since = #b >= 7 and string.unpack("<I4", b, 4) or 0
  local why, rc = #b >= 9 and b:byte(8) or 0, #b >= 9 and b:byte(9) or 0
  local value = standalone and MODE_STANDALONE or MODE_PROXY
  if not parent:get_field("mode_seen") then        -- 모드를 알려 주는 펌웨어다 → 상태·모드 칸을 만든다
    parent:set_field("mode_seen", true, { persist = true })
    apply_hub_caps(parent)
    -- 칸이 생기는 데는 시간이 걸린다(프로필 갱신은 비동기) → 조금 뒤에 다시 알려 달라고 한다
    driver:call_with_delay(8, function() M.request_refresh(parent) end)
  end
  if not parent:supports_capability_by_id("mode", "main") then return end   -- 아직 칸이 없음: 다음에 받을 때 채운다
  if not parent:get_field("mode_lists") then   -- 목록은 한 번만(허브가 5분마다 다시 알려 준다)
    parent:emit_component_event(main, capabilities.mode.supportedModes({ MODE_PROXY, MODE_STANDALONE }, { visibility = { displayed = false } }))
    parent:emit_component_event(main, capabilities.mode.supportedArguments({ MODE_PROXY, MODE_STANDALONE }, { visibility = { displayed = false } }))
    parent:set_field("mode_lists", true)
  end
  if parent:get_field("mode_shown") ~= value then
    parent:emit_component_event(main, capabilities.mode.mode(value))
    parent:set_field("mode_shown", value)
  end
  local short = standalone and "단독 모드" or (fallback and "임시 단독 모드" or "프록시 모드")
  local long = (fallback and not standalone)
    and ("단독 모드 (" .. since_text(since) .. why_text(why, rc) .. ")") or short
  -- 상태 글은 받을 때마다 낸다(같은 글이면 SmartThings 가 새 이벤트로 치지 않는다). LAN 드라이버는 같은 자리에
  -- "연결됨"·"연결 끊김" 을 쓰므로, 다시 붙은 뒤 허브가 알려 주는 이 글로 덮어야 한다.
  parent:emit_component_event(main, status_cap.status(short))
  parent:emit_component_event(main, room_cap.roomStatus(long))
end

local function on_boilcfg(parent, b)
  if #b < 1 then return end
  local m = b:byte(1)
  local s = hub_state(parent)
  local first = preoff_of(parent) == nil
  s.preoff = m
  if parent:get_field("preoff") ~= m then parent:set_field("preoff", m, { persist = true }) end
  s.preleft = #b >= 3 and b:byte(3) or nil                           -- 지금: 0 꺼짐, 1~60 남은 분, 255 켜짐·무제한
  local bm = #b >= 2 and b:byte(2) or 0                              -- 보일러 모드(옛 펌웨어는 1바이트 = 정하지 않음)
  if bm > 2 then bm = 0 end
  local mode_changed = bmode_of(parent) ~= bm
  if mode_changed then
    s.bmode = bm
    parent:set_field("bmode", bm, { persist = true })
    update_outing(parent)
  end
  for bmac in pairs(s.boilers) do
    if first or mode_changed then
      local child = parent:get_child_by_parent_assigned_key(bkey(bmac))
      if child then apply_caps(parent, child) end                    -- 처음 알게 됨: 칸을 내놓는다
    end
    refresh_boiler(parent, bmac)
  end
end

local function set_hub_mode(_, device, cmd)
  local parent = parent_of(device)
  local want = cmd.args.mode
  if is_child(device) and cmd.component == "timemode" then          -- 방의 시간 모드 → 1시간에 몇 분
    return set_time_minutes(parent, device, want)
  end
  if is_child(device) then                                           -- 보일러의 온수 예열 → 자동 끄기
    for _, v in ipairs(PREOFF_CHOICES) do
      if preoff_label(v) == want then return send_text(parent, "hub preoff=" .. v) end
    end
    log.warn("모르는 자동 끄기 값: " .. tostring(want))
    return
  end
  if want == MODE_PROXY then
    send_text(parent, "hub mode=proxy")
  elseif want == MODE_STANDALONE then
    send_text(parent, "hub mode=standalone")
  end
  -- 표시는 허브가 새 모드를 알려 줄 때 바뀐다(허브가 저장에 실패하면 옛 값을 다시 보내 준다)
end

-- 생존 신호(CMD 0x0a): [0][허브 칩 온도 s16, 1/100°C]. 온도는 허브가 노출 설정에서 켰을 때만 붙여 보낸다.
-- 표준 온도 클러스터의 속성 보고도 받지만(init.lua) 그건 SmartThings 쪽 바인딩이 있어야 오고, 허브가 가입 정보를
-- 되살리면 바인딩이 사라져 멈춘다 — 그래서 우리 통로로도 받는다. 20~30초마다 오므로 0.5°C 넘게 바뀌었거나 10분이
-- 지났을 때만 낸다. LAN 허브 기기에는 온도 구역이 없다.
local chip_shown = {}
local function on_alive(parent, b)
  if #b < 3 or not visible(parent, BIT.hub_temp) then return end
  local chip = parent.profile.components.chip
  if not chip then return end
  local t = string.unpack("<i2", b, 2) / 100
  local was = chip_shown[parent.id]
  if was and math.abs(t - was.t) < 0.5 and os.time() - was.at < 600 then return end
  chip_shown[parent.id] = { t = t, at = os.time() }
  parent:emit_component_event(chip, capabilities.temperatureMeasurement.temperature({ value = math.floor(t * 10 + 0.5) / 10, unit = "C" }))
end

local HANDLERS = { [CMD_ALIVE] = on_alive, [CMD_STATE] = on_state, [CMD_LINKS] = on_links, [CMD_ROOM] = on_room, [CMD_GAS] = on_gas, [CMD_WATER] = on_water,
  [CMD_PLUGINS] = on_plugins, [CMD_EXPOSE] = on_expose, [CMD_PAIRS] = on_pairs, [CMD_FORGET] = on_forget,
  [CMD_TARIFF] = on_tariff, [CMD_MODE] = on_mode, [CMD_BOILCFG] = on_boilcfg, [CMD_MODELS] = on_models,
  [CMD_LABELS] = on_labels, [CMD_BILL] = on_bill, [CMD_FREEZE] = on_freeze }

function M.info_changed(_, device, _, args)
  if not is_child(device) then return end
  for k in pairs(sent) do
    if k:sub(1, #device.id) == device.id then sent[k] = nil end
  end
  last_text[device.id] = nil
  local parent = device:get_parent_device()
  if parent then
    RW.send_prefs(parent, device, args)
    refresh_all(parent)
    show_room(parent)
    show_gas(parent)
    show_water(parent)
  end
end

function M.on_message(parent, cmd, bytes)
  local h = HANDLERS[cmd]
  if h then h(parent, bytes) end
end

function M.hub_lost(parent)
  hub_state(parent).online = {}
  refresh_all(parent)                    -- 상태를 아는 보일러·방: "연결 끊김" 표시
  -- 그 밖의 자식도 모두 오프라인으로: 센서(온습도·가스), 그리고 드라이버가 재시작해 상태를 모르는 보일러·방
  for _, d in ipairs(driver:get_devices()) do
    if is_child(d) then
      local p = d:get_parent_device()
      if p and p.id == parent.id then
        pending_off[d.id] = nil
        d:offline()
      end
    end
  end
end

function M.request_refresh(parent) send_text(parent, "refresh") end
function M._freeze_of(parent) return hub_state(parent).freeze end   -- 시험용(0x11 해독값 — 바깥 조건은 화면에 안 나온다)

M.device_init = device_init

M.capability_handlers = {
  [capabilities.switch.ID] = {
    [capabilities.switch.commands.on.NAME] = on_switch(true),
    [capabilities.switch.commands.off.NAME] = on_switch(false),
  },
  [capabilities.thermostatHeatingSetpoint.ID] = {
    [capabilities.thermostatHeatingSetpoint.commands.setHeatingSetpoint.NAME] = set_heating_setpoint,
  },
  [rh_cap.ID] = {
    [rh_cap.commands.setHours.NAME] = set_reserve_hours,
  },
  [tm_cap.ID] = {
    [tm_cap.commands.setThermostatMode.NAME] = set_heat_type,
  },
  [hw_cap.ID] = {
    [hw_cap.commands.setHeatingSetpoint.NAME] = set_hw_setpoint,
  },
  [capabilities.refresh.ID] = {
    [capabilities.refresh.commands.refresh.NAME] = do_refresh,
  },
  [capabilities.mode.ID] = {
    [capabilities.mode.commands.setMode.NAME] = set_hub_mode,
  },
}

return M
