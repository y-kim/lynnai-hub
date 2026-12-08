# SONOFF S60 Zigbee Plug — SmartThings Edge driver

For the SONOFF iPlug S60ZBTPF / S60ZBTPG. Not tied to the LYNNAI hub.

- Switch, power, current, voltage (SONOFF cluster 0xFC11, reported on change: power/current 10 s–10 min,
  voltage 30 s–10 min), energy (Metering 0x0702, multiplier/divisor read from the plug).
- Energy also goes to SmartThings Energy (`powerConsumptionReport`) every 15 minutes.
- While off, power and current show 0 (plug firmware below 2.0.3 keeps reporting the last values).
- Settings: power-on state (on / off / previous, StartUpOnOff 0x4003) and the network LED.

Status: tested with the SmartThings integration_test harness only, not yet on a real plug.

```
python3 test/run_tests.py <lua_libs dir>     # needs lupa
```
