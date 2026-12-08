-- SONOFF S60 플러그 드라이버 시험. SmartThings 의 integration_test 틀 위에서 실제 src/init.lua 를 돌린다.
-- 실행: python3 test/run_tests.py <lua_libs 폴더>
local test = require "integration_test"
local t_utils = require "integration_test.utils"
local zigbee_test_utils = require "integration_test.zigbee_test_utils"
local capabilities = require "st.capabilities"
local clusters = require "st.zigbee.zcl.clusters"
local cluster_base = require "st.zigbee.cluster_base"
local data_types = require "st.zigbee.data_types"
local base64 = require "st.base64"
local utils = require "st.utils"
local dkjson = require "dkjson"

local OnOff = clusters.OnOff
local SimpleMetering = clusters.SimpleMetering
local EWELINK = 0xFC11
local LED, CURRENT, VOLTAGE, POWER = 0x0001, 0x7004, 0x7005, 0x7006

local mock_device = test.mock_device.build_test_zigbee_device({
  profile = t_utils.get_profile_definition("sonoff-s60-plug.yml"),
  fingerprinted_endpoint_id = 0x01,
  preferences = { powerOnState = "previous", networkLed = true },
  zigbee_endpoints = {
    [1] = {
      id = 1,
      manufacturer = "SONOFF",
      model = "S60ZBTPF",
      server_clusters = { 0x0000, 0x0003, 0x0004, 0x0005, 0x0006, 0x0702, 0x0B04, 0x0B05, 0xFC57, 0xFC11 },
    },
  },
})

zigbee_test_utils.prepare_zigbee_env_info()
test.set_test_init_function(function()
  test.mock_device.add_test_device(mock_device)
end)

local function ewelink_report(attr, value)
  return { mock_device.id, zigbee_test_utils.build_attribute_report(mock_device, EWELINK,
    { { attr, data_types.Uint32.ID, value } }) }
end

local function ewelink_read(attr)
  return { mock_device.id, cluster_base.read_attribute(mock_device, data_types.ClusterId(EWELINK),
    data_types.AttributeId(attr)) }
end

local function on_off_report(on)
  return { mock_device.id, OnOff.attributes.OnOff:build_test_attr_report(mock_device, on) }
end

local function energy_report(wh)
  return { mock_device.id, SimpleMetering.attributes.CurrentSummationDelivered:build_test_attr_report(mock_device, wh) }
end

local function expect_event(event)
  test.socket.capability:__expect_send(mock_device:generate_test_message("main", event))
end

local power = capabilities.powerMeter.power
local current = capabilities.currentMeasurement.current
local voltage = capabilities.voltageMeasurement.voltage
local energy = capabilities.energyMeter.energy

test.register_coroutine_test("켜져 있을 때 전력·전류·전압 보고를 단위에 맞춰 보인다", function()
  test.socket.zigbee:__queue_receive(on_off_report(true))
  expect_event(capabilities.switch.switch.on())
  test.wait_for_events()

  test.socket.zigbee:__queue_receive(ewelink_report(POWER, 61234))      -- mW
  expect_event(power({ value = 61.2, unit = "W" }))
  test.socket.zigbee:__queue_receive(ewelink_report(CURRENT, 278))      -- mA
  expect_event(current({ value = 0.278, unit = "A" }))
  test.socket.zigbee:__queue_receive(ewelink_report(VOLTAGE, 221456))   -- mV
  expect_event(voltage({ value = 221.5, unit = "V" }))
end)

test.register_coroutine_test("꺼지면 전력·전류를 0 으로 하고, 꺼진 동안 오는 보고도 0 으로 보인다", function()
  test.socket.zigbee:__queue_receive(on_off_report(true))
  expect_event(capabilities.switch.switch.on())
  test.wait_for_events()

  test.socket.zigbee:__queue_receive(on_off_report(false))
  expect_event(capabilities.switch.switch.off())
  expect_event(power({ value = 0, unit = "W" }))
  expect_event(current({ value = 0, unit = "A" }))
  test.wait_for_events()

  -- 옛 펌웨어는 꺼진 뒤에도 마지막 값을 계속 보낸다.
  test.socket.zigbee:__queue_receive(ewelink_report(POWER, 61234))
  expect_event(power({ value = 0, unit = "W" }))
  test.socket.zigbee:__queue_receive(ewelink_report(CURRENT, 278))
  expect_event(current({ value = 0, unit = "A" }))
  -- 전압은 꺼져 있어도 그대로 보인다.
  test.socket.zigbee:__queue_receive(ewelink_report(VOLTAGE, 220000))
  expect_event(voltage({ value = 220.0, unit = "V" }))
end)

test.register_coroutine_test("꺼졌다가 켜지면 전력·전류를 바로 읽는다", function()
  test.socket.zigbee:__queue_receive(on_off_report(false))
  expect_event(capabilities.switch.switch.off())
  expect_event(power({ value = 0, unit = "W" }))
  expect_event(current({ value = 0, unit = "A" }))
  test.wait_for_events()

  test.socket.zigbee:__queue_receive(on_off_report(true))
  expect_event(capabilities.switch.switch.on())
  test.socket.zigbee:__expect_send(ewelink_read(POWER))
  test.socket.zigbee:__expect_send(ewelink_read(CURRENT))
  test.wait_for_events()

  -- 이미 켜져 있을 때 오는 주기 보고에는 다시 읽지 않는다.
  test.socket.zigbee:__queue_receive(on_off_report(true))
  expect_event(capabilities.switch.switch.on())
end)

test.register_coroutine_test("켜기·끄기 명령을 On/Off 클러스터로 보낸다", function()
  test.socket.capability:__queue_receive({ mock_device.id,
    { capability = "switch", component = "main", command = "on", args = {} } })
  test.socket.zigbee:__expect_send({ mock_device.id, OnOff.server.commands.On(mock_device) })
  test.wait_for_events()
  test.socket.capability:__queue_receive({ mock_device.id,
    { capability = "switch", component = "main", command = "off", args = {} } })
  test.socket.zigbee:__expect_send({ mock_device.id, OnOff.server.commands.Off(mock_device) })
end)

test.register_coroutine_test("누적 전력량을 kWh 로 보이고 15분마다 사용량을 보고한다", function()
  test.socket.zigbee:__queue_receive(energy_report(146200))             -- Wh (나눗수 1000)
  expect_event(energy({ value = 146.2, unit = "kWh" }))
  test.wait_for_events()

  -- 15분이 안 됐으면 사용량 보고는 없다.
  test.mock_time.advance_time(5 * 60)
  test.socket.zigbee:__queue_receive(energy_report(146250))
  expect_event(energy({ value = 146.25, unit = "kWh" }))
  test.wait_for_events()

  test.mock_time.advance_time(10 * 60)
  test.socket.zigbee:__queue_receive(energy_report(146500))
  expect_event(energy({ value = 146.5, unit = "kWh" }))
  local now = os.time()
  expect_event(capabilities.powerConsumptionReport.powerConsumption({
    start = os.date("!%Y-%m-%dT%H:%M:%SZ", now - 15 * 60),
    ["end"] = os.date("!%Y-%m-%dT%H:%M:%SZ", now - 1),
    deltaEnergy = 300.0,
    energy = 146500.0,
  }))
  test.wait_for_events()

  -- 누적값이 되돌아가면(플러그 초기화) 음수 사용량을 내지 않고 기준만 새로 잡는다.
  test.mock_time.advance_time(15 * 60)
  test.socket.zigbee:__queue_receive(energy_report(10))
  expect_event(energy({ value = 0.01, unit = "kWh" }))
end)

test.register_coroutine_test("플러그가 알려 준 나눗수를 쓴다", function()
  test.socket.zigbee:__queue_receive({ mock_device.id,
    SimpleMetering.attributes.Divisor:build_test_attr_report(mock_device, 100) })
  test.wait_for_events()
  test.socket.zigbee:__queue_receive(energy_report(1250))
  expect_event(energy({ value = 12.5, unit = "kWh" }))
end)

test.register_coroutine_test("새로 고침은 상태·전력량·전력·전류·전압을 읽는다", function()
  test.socket.zigbee:__set_channel_ordering("relaxed")
  test.socket.capability:__queue_receive({ mock_device.id,
    { capability = "refresh", component = "main", command = "refresh", args = {} } })
  test.socket.zigbee:__expect_send({ mock_device.id, OnOff.attributes.OnOff:read(mock_device) })
  test.socket.zigbee:__expect_send({ mock_device.id, SimpleMetering.attributes.CurrentSummationDelivered:read(mock_device) })
  test.socket.zigbee:__expect_send(ewelink_read(POWER))
  test.socket.zigbee:__expect_send(ewelink_read(CURRENT))
  test.socket.zigbee:__expect_send(ewelink_read(VOLTAGE))
end)

test.register_coroutine_test("설정을 바꾸면 플러그에 쓴다", function()
  test.socket.zigbee:__set_channel_ordering("relaxed")
  test.socket.environment_update:__queue_receive({ "zigbee", { hub_zigbee_id = base64.encode(zigbee_test_utils.mock_hub_eui) } })
  local info = utils.deep_copy(mock_device.raw_st_data)
  info.preferences.powerOnState = "on"
  info.preferences.networkLed = false
  test.wait_for_events()
  test.socket.device_lifecycle:__queue_receive({ mock_device.id, "infoChanged", dkjson.encode(info) })
  test.socket.zigbee:__expect_send({ mock_device.id, cluster_base.write_attribute(mock_device,
    data_types.ClusterId(OnOff.ID), data_types.AttributeId(0x4003), data_types.Enum8(0x01)) })
  test.socket.zigbee:__expect_send({ mock_device.id, cluster_base.write_attribute(mock_device,
    data_types.ClusterId(EWELINK), data_types.AttributeId(LED), data_types.Boolean(false)) })
end)

test.register_coroutine_test("처음 설정: 묶기·보고 설정·앱 설정 쓰기·읽기", function()
  test.socket.zigbee:__set_channel_ordering("relaxed")
  test.socket.device_lifecycle:__queue_receive({ mock_device.id, "doConfigure" })
  local function bind(cluster)
    test.socket.zigbee:__expect_send({ mock_device.id,
      zigbee_test_utils.build_bind_request(mock_device, zigbee_test_utils.mock_hub_eui, cluster) })
  end
  local function config(cluster, attr, min, max, dtype, change)
    test.socket.zigbee:__expect_send({ mock_device.id,
      zigbee_test_utils.build_attr_config(mock_device, cluster, attr, min, max, dtype, change) })
  end
  bind(OnOff.ID); bind(SimpleMetering.ID); bind(EWELINK)
  test.socket.zigbee:__expect_send({ mock_device.id, OnOff.attributes.OnOff:configure_reporting(mock_device, 0, 300) })
  test.socket.zigbee:__expect_send({ mock_device.id,
    SimpleMetering.attributes.CurrentSummationDelivered:configure_reporting(mock_device, 60, 300, 1) })
  config(EWELINK, POWER, 10, 600, data_types.Uint32, 500)
  config(EWELINK, CURRENT, 10, 600, data_types.Uint32, 20)
  config(EWELINK, VOLTAGE, 30, 600, data_types.Uint32, 1000)
  test.socket.zigbee:__expect_send({ mock_device.id, SimpleMetering.attributes.Multiplier:read(mock_device) })
  test.socket.zigbee:__expect_send({ mock_device.id, SimpleMetering.attributes.Divisor:read(mock_device) })
  -- 앱의 기본 설정(꺼지기 전 상태, 표시등 켬)을 플러그에 맞춘다.
  test.socket.zigbee:__expect_send({ mock_device.id, cluster_base.write_attribute(mock_device,
    data_types.ClusterId(OnOff.ID), data_types.AttributeId(0x4003), data_types.Enum8(0xFF)) })
  test.socket.zigbee:__expect_send({ mock_device.id, cluster_base.write_attribute(mock_device,
    data_types.ClusterId(EWELINK), data_types.AttributeId(LED), data_types.Boolean(true)) })
  test.socket.zigbee:__expect_send({ mock_device.id, OnOff.attributes.OnOff:read(mock_device) })
  test.socket.zigbee:__expect_send({ mock_device.id, SimpleMetering.attributes.CurrentSummationDelivered:read(mock_device) })
  test.socket.zigbee:__expect_send(ewelink_read(POWER))
  test.socket.zigbee:__expect_send(ewelink_read(CURRENT))
  test.socket.zigbee:__expect_send(ewelink_read(VOLTAGE))
  mock_device:expect_metadata_update({ provisioning_state = "PROVISIONED" })
end)

test.run_registered_tests()
