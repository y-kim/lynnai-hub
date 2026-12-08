# Zigbee Temp/Humidity (Indoor/Outdoor) — SmartThings Edge driver

The stock SmartThings `zigbee-humidity-sensor` driver
(SmartThingsCommunity/SmartThingsEdgeDrivers, commit e08b2a4, Apache-2.0), copied as is, plus one device
setting: **Placement (Indoor/Outdoor)**, and generic support for temperature-only and humidity-only sensors. With Outdoor the device uses the `WeatherStation` category, which
the SmartThings app leaves out of its home/room temperature summary (verified in the app).

## Behaviour
- Profiles come in pairs: `<base>` = outdoor (WeatherStation), `<base>-indoor` = indoor (stock category).
- Placement is a device preference object (`connectbook02461.placement`, default Indoor) shared by all
  profiles, so it can be translated; English and Korean (설치 위치: 실내/실외) are set up.
- Every device starts Indoor (newly paired or switched in) and behaves exactly like the stock driver.
  Setting Placement to Outdoor moves it to the outdoor profile.
- Temperature/humidity/battery handling, reporting intervals and the sub-drivers (Aqara, frient, SONOFF,
  Heiman, Centralite, Plaid, PlantLink) are unchanged from the stock driver.

## Supported devices and fingerprints
Generic fingerprints only (Zigbee device id 0x0302), no manufacturer/model entries:

| Sensor | Clusters | Profile pair (indoor category) |
|---|---|---|
| temperature + humidity | 0x0402, 0x0405 (+ 0x0001 battery) | `humidity-temperature`, `humidity-temp-battery` (TempHumiditySensor) |
| temperature only | 0x0402 (+ 0x0001) | `temperature`, `temperature-battery` (TempSensor) |
| humidity only | 0x0405 (+ 0x0001) | `humidity`, `humidity-battery` (HumiditySensor / MultiFunctionalSensor) |

The first two fingerprints are the stock driver's; the other four are added. SmartThings only lets a device
switch to a driver whose fingerprints match it, so these are needed.
A temperature+humidity sensor also matches the narrower temperature-only/humidity-only fingerprints; if the
hub pairs it on a profile that does not fit its clusters, the driver moves it to the right one and redoes
the reporting setup.
A newly paired sensor that the stock driver knows by model should still go to the stock driver (a
model-specific match is preferred over a generic one; not tested here). One that only matches generically
may pick this driver; it starts Indoor, so it behaves like the stock driver, but it no longer gets the
stock driver's future updates.

## Differences from the stock driver
- `profiles/*.yml` — outdoor twin profiles (WeatherStation), the Placement preference, and the new
  temperature-only / humidity-only profiles
- `fingerprints.yml` — generic fingerprints only, pointing to `-indoor` profiles
- `src/placement.lua`, `src/profile_by_model.lua` — profile choice by placement
- `src/init.lua` — wires `driverSwitched`, `infoChanged` and the pairing fix-up; temperature min/max reads only
  when the device has temperature; logs manufacturer/model at init
- `src/frient-sensor/init.lua` — frient's own infoChanged also handles placement and skips non-numeric settings

## License
Apache-2.0 (see `LICENSE`), like the stock driver it is based on. Files changed from the stock driver say so
in their header. This folder is the exception to the repository's MIT license.

## Switching a device / tests
```
smartthings edge:drivers:switch <device id> --hub <hub id> --driver <this driver id>
python3 test/run_tests.py <lua_libs dir>     # needs lupa; 14 tests
```
To go back, switch to the stock driver (`ccea734e-e56e-4d2c-a259-3b2e1fdebd82`).
