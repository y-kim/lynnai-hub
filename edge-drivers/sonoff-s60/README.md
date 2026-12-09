# SONOFF S60 Zigbee Plug — SmartThings Edge driver

[English](#english) · [한국어](#한국어)

## English

For the SONOFF iPlug S60ZBTPF / S60ZBTPG. Not tied to the LYNNAI hub.

- Switch, power, current, voltage (SONOFF cluster 0xFC11, reported on change: power/current 10 s–10 min,
  voltage 30 s–10 min), energy (Metering 0x0702, multiplier/divisor read from the plug).
- While off, power and current show 0 (plug firmware below 2.0.3 keeps reporting the last values).
- Settings: power-on state (on / off / previous, StartUpOnOff 0x4003) and the network LED.

Status: runs on a real S60ZBTPF (switch state, power, current, voltage and energy come through). The plug counts energy in 10 Wh steps, so the total moves slowly. Not yet confirmed: the power-on state and LED settings. Also tested with the SmartThings integration_test harness.

### Install
Open the channel invite, sign in, enroll your hub and install **SONOFF S60 Zigbee Plug**:

<https://bestow-regional.api.smartthings.com/invite/Qrjp9gnaJbMq>

### Test
```
python3 test/run_tests.py <lua_libs dir>     # needs lupa
```

## 한국어

SONOFF iPlug S60ZBTPF / S60ZBTPG 용 드라이버입니다. LYNNAI 허브 없이 씁니다.

- 켜기·끄기, 전력·전류·전압(SONOFF 전용 클러스터 0xFC11, 바뀔 때 보고: 전력·전류 10초~10분, 전압 30초~10분),
  전력량(Metering 0x0702, 곱수·나눗수는 플러그에서 읽음).
- 꺼져 있는 동안 전력·전류는 0 으로 보입니다(플러그 펌웨어 2.0.3 미만은 꺼진 뒤에도 마지막 값을 계속 보냄).
- 설정: 전원이 돌아왔을 때 상태(켜짐 / 꺼짐 / 이전 상태, StartUpOnOff 0x4003), 네트워크 표시등.

상태: 실제 S60ZBTPF 에서 동작합니다(켜짐 상태·전력·전류·전압·전력량이 들어옴). 플러그가 전력량을 10 Wh 단위로 세서 누적값은 천천히 오릅니다. 전원 복구 상태·표시등 설정은 아직 확인하지 않았습니다. SmartThings integration_test 틀로도 시험했습니다.

### 설치
초대 링크를 열어 스마트싱스 계정으로 로그인하고, 허브를 등록한 뒤 **SONOFF S60 Zigbee Plug** 를 설치합니다.

<https://bestow-regional.api.smartthings.com/invite/Qrjp9gnaJbMq>

### 시험
```
python3 test/run_tests.py <lua_libs 폴더>     # lupa 필요
```
