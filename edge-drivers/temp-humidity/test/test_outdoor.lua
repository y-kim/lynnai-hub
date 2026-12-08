-- Tests for the indoor/outdoor driver: runs the real src/init.lua on the SmartThings integration_test harness.
-- Run: python3 test/run_tests.py <lua_libs dir>
local test = require "integration_test"
local t_utils = require "integration_test.utils"
local zigbee_test_utils = require "integration_test.zigbee_test_utils"
local capabilities = require "st.capabilities"
local clusters = require "st.zigbee.zcl.clusters"

local mock_device = test.mock_device.build_test_zigbee_device({
  profile = t_utils.get_profile_definition("humidity-temp-battery.yml"),
  zigbee_endpoints = {
    [1] = {
      id = 1,
      manufacturer = "_TZ3000_test",
      model = "TS0201",
      server_clusters = { 0x0000, 0x0001, 0x0402, 0x0405 },
    },
  },
})

zigbee_test_utils.prepare_zigbee_env_info()
test.set_test_init_function(function()
  test.mock_device.add_test_device(mock_device)
end)

local BASES = { "humidity-temp-battery", "humidity-temperature", "humidity-battery",
                "humidity-temp-battery-aqara", "humidity-temp-press-battery",
                "frient-humidity-temperature-battery", "frient-airquality-humidity-temperature-battery",
                "temperature-battery", "temperature", "humidity" }

local function read_profile(name)
  local fh = assert(io.open("../profiles/" .. name .. ".yml"))
  local text = fh:read("a"); fh:close()
  local cats = {}
  for cat in text:gmatch("categories:%s*%-%s*name:%s*(%w+)") do cats[#cats + 1] = cat end
  assert(#cats == 1, name .. " category count " .. #cats)
  local pref = text:match("preferenceId: (connectbook02461%.placement)")
  return cats[1], pref
end

test.register_coroutine_test("outdoor profiles are WeatherStation, indoor ones keep the stock category, all use the shared Placement preference", function()
  for _, base in ipairs(BASES) do
    local cat, default = read_profile(base)
    assert(cat == "WeatherStation", base .. " category is " .. cat)
    assert(default, base .. " has no Placement preference")
    local icat, idefault = read_profile(base .. "-indoor")
    assert(icat ~= "WeatherStation", base .. "-indoor category is WeatherStation")
    assert(idefault, base .. "-indoor has no Placement preference")
  end
end)

local function expect_configure()
  test.socket.zigbee:__set_channel_ordering("relaxed")
  test.socket.zigbee:__expect_send({ mock_device.id,
    zigbee_test_utils.build_bind_request(mock_device, zigbee_test_utils.mock_hub_eui, clusters.TemperatureMeasurement.ID) })
  test.socket.zigbee:__expect_send({ mock_device.id,
    clusters.TemperatureMeasurement.attributes.MeasuredValue:configure_reporting(mock_device, 30, 600, 100) })
  test.socket.zigbee:__expect_send({ mock_device.id,
    zigbee_test_utils.build_bind_request(mock_device, zigbee_test_utils.mock_hub_eui, clusters.RelativeHumidity.ID) })
  test.socket.zigbee:__expect_send({ mock_device.id,
    clusters.RelativeHumidity.attributes.MeasuredValue:configure_reporting(mock_device, 30, 3600, 100) })
  test.socket.zigbee:__expect_send({ mock_device.id,
    zigbee_test_utils.build_bind_request(mock_device, zigbee_test_utils.mock_hub_eui, clusters.PowerConfiguration.ID) })
  test.socket.zigbee:__expect_send({ mock_device.id,
    clusters.PowerConfiguration.attributes.BatteryPercentageRemaining:configure_reporting(mock_device, 30, 21600, 1) })
end

test.register_coroutine_test("switched in from another driver: indoor profile and reporting reconfigured", function()
  test.socket.device_lifecycle:__queue_receive({ mock_device.id, "driverSwitched" })
  mock_device:expect_metadata_update({ profile = "humidity-temp-battery-indoor", provisioning_state = "PROVISIONED" })
  expect_configure()
end)

test.register_coroutine_test("Placement Indoor -> indoor profile, back to Outdoor -> outdoor profile", function()
  test.socket.device_lifecycle:__queue_receive(mock_device:generate_info_changed({ preferences = { ["connectbook02461.placement"] = "indoor" } }))
  mock_device:expect_metadata_update({ profile = "humidity-temp-battery-indoor" })
  test.wait_for_events()
  test.socket.device_lifecycle:__queue_receive(mock_device:generate_info_changed({ preferences = { ["connectbook02461.placement"] = "outdoor" } }))
  mock_device:expect_metadata_update({ profile = "humidity-temp-battery" })
end)

test.register_coroutine_test("other preference changes leave the profile alone", function()
  test.socket.device_lifecycle:__queue_receive(mock_device:generate_info_changed({ preferences = { tempOffset = 1.5 } }))
end)

test.register_coroutine_test("temperature, humidity and battery reports match the stock driver", function()
  test.socket.zigbee:__queue_receive({ mock_device.id,
    clusters.TemperatureMeasurement.attributes.MeasuredValue:build_test_attr_report(mock_device, 850) })
  mock_device:expect_native_attr_handler_registration("temperatureMeasurement", "temperature")
  test.socket.capability:__expect_send(mock_device:generate_test_message("main",
    capabilities.temperatureMeasurement.temperature({ value = 8.5, unit = "C" })))
  test.wait_for_events()
  test.socket.zigbee:__queue_receive({ mock_device.id,
    clusters.RelativeHumidity.attributes.MeasuredValue:build_test_attr_report(mock_device, 8300) })
  test.socket.capability:__expect_send(mock_device:generate_test_message("main",
    capabilities.relativeHumidityMeasurement.humidity({ value = 83 })))
  test.wait_for_events()
  test.socket.zigbee:__queue_receive({ mock_device.id,
    clusters.PowerConfiguration.attributes.BatteryPercentageRemaining:build_test_attr_report(mock_device, 200) })
  test.socket.capability:__expect_send(mock_device:generate_test_message("main", capabilities.battery.battery(100)))
end)

test.run_registered_tests()
