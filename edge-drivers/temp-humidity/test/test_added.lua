-- Pairing fix-up: a temperature+humidity sensor that the hub put on a narrower profile.
local test = require "integration_test"
local t_utils = require "integration_test.utils"
local zigbee_test_utils = require "integration_test.zigbee_test_utils"
local capabilities = require "st.capabilities"
local clusters = require "st.zigbee.zcl.clusters"

local mock_device = test.mock_device.build_test_zigbee_device({
  profile = t_utils.get_profile_definition("temperature-battery-indoor.yml"),
  zigbee_endpoints = {
    [1] = { id = 1, manufacturer = "Acme", model = "TH1", server_clusters = { 0x0000, 0x0001, 0x0402, 0x0405 } },
  },
})

zigbee_test_utils.prepare_zigbee_env_info()
test.set_test_init_function(function()
  test.mock_device.add_test_device(mock_device)
end)

test.register_coroutine_test("added: temp+humidity sensor that got the temperature-only profile moves to humidity-temp-battery-indoor", function()
  test.socket.zigbee:__set_channel_ordering("relaxed")
  test.socket.device_lifecycle:__queue_receive({ mock_device.id, "added" })
  test.socket.zigbee:__expect_send({ mock_device.id, clusters.TemperatureMeasurement.attributes.MaxMeasuredValue:read(mock_device) })
  test.socket.zigbee:__expect_send({ mock_device.id, clusters.TemperatureMeasurement.attributes.MinMeasuredValue:read(mock_device) })
  mock_device:expect_metadata_update({ profile = "humidity-temp-battery-indoor" })
  test.wait_for_events()   -- the delayed configure (5 s) is not checked here
end)

test.run_registered_tests()
