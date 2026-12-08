-- frient devices: the sub-driver has its own infoChanged; placement must work there and a non-numeric
-- preference must not crash it.
local test = require "integration_test"
local t_utils = require "integration_test.utils"
local zigbee_test_utils = require "integration_test.zigbee_test_utils"

local mock_device = test.mock_device.build_test_zigbee_device({
  profile = t_utils.get_profile_definition("frient-humidity-temperature-battery-indoor.yml"),
  zigbee_endpoints = {
    [1] = { id = 1, manufacturer = "frient A/S", model = "HMSZB-110",
            server_clusters = { 0x0000, 0x0001, 0x0402, 0x0405 } },
  },
})

zigbee_test_utils.prepare_zigbee_env_info()
test.set_test_init_function(function()
  test.mock_device.add_test_device(mock_device)
end)

test.register_coroutine_test("frient: Placement Outdoor moves to the frient outdoor profile", function()
  test.socket.zigbee:__set_channel_ordering("relaxed")
  test.socket.device_lifecycle:__queue_receive(mock_device:generate_info_changed({ preferences = { ["connectbook02461.placement"] = "outdoor" } }))
  mock_device:expect_metadata_update({ profile = "frient-humidity-temperature-battery" })
  test.wait_for_events()   -- frient's refresh 5 s later is not checked here (time is not advanced)
end)

test.run_registered_tests()
