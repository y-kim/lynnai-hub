# Zigbee Temp/Humidity (Indoor/Outdoor) — SmartThings Edge driver

[English](#english) · [한국어](#한국어)

## English

The stock SmartThings `zigbee-humidity-sensor` driver
(SmartThingsCommunity/SmartThingsEdgeDrivers, commit e08b2a4, Apache-2.0), copied as is, plus one device
setting: **Placement (Indoor/Outdoor)**, and generic support for temperature-only and humidity-only sensors. With Outdoor the device uses the `WeatherStation` category, which
the SmartThings app leaves out of its home/room temperature summary (verified in the app).

### Install
Open the channel invite, sign in, enroll your hub and install **Zigbee Temp/Humidity (Indoor/Outdoor)**:

<https://bestow-regional.api.smartthings.com/invite/Qrjp9gnaJbMq>

To use it with a sensor that is already paired, switch the device to this driver
(`smartthings edge:drivers:switch`, see below), then set Placement in the device settings.

### Behaviour
- Profiles come in pairs: `<base>` = outdoor (WeatherStation), `<base>-indoor` = indoor (stock category).
- Placement is a device preference object (`connectbook02461.placement`, default Indoor) shared by all
  profiles, so it can be translated; English and Korean (설치 위치: 실내/실외) are set up.
- Every device starts Indoor (newly paired or switched in) and behaves exactly like the stock driver.
  Setting Placement to Outdoor moves it to the outdoor profile.
- Temperature/humidity/battery handling, reporting intervals and the sub-drivers (Aqara, frient, SONOFF,
  Heiman, Centralite, Plaid, PlantLink) are unchanged from the stock driver.

### Supported devices and fingerprints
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

### Differences from the stock driver
- `profiles/*.yml` — outdoor twin profiles (WeatherStation), the Placement preference, and the new
  temperature-only / humidity-only profiles
- `fingerprints.yml` — generic fingerprints only, pointing to `-indoor` profiles
- `src/placement.lua`, `src/profile_by_model.lua` — profile choice by placement
- `src/init.lua` — wires `driverSwitched`, `infoChanged` and the pairing fix-up; temperature min/max reads only
  when the device has temperature; logs manufacturer/model at init
- `src/frient-sensor/init.lua` — frient's own infoChanged also handles placement and skips non-numeric settings

### License
Apache-2.0 (see `LICENSE`), like the stock driver it is based on. Files changed from the stock driver say so
in their header. This folder is the exception to the repository's MIT license.

### Switching a device / tests
```
smartthings edge:drivers:switch <device id> --hub <hub id> --driver <this driver id>
python3 test/run_tests.py <lua_libs dir>     # needs lupa; 14 tests
```
To go back, switch to the stock driver (`ccea734e-e56e-4d2c-a259-3b2e1fdebd82`).

## 한국어

스마트싱스 기본 `zigbee-humidity-sensor` 드라이버(SmartThingsCommunity/SmartThingsEdgeDrivers, 커밋 e08b2a4,
Apache-2.0)를 그대로 옮기고 기기 설정 **설치 위치(실내/실외)** 를 더한 것입니다. 온도만·습도만 있는 센서도 받습니다.
실외로 두면 기기 범주가 `WeatherStation` 이 되어, 스마트싱스 앱의 집·방 온도에서 빠집니다(앱에서 확인함).

### 설치
초대 링크를 열어 스마트싱스 계정으로 로그인하고, 허브를 등록한 뒤 **Zigbee Temp/Humidity (Indoor/Outdoor)** 를 설치합니다.

<https://bestow-regional.api.smartthings.com/invite/Qrjp9gnaJbMq>

이미 붙어 있는 센서에 쓰려면 기기를 이 드라이버로 옮기고(`smartthings edge:drivers:switch`, 아래 참고),
기기 설정에서 설치 위치를 고릅니다.

### 동작
- 프로필은 짝으로 있습니다: `<이름>` = 실외(WeatherStation), `<이름>-indoor` = 실내(기본 드라이버와 같은 범주).
- 설치 위치는 모든 프로필이 함께 쓰는 기기 설정 객체(`connectbook02461.placement`, 기본 실내)라 번역을 붙일 수
  있습니다. 영어와 한국어(설치 위치: 실내/실외)가 들어 있습니다.
- 모든 기기는 실내로 시작하고(새로 붙였든 옮겨 왔든) 기본 드라이버와 똑같이 동작합니다. 실외로 바꾸면 실외 프로필로 옮깁니다.
- 온도·습도·배터리 처리, 보고 주기, 하위 드라이버(Aqara·frient·SONOFF·Heiman·Centralite·Plaid·PlantLink)는 기본 드라이버와 같습니다.

### 받는 기기와 지문
범용 지문만 씁니다(Zigbee 기기 ID 0x0302). 제조사·모델 지문은 없습니다.

| 센서 | 클러스터 | 프로필 짝(실내 범주) |
|---|---|---|
| 온도+습도 | 0x0402, 0x0405 (+ 0x0001 배터리) | `humidity-temperature`, `humidity-temp-battery` (TempHumiditySensor) |
| 온도만 | 0x0402 (+ 0x0001) | `temperature`, `temperature-battery` (TempSensor) |
| 습도만 | 0x0405 (+ 0x0001) | `humidity`, `humidity-battery` (HumiditySensor / MultiFunctionalSensor) |

앞의 두 지문은 기본 드라이버의 것이고 나머지 넷을 더했습니다. 스마트싱스는 지문이 맞는 드라이버로만 기기를 옮기게 해
주므로 이 지문들이 필요합니다.
온도+습도 센서는 더 좁은 온도만·습도만 지문에도 맞습니다. 허브가 클러스터에 맞지 않는 프로필로 붙이면 드라이버가 맞는
프로필로 옮기고 보고 설정을 다시 보냅니다.
기본 드라이버가 모델로 아는 센서는 새로 붙여도 기본 드라이버로 갈 것입니다(모델 지문이 범용 지문보다 우선; 여기서
시험하지는 않음). 범용으로만 맞는 센서는 이 드라이버로 잡힐 수 있습니다. 실내로 시작하니 기본 드라이버와 똑같이
동작하지만, 기본 드라이버의 이후 업데이트는 받지 못합니다.

### 기본 드라이버와 다른 파일
- `profiles/*.yml` — 실외 짝 프로필(WeatherStation), 설치 위치 설정, 새 온도만·습도만 프로필
- `fingerprints.yml` — 범용 지문만, `-indoor` 프로필을 가리킴
- `src/placement.lua`, `src/profile_by_model.lua` — 설치 위치에 따른 프로필 고르기
- `src/init.lua` — `driverSwitched`·`infoChanged`·페어링 때 바로잡기 연결, 온도가 있는 기기만 최소·최대 온도 읽기, 시작할 때 제조사·모델을 허브 로그에
- `src/frient-sensor/init.lua` — frient 의 infoChanged 에서도 설치 위치를 처리하고 숫자 아닌 설정은 건너뜀

### 라이선스
바탕이 된 기본 드라이버처럼 Apache-2.0(`LICENSE`)입니다. 기본 드라이버에서 바꾼 파일은 머리에 그렇게 적었습니다.
저장소의 MIT 라이선스에서 이 폴더만 예외입니다.

### 기기 옮기기·시험
```
smartthings edge:drivers:switch <기기 ID> --hub <허브 ID> --driver <이 드라이버 ID>
python3 test/run_tests.py <lua_libs 폴더>     # lupa 필요, 시험 14개
```
되돌리려면 기본 드라이버(`ccea734e-e56e-4d2c-a259-3b2e1fdebd82`)로 옮깁니다.
