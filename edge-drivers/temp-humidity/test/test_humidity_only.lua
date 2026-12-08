-- Humidity-only sensor without battery.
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
  profile = without_placement(t_utils.get_profile_definition("humidity-indoor.yml")),
  zigbee_endpoints = {
    [1] = { id = 1, manufacturer = "Acme", model = "H1", server_clusters = { 0x0000, 0x0405 } },
  },
})

zigbee_test_utils.prepare_zigbee_env_info()
test.set_test_init_function(function()
  test.mock_device.add_test_device(mock_device)
end)

test.register_coroutine_test("humidity-only: switched in -> humidity-indoor profile (no battery)", function()
  test.socket.zigbee:__set_channel_ordering("relaxed")
  test.socket.device_lifecycle:__queue_receive({ mock_device.id, "driverSwitched" })
  mock_device:expect_metadata_update({ profile = "humidity-indoor", provisioning_state = "PROVISIONED" })
  test.socket.zigbee:__expect_send({ mock_device.id,
    zigbee_test_utils.build_bind_request(mock_device, zigbee_test_utils.mock_hub_eui, clusters.RelativeHumidity.ID) })
  test.socket.zigbee:__expect_send({ mock_device.id,
    clusters.RelativeHumidity.attributes.MeasuredValue:configure_reporting(mock_device, 30, 3600, 100) })
end)

test.register_coroutine_test("humidity-only: added sends no temperature reads", function()
  test.socket.device_lifecycle:__queue_receive({ mock_device.id, "added" })
end)

test.register_coroutine_test("humidity-only: reports", function()
  test.socket.zigbee:__queue_receive({ mock_device.id,
    clusters.RelativeHumidity.attributes.MeasuredValue:build_test_attr_report(mock_device, 5500) })
  test.socket.capability:__expect_send(mock_device:generate_test_message("main",
    capabilities.relativeHumidityMeasurement.humidity({ value = 55 })))
end)

test.run_registered_tests()
