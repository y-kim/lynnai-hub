# LYNNAI Hub (Zigbee) — SmartThings Edge driver

Rinnai boiler and room thermostats in SmartThings through the LYNNAI hub (ESP32-C6), over Zigbee.
Shared logic is in `src/core.lua` (also used by `../lynnai-hub-lan`); hardware-free tests are in `test/`.

린나이 보일러와 각방 온도조절기를 LYNNAI 허브(ESP32-C6)를 거쳐 Zigbee 로 스마트싱스에 보이는 드라이버입니다.

## Install / 설치
Open the channel invite, sign in, enroll your hub and install **LYNNAI Hub (Zigbee)**:
초대 링크를 열어 스마트싱스 계정으로 로그인하고, 허브를 등록한 뒤 **LYNNAI Hub (Zigbee)** 를 설치합니다.

<https://bestow-regional.api.smartthings.com/invite/Qrjp9gnaJbMq>

## Test / 시험
```
python3 test/run_sim.py     # needs lupa
```
