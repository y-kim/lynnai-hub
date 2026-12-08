-- Copyright 2026 lynnai-hub contributors
-- Licensed under the Apache License, Version 2.0
-- Added by this driver (not in the stock driver): indoor/outdoor placement.
-- Profiles come in pairs: <base> = outdoor (category WeatherStation, left out of the app's home/room
-- temperature summary) and <base>-indoor = indoor (same category as the stock driver).
-- Every device starts indoor (newly paired or switched in from another driver), matching the 'Placement'
-- preference default; choosing Outdoor moves it to the outdoor profile. The preference is a device
-- preference object (connectbook02461.placement) so it can carry translations (en, ko).
local PROFILE_BY_MODEL = require "profile_by_model"

local M = {}

-- A namespaced device preference is keyed by its full id; accept the bare name too.
local PREF = "connectbook02461.placement"

local function placement_of(prefs)
  return prefs and (prefs[PREF] or prefs.placement)
end

local clusters = require "st.zigbee.zcl.clusters"
local capabilities = require "st.capabilities"

local function has(device, cluster)
  return device:supports_server_cluster(cluster.ID)
end

local function base_profile(device)
  local key = tostring(device:get_manufacturer()) .. "/" .. tostring(device:get_model())
  if PROFILE_BY_MODEL[key] then return PROFILE_BY_MODEL[key] end
  local temp = has(device, clusters.TemperatureMeasurement)
  local hum = has(device, clusters.RelativeHumidity)
  local batt = has(device, clusters.PowerConfiguration)
  if temp and hum then return batt and "humidity-temp-battery" or "humidity-temperature" end
  if temp then return batt and "temperature-battery" or "temperature" end
  return batt and "humidity-battery" or "humidity"
end

local function profile_for(device, placement)
  local base = base_profile(device)
  if placement == "indoor" then return base .. "-indoor" end
  return base
end

function M.driver_switched(driver, device, event, args)
  device.log.info_with({hub_logs = true}, string.format("driverSwitched: mfr=%s model=%s",
    tostring(device:get_manufacturer()), tostring(device:get_model())))
  local placement = placement_of(device.preferences) or "indoor"
  device:try_update_metadata({profile = profile_for(device, placement), provisioning_state = "PROVISIONED"})
  device:configure()
end

function M.info_changed(driver, device, event, args)
  local old = placement_of(args and args.old_st_store and args.old_st_store.preferences)
  local now = placement_of(device.preferences)
  if now ~= nil and now ~= old then
    local profile = profile_for(device, now)
    device.log.info_with({hub_logs = true}, string.format("placement %s -> %s: profile %s",
      tostring(old), now, profile))
    device:try_update_metadata({profile = profile})
  end
end

-- At pairing: a temperature+humidity sensor also matches the narrower temperature-only (or humidity-only)
-- generic fingerprint. If the profile the hub picked lacks a capability the device has (or has one it
-- lacks), move to the right indoor profile and redo the reporting setup once the new profile is in place.
function M.added(driver, device)
  local want = {
    [capabilities.temperatureMeasurement.ID] = has(device, clusters.TemperatureMeasurement),
    [capabilities.relativeHumidityMeasurement.ID] = has(device, clusters.RelativeHumidity),
    [capabilities.battery.ID] = has(device, clusters.PowerConfiguration),
  }
  for cap, needed in pairs(want) do
    if (device:supports_capability_by_id(cap) and true or false) ~= needed then
      local placement = placement_of(device.preferences) or "indoor"
      local profile = profile_for(device, placement)
      device.log.info_with({hub_logs = true}, string.format("added: profile does not fit the device (%s), using %s", cap, profile))
      device:try_update_metadata({profile = profile})
      device.thread:call_with_delay(5, function() device:configure() end)
      return
    end
  end
end

return M
