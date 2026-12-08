-- SONOFF iPlug S60ZBTPF / S60ZBTPG (Zigbee 스마트 플러그) SmartThings Edge 드라이버.
--
-- 이 플러그가 쓰는 클러스터:
--   0x0006 On/Off        켜기·끄기, 0x4003 = 전원이 돌아왔을 때 상태(StartUpOnOff)
--   0x0702 Metering      누적 전력량(0x0000). 곱수 1, 나눗수 1000 → kWh
--   0xFC11 SONOFF 전용   0x0001 네트워크 표시등, 0x7004 전류(mA), 0x7005 전압(mV), 0x7006 전력(mW)
-- 전용 클러스터의 속성은 제조사 코드 없이 읽고 쓴다(Zigbee2MQTT·Hubitat 과 같은 방식).
--
-- 2.0.3 보다 낮은 플러그 펌웨어는 꺼진 뒤에도 마지막 전력·전류를 계속 보고한다.
-- 그래서 꺼져 있는 동안에는 전력·전류를 0 으로 보인다.
local capabilities = require "st.capabilities"
local ZigbeeDriver = require "st.zigbee"
local defaults = require "st.zigbee.defaults"
local clusters = require "st.zigbee.zcl.clusters"
local cluster_base = require "st.zigbee.cluster_base"
local data_types = require "st.zigbee.data_types"

local OnOff = clusters.OnOff
local SimpleMetering = clusters.SimpleMetering

local EWELINK = 0xFC11
local ATTR_LED, ATTR_CURRENT, ATTR_VOLTAGE, ATTR_POWER = 0x0001, 0x7004, 0x7005, 0x7006
local ATTR_STARTUP = 0x4003
local STARTUP = { off = 0x00, on = 0x01, toggle = 0x02, previous = 0xFF }

local FIELD_MULTIPLIER, FIELD_DIVISOR = "s60_multiplier", "s60_divisor"
local FIELD_REPORT = "s60_consumption_report"      -- 마지막 사용량 보고: { t = 시각, wh = 그때 누적 Wh }
local REPORT_INTERVAL_S = 15 * 60                  -- SmartThings Energy 는 15분 단위 보고를 받는다

local function round(x, digits)
  local m = 10 ^ digits
  return math.floor(x * m + 0.5) / m
end

local function is_on(device)
  return device:get_latest_state("main", capabilities.switch.ID, capabilities.switch.switch.NAME) ~= "off"
end

local function read_ewelink(device, attr)
  return cluster_base.read_attribute(device, data_types.ClusterId(EWELINK), data_types.AttributeId(attr))
end

-- 켜짐/꺼짐 -----------------------------------------------------------------

local function on_off_handler(_, device, value)
  local on = not (value.value == false or value.value == 0)
  local was_on = is_on(device)
  device:emit_event(on and capabilities.switch.switch.on() or capabilities.switch.switch.off())
  if not on then
    device:emit_event(capabilities.powerMeter.power({ value = 0, unit = "W" }))
    device:emit_event(capabilities.currentMeasurement.current({ value = 0, unit = "A" }))
  elseif not was_on then
    -- 막 켜졌다: 다음 보고를 기다리지 않고 바로 읽는다.
    device:send(read_ewelink(device, ATTR_POWER))
    device:send(read_ewelink(device, ATTR_CURRENT))
  end
end

-- 전력·전류·전압 (전용 클러스터) --------------------------------------------

local function power_handler(_, device, value)
  local watts = is_on(device) and round(value.value / 1000, 1) or 0
  device:emit_event(capabilities.powerMeter.power({ value = watts, unit = "W" }))
end

local function current_handler(_, device, value)
  local amps = is_on(device) and round(value.value / 1000, 3) or 0
  device:emit_event(capabilities.currentMeasurement.current({ value = amps, unit = "A" }))
end

local function voltage_handler(_, device, value)
  device:emit_event(capabilities.voltageMeasurement.voltage({ value = round(value.value / 1000, 1), unit = "V" }))
end

-- 전력량 --------------------------------------------------------------------

local function iso8601(t)
  return os.date("!%Y-%m-%dT%H:%M:%SZ", t)
end

-- 15분에 한 번, 그사이 쓴 양을 SmartThings Energy 로 보낸다.
local function report_consumption(device, wh)
  local now = os.time()
  local last = device:get_field(FIELD_REPORT)
  if last == nil or wh < last.wh then              -- 처음이거나 누적값이 되돌아감: 기준만 새로 잡는다
    device:set_field(FIELD_REPORT, { t = now, wh = wh }, { persist = true })
    return
  end
  if now - last.t < REPORT_INTERVAL_S then return end
  device:emit_event(capabilities.powerConsumptionReport.powerConsumption({
    start = iso8601(last.t),
    ["end"] = iso8601(now - 1),
    deltaEnergy = round(wh - last.wh, 1),
    energy = round(wh, 1),
  }))
  device:set_field(FIELD_REPORT, { t = now, wh = wh }, { persist = true })
end

local function energy_handler(_, device, value)
  local multiplier = device:get_field(FIELD_MULTIPLIER) or 1
  local divisor = device:get_field(FIELD_DIVISOR) or 1000
  local kwh = value.value * multiplier / divisor
  device:emit_event(capabilities.energyMeter.energy({ value = round(kwh, 3), unit = "kWh" }))
  report_consumption(device, kwh * 1000)
end

local function multiplier_handler(_, device, value)
  if value.value and value.value > 0 then
    device:set_field(FIELD_MULTIPLIER, value.value, { persist = true })
  end
end

local function divisor_handler(_, device, value)
  if value.value and value.value > 0 then
    device:set_field(FIELD_DIVISOR, value.value, { persist = true })
  end
end

-- 설정 ----------------------------------------------------------------------

local function write_startup(device, name)
  local v = STARTUP[name]
  if v == nil then return end
  device:send(cluster_base.write_attribute(device, data_types.ClusterId(OnOff.ID),
    data_types.AttributeId(ATTR_STARTUP), data_types.Enum8(v)))
end

local function write_led(device, on)
  if on == nil then return end
  device:send(cluster_base.write_attribute(device, data_types.ClusterId(EWELINK),
    data_types.AttributeId(ATTR_LED), data_types.Boolean(on)))
end

local function info_changed(_, device, _, args)
  local old = (args.old_st_store and args.old_st_store.preferences) or {}
  local new = device.preferences or {}
  if new.powerOnState ~= old.powerOnState then write_startup(device, new.powerOnState) end
  if new.networkLed ~= old.networkLed then write_led(device, new.networkLed) end
end

-- 새로 고침·처음 설정 ---------------------------------------------------------

local function do_refresh(_, device)
  device:send(OnOff.attributes.OnOff:read(device))
  device:send(SimpleMetering.attributes.CurrentSummationDelivered:read(device))
  device:send(read_ewelink(device, ATTR_POWER))
  device:send(read_ewelink(device, ATTR_CURRENT))
  device:send(read_ewelink(device, ATTR_VOLTAGE))
end

local function do_configure(driver, device)
  device:configure()                               -- 묶기 + 아래 cluster_configurations 의 보고 설정
  device:send(SimpleMetering.attributes.Multiplier:read(device))
  device:send(SimpleMetering.attributes.Divisor:read(device))
  -- 앱에 보이는 설정과 플러그의 실제 설정을 맞춘다.
  local prefs = device.preferences or {}
  write_startup(device, prefs.powerOnState)
  write_led(device, prefs.networkLed)
  do_refresh(driver, device)
end

local driver_template = {
  supported_capabilities = {
    capabilities.switch,
    capabilities.powerMeter,
    capabilities.energyMeter,
    capabilities.voltageMeasurement,
    capabilities.currentMeasurement,
    capabilities.powerConsumptionReport,
    capabilities.refresh,
  },
  -- 보고 설정: 기기가 그 capability 를 가지면 device:configure() 때 묶기와 함께 보낸다.
  -- (On/Off 보고는 아래 기본 핸들러 등록이 넣는다.)
  cluster_configurations = {
    [capabilities.powerMeter.ID] = {
      { cluster = EWELINK, attribute = ATTR_POWER, minimum_interval = 10, maximum_interval = 600,
        data_type = data_types.Uint32, reportable_change = 500 },      -- 0.5 W
    },
    [capabilities.currentMeasurement.ID] = {
      { cluster = EWELINK, attribute = ATTR_CURRENT, minimum_interval = 10, maximum_interval = 600,
        data_type = data_types.Uint32, reportable_change = 20 },       -- 0.02 A
    },
    [capabilities.voltageMeasurement.ID] = {
      { cluster = EWELINK, attribute = ATTR_VOLTAGE, minimum_interval = 30, maximum_interval = 600,
        data_type = data_types.Uint32, reportable_change = 1000 },     -- 1 V
    },
    [capabilities.energyMeter.ID] = {
      { cluster = SimpleMetering.ID, attribute = SimpleMetering.attributes.CurrentSummationDelivered.ID,
        minimum_interval = 60, maximum_interval = 300,
        data_type = data_types.Uint48, reportable_change = 1 },        -- 1 Wh
    },
  },
  zigbee_handlers = {
    attr = {
      [OnOff.ID] = {
        [OnOff.attributes.OnOff.ID] = on_off_handler,
      },
      [SimpleMetering.ID] = {
        [SimpleMetering.attributes.CurrentSummationDelivered.ID] = energy_handler,
        [SimpleMetering.attributes.Multiplier.ID] = multiplier_handler,
        [SimpleMetering.attributes.Divisor.ID] = divisor_handler,
      },
      [EWELINK] = {
        [ATTR_POWER] = power_handler,
        [ATTR_CURRENT] = current_handler,
        [ATTR_VOLTAGE] = voltage_handler,
      },
    },
  },
  capability_handlers = {
    [capabilities.refresh.ID] = {
      [capabilities.refresh.commands.refresh.NAME] = do_refresh,
    },
  },
  lifecycle_handlers = {
    doConfigure = do_configure,
    infoChanged = info_changed,
  },
  health_check = false,
}

-- 켜기·끄기 명령과 On/Off 보고 설정은 기본 것을 쓴다(위에 적은 핸들러는 덮어쓰지 않는다).
defaults.register_for_default_handlers(driver_template, { capabilities.switch })

local driver = ZigbeeDriver("sonoff-s60-plug", driver_template)
driver:run()
