-- Temperature-only sensor (temperature + battery clusters).
local test = require "integration_test"
local t_utils = require "integration_test.utils"
local zigbee_test_utils = require "integration_test.zigbee_test_utils"
local capabilities = require "st.capabilities"
local clusters = require "st.zigbee.zcl.clusters"

-- Like a device switched in from another driver: its profile has no 'placement' preference.
local function without_placement(profile)
  local prefs = {}
  for key, pref in pairs(profile.preferences or {}) do
    if pref.name ~= "placement" then prefs[key] = pref end
  end
  profile.preferences = prefs
  return profile
end

local mock_device = test.mock_device.build_test_zigbee_device({
  profile = without_placement(t_utils.get_profile_definition("temperature-battery-indoor.yml")),
  zigbee_endpoints = {
    [1] = { id = 1, manufacturer = "Acme", model = "T1", server_clusters = { 0x0000, 0x0001, 0x0402 } },
  },
})

zigbee_test_utils.prepare_zigbee_env_info()
test.set_test_init_function(function()
  test.mock_device.add_test_device(mock_device)
end)

test.register_coroutine_test("temperature-only: switched in -> temperature-battery-indoor profile", function()
  test.socket.zigbee:__set_channel_ordering("relaxed")
  test.socket.device_lifecycle:__queue_receive({ mock_device.id, "driverSwitched" })
  mock_device:expect_metadata_update({ profile = "temperature-battery-indoor", provisioning_state = "PROVISIONED" })
  test.socket.zigbee:__expect_send({ mock_device.id,
    zigbee_test_utils.build_bind_request(mock_device, zigbee_test_utils.mock_hub_eui, clusters.TemperatureMeasurement.ID) })
  test.socket.zigbee:__expect_send({ mock_device.id,
    clusters.TemperatureMeasurement.attributes.MeasuredValue:configure_reporting(mock_device, 30, 600, 100) })
  test.socket.zigbee:__expect_send({ mock_device.id,
    zigbee_test_utils.build_bind_request(mock_device, zigbee_test_utils.mock_hub_eui, clusters.PowerConfiguration.ID) })
  test.socket.zigbee:__expect_send({ mock_device.id,
    clusters.PowerConfiguration.attributes.BatteryPercentageRemaining:configure_reporting(mock_device, 30, 21600, 1) })
end)

test.register_coroutine_test("temperature-only: Placement Outdoor -> temperature-battery, Indoor -> -indoor", function()
  test.socket.device_lifecycle:__queue_receive(mock_device:generate_info_changed({ preferences = { ["connectbook02461.placement"] = "outdoor" } }))
  mock_device:expect_metadata_update({ profile = "temperature-battery" })
  test.wait_for_events()
  test.socket.device_lifecycle:__queue_receive(mock_device:generate_info_changed({ preferences = { ["connectbook02461.placement"] = "indoor" } }))
  mock_device:expect_metadata_update({ profile = "temperature-battery-indoor" })
end)

test.register_coroutine_test("temperature-only: added with a fitting profile -> no profile change", function()
  test.socket.zigbee:__set_channel_ordering("relaxed")
  test.socket.device_lifecycle:__queue_receive({ mock_device.id, "added" })
  test.socket.zigbee:__expect_send({ mock_device.id, clusters.TemperatureMeasurement.attributes.MaxMeasuredValue:read(mock_device) })
  test.socket.zigbee:__expect_send({ mock_device.id, clusters.TemperatureMeasurement.attributes.MinMeasuredValue:read(mock_device) })
end)

test.register_coroutine_test("temperature-only: reports", function()
  test.socket.zigbee:__queue_receive({ mock_device.id,
    clusters.TemperatureMeasurement.attributes.MeasuredValue:build_test_attr_report(mock_device, -350) })
  mock_device:expect_native_attr_handler_registration("temperatureMeasurement", "temperature")
  test.socket.capability:__expect_send(mock_device:generate_test_message("main",
    capabilities.temperatureMeasurement.temperature({ value = -3.5, unit = "C" })))
end)

test.run_registered_tests()
