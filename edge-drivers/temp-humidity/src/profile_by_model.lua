-- Copyright 2026 lynnai-hub contributors
-- Licensed under the Apache License, Version 2.0
-- manufacturer/model (from the stock driver's fingerprints) -> outdoor profile name (= base name), used when a
-- device of one of these models is switched in or changes placement. Other models are matched by their clusters.
return {
  ["LUMI/lumi.sensor_ht.agl02"] = "humidity-temp-battery-aqara",
  ["PLAID SYSTEMS/PS-SPRZMS-01"] = "humidity-temp-battery",
  ["PLAID SYSTEMS/PS-SPRZMS-SLP1"] = "humidity-temp-battery",
  ["PLAID SYSTEMS/PS-SPRZMS-SLP3"] = "humidity-temp-battery",
  ["CentraLite/3310-S"] = "humidity-temp-battery",
  ["CentraLite/3310-G"] = "humidity-temp-battery",
  ["CentraLite/3310"] = "humidity-temp-battery",
  ["Heiman/b467083cfc864f5e826459e5d8ea6079"] = "humidity-temp-battery",
  ["HEIMAN/888a434f3cfc47f29ec4a3a03e9fc442"] = "humidity-temp-battery",
  ["HEIMAN/HT-EM"] = "humidity-temp-battery",
  ["HEIMAN/HT-EF-3.0"] = "humidity-temp-battery",
  ["frient A/S/AQSZB-110"] = "frient-airquality-humidity-temperature-battery",
  ["frient A/S/HMSZB-110"] = "frient-humidity-temperature-battery",
  ["frient A/S/HMSZB-120"] = "frient-humidity-temperature-battery",
  ["eWeLink/TH01"] = "humidity-temp-battery",
  ["eWeLink/SNZB-02P"] = "humidity-temp-battery",
  ["SONOFF/SNZB-02M"] = "humidity-temp-press-battery",
  ["SONOFF/SNZB-02DR2"] = "humidity-temp-battery",
  ["SONOFF/SNZB-02B"] = "humidity-temp-battery",
  ["SONOFF/SNZB-02UL"] = "humidity-temp-battery",
  ["Third Reality, Inc/3RTHS24BZ"] = "humidity-temp-battery",
  ["Third Reality, Inc/3RSM0147Z"] = "humidity-temp-battery",
  ["NodOn/STPH-4-1-00"] = "humidity-temp-battery",
}
