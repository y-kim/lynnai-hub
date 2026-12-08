# lynnai-hub

<img src="images/icon.svg" width="96" align="right" alt="LYNNAI Hub 아이콘">

린나이 Wi-Fi 보일러 조절기·각방 온도 조절기를 스마트싱스·홈 어시스턴트에 연결해 주는 ESP32-C6 기반 허브입니다.
기기와 린나이 클라우드 사이에 자리 잡아, 린나이 스마트링크 앱과 함께 쓰는 방식(프록시 모드)과 클라우드 없이 혼자 동작하는
방식(단독 모드)을 모두 지원합니다. 스마트싱스와는 Zigbee 또는 LAN으로, 홈 어시스턴트와는 LAN으로 통신합니다.

An ESP32‑C6‑based hub that connects Rinnai Wi‑Fi boiler controllers and room thermostats to SmartThings and Home
Assistant. Sitting between the devices and the Rinnai cloud, it can work alongside the Rinnai SmartLink app (proxy
mode) or run on its own without the cloud (standalone mode). It talks to SmartThings over Zigbee or LAN, and to Home
Assistant over LAN. **[More in English ↓](#english)**

> ⚠️ 리버스 엔지니어링으로 만든 **비공식** 프로젝트입니다. 린나이와 아무런 관계가 없으며, 잘못된 동작으로 생길 수 있는
> 문제에 대해 보증하지 않습니다. 본인 소유 기기에 본인 책임으로 사용해 주세요.
>
> ⚠️ An **unofficial** project built by reverse engineering. It has no connection with Rinnai, and there is no warranty
> for any problem caused by malfunction. Use it only on devices you own, at your own risk.
> It is made for Rinnai boilers sold in Korea, so the documentation is mostly in Korean. If you need more English
> documentation, please [open an issue](https://github.com/y-kim/lynnai-hub/issues).

**ESP32 허브** — [설치·운영 안내](docs/esp32-hub.md)

![구성도: 보일러 제어기(WF-S6000 등)·각방 온도 조절기(RICH-WCR(N) 등) → Wi-Fi(허브 AP) → LYNNAI 허브(ESP32-C6) → 집 Wi-Fi → 공유기 → 인터넷 → 린나이 클라우드(프록시 모드), 허브 → Zigbee → 스마트싱스 허브 → 스마트싱스 앱](images/overview.svg)

**NAS 허브** (ESP32 없이 NAS 도커로) — [설치·운영 안내](docs/nas-hub.md)

![NAS 허브 구성도: 집 안 기기는 공유기가 알려 준 DNS 서버(NAS 를 가리킴)에 주소를 묻는다. NAS 에 DNS 서버와 LYNNAI 허브가 Docker 로 돈다. 린나이 기기(보일러 제어기·각방 온도 조절기)의 rkiot.net 은 NAS 주소로 답해 LYNNAI 허브로, 스마트폰의 rkiot.net·google.com 은 진짜 주소 그대로 인터넷으로 간다. 허브 → LAN → 스마트싱스, 프록시 모드에서는 허브 → 린나이 클라우드](images/overview-nas.svg)

**Home Assistant** — [맞춤 통합(시험판)](docs/home-assistant.md): 허브의 LAN 통로에 붙어 방·보일러·센서·가스 계량기를 올립니다.

## 빠른 시작

자세한 내용(설치·연결·초기화·고장 분석)은 **[docs/esp32-hub.md](docs/esp32-hub.md)** 를 참고하세요.

1. **펌웨어 쓰기**: ESP32-C6-DevKitC-1 에 릴리즈 이미지를 올립니다(esptool 또는 브라우저 웹 플래셔).
2. **첫 설정**: 휴대폰을 허브가 띄우는 `LYNNAI-SETUP-…` AP 에 연결하면 첫 설정 페이지가 뜹니다. 집 Wi-Fi·허브 AP·관리자
   암호를 넣고 저장합니다.
3. **스마트싱스 드라이버 설치**: 초대 링크 <https://bestow-regional.api.smartthings.com/invite/Qrjp9gnaJbMq> 로
   드라이버 *LYNNAI Hub (Zigbee)* 를 설치합니다.
4. **스마트싱스에 허브 추가**: 스마트싱스 앱에서 **기기 추가 → 주변 기기 검색**을 연 뒤, 허브의 BOOT 버튼을 **짧게**
   누르거나 허브 관리 화면에서 **Zigbee 가입 시도**를 누릅니다.
5. **린나이 기기 등록** — 동작 모드에 따라 둘 중 하나:
   - **프록시 모드**: 린나이 스마트링크 앱에서 기기를 등록하면서 Wi-Fi 로 허브 AP 를 고릅니다.
     그러면 허브 관리 화면의 **등록 대기**에 기기가 나타나니 **등록**을 누릅니다.
   - **단독 모드**: 보일러·온도 조절기를 Wi-Fi 설정 모드로 바꾸고 허브의 BOOT 버튼을 **길게(3초)**
     누르면 허브가 기기를 자동으로 설정합니다.

## 시험한 기기

| 구분 | 모델 |
|---|---|
| 보일러 제어기 | 린나이 **WF-S6000** |
| 온도 제어기 | 린나이 **RICH-WCR(N)** (각방) |
| 허브 보드 | ESP32-C6-DevKitC-1 v1.2 |
| 스마트싱스 | 스마트싱스 스테이션, 스마트 홈 허브(V4) |

다른 모델은 확인하지 않았습니다. 자세한 내용은 [docs/esp32-hub.md 1.1](docs/esp32-hub.md#11-시험한-기기)을 참고하세요.

## 주요 기능

- **스마트싱스·홈 어시스턴트 기기**: 허브, 보일러, 각방 온도 조절기, 온습도계, 난방수 온도계, 가스 계량기를 기기로
  올립니다.
- **자동화(드라이버 내장)**: 모든 방이 꺼지면 보일러 난방을 끄고, 방이 켜지면 다시 켭니다.
- **자동 단독 동작**: 프록시 모드에서 린나이 클라우드에 접속되지 않으면 자동으로 단독 모드로 바꿔, 스마트싱스·홈
  어시스턴트로 끊김 없이 제어할 수 있습니다. 서버가 돌아오면 스스로 프록시 모드로 돌아갑니다([동작 모드](#동작-모드)).
- **관리 화면** `http://<허브IP>/admin`: 동작 모드, 연결 방식, 연결된 기기, 플러그인, 가스 요금 등을 설정할 수 있습니다.
- **서버 연동**: `/api/v1/state`(JSON)·`/metrics`(Prometheus)·`/api/events`·`/api/stats` 로 상태를 가져갈 수 있고,
  NAS 기록기 `server/lynnai-hub-watch` 로 기록을 모을 수 있습니다.
- **고장 진단**: LED 오류 코드(빨강 N번 깜빡), USB 시리얼 `diag`, PC 진단 스크립트 `tools/hub_doctor.py` 로 문제를
  진단할 수 있습니다.
- **외부 통신**: 허브가 밖으로 보내는 통신은 린나이 클라우드(프록시 모드일 때), 가스 요금 서버 `gas.yangsu.kim`(가스
  계량기나 보일러가 있을 때 — 단가를 받고, 청구 기간이 끝나면 그 기간 사용량·구역을 보내 청구액을 확인), NTP 뿐입니다.
  자세한 내용은 [docs/esp32-hub.md 7장](docs/esp32-hub.md#7-보안-메모)을 참고하세요.

## 스크린샷

스마트싱스 앱에서 보이는 화면입니다(실제 화면을 따라 그린 그림).

<table>
  <tr>
    <td valign="top" width="33%">
      <img src="images/screen-devices.svg" alt="기기 목록 화면: 방마다 각방 온도조절기(현재 온도와 난방·예약·꺼짐 상태), 다용도실에 LYNNAI Hub·보일러 컨트롤러·가스 계량기·온습도계 카드">
      <br><br>
      <img src="images/screen-gas.svg" alt="가스 계량기 화면: 24시간·1시간·이번달 사용량, 계량기 지침, 유량, 이번달 예상 금액과 지난 24시간 요금(금액 옆 막대의 끝은 사용량 경고 기준)">
    </td>
    <td valign="top" width="33%">
      <img src="images/screen-boiler.svg" alt="보일러 컨트롤러 화면: 전원·난방·외출·온수·온수 예열 구역마다 켜짐/꺼짐 스위치, 난방 구역에 난방수 온도 설정, 온수 구역에 온수 온도 설정(각방 온도 조절기가 없는 보일러는 난방 구역에 온도조절 모드가 더 나온다)">
    </td>
    <td valign="top" width="33%">
      <img src="images/screen-thermostat.svg" alt="각방 온도조절기 화면: 난방 스위치와 실내 온도, 난방 온도 설정, 외출 스위치, 예약 스위치와 예약 시간(1~24시간)">
    </td>
  </tr>
</table>

왼쪽 위부터 기기 목록, 그 아래 가스 계량기, 가운데 보일러 컨트롤러, 오른쪽 각방 온도조절기입니다.

## 동작 모드

- **프록시** (기본) — 기기 ↔ 허브 ↔ 린나이 클라우드를 이어 줍니다. 린나이 스마트링크 앱을 그대로 쓰면서
  스마트싱스·홈 어시스턴트로도 제어할 수 있습니다.
- **단독** — 클라우드에 붙지 않고 허브가 기기의 MQTT 상대가 됩니다. 인터넷이 없어도 스마트싱스·홈 어시스턴트로
  제어할 수 있지만, 린나이 앱에는 기기가 보이지 않습니다.

동작 모드는 관리 화면의 **동작 모드** 설정이나, 스마트싱스·홈 어시스턴트에 등록된 허브 기기에서 바꿀 수 있습니다.

### 린나이 서버가 안 될 때 (자동 단독 동작)

프록시 모드는 린나이 클라우드 서버에 접속되어야 동작합니다. 네트워크나 클라우드 서버 문제로 접속이 안 되면 허브가
그동안 단독 모드로 동작하므로, 스마트싱스·홈 어시스턴트로 계속 보일러를 제어할 수 있습니다. 서버가 다시 되면 스스로
프록시 모드로 돌아갑니다. 이 기능은 기본으로 켜져 있고 관리 화면에서 끌 수 있습니다.

자세한 조건과 예외는 [docs/esp32-hub.md](docs/esp32-hub.md)에 있습니다.

## 구성

| 디렉터리 | 역할 |
|---|---|
| `firmware/esp32/` | **ESP32-C6 허브 펌웨어**(ESP-IDF v5.5): 허브 AP·DNS·TLS 중계/단독 브로커·Zigbee·LAN·관리 화면·API·센서·진단 |
| `edge-drivers/` | 스마트싱스 Edge 드라이버, 드라이버마다 한 폴더 |
| └ `lynnai-hub/` | 허브용 드라이버(Zigbee). 공통 로직 `src/core.lua`, 하드웨어 없는 시험 `test/` |
| └ `lynnai-hub-lan/` | 같은 코어를 쓰는 LAN 드라이버(SSDP + TCP 8484) |
| └ `temp-humidity/` | 허브와 별개인 Zigbee 온습도계 드라이버: 기기마다 실내/실외 설정, 실외는 앱의 집 온도에서 빠짐(스마트싱스 기본 드라이버 수정판, Apache-2.0) |
| └ `sonoff-s60/` | 허브와 별개인 SONOFF S60 Zigbee 플러그 드라이버: 전력·전류·전압·전력량, 스마트싱스 에너지 보고, 전원 복구 상태·표시등 설정(실기기 미확인) |
| `docs/` | 설치·운영 안내: [ESP32 허브](docs/esp32-hub.md), [NAS 허브](docs/nas-hub.md) · [린나이 클라우드 API 규약](docs/rinnai-api.md) |
| `tools/hub_doctor.py` | PC 에서 허브 고장 진단(API · 스마트싱스 CLI · USB 시리얼) |
| `server/lynnai-nas/` | ESP32 없이 **NAS 도커**로 같은 일을 하는 LAN 전용 허브(파이썬 판, 프록시/단독). 집 네트워크의 DNS 서버를 바꿔야 합니다 — [docs/nas-hub.md](docs/nas-hub.md) |
| `server/lynnai-hub-watch/` | 허브 API 를 SQLite 로 모으는 NAS 기록기 |

## 보안

- **클라우드 검증**: 허브는 린나이 클라우드의 인증서를 확인하고, 진짜 린나이 서버일 때만 접속합니다.
- **내부 접근 제한**: 기기 네트워크(허브 AP)와 집 네트워크는 서로 이어지지 않으며, 등록된 기기만 허브를 통해 데이터를
  주고받을 수 있습니다.
- **첫 설정 AP**는 암호 없는 개방망이지만, 첫 설정 페이지에서 허브 AP(기기 네트워크)의 WPA2 암호를 반드시 정하게 합니다.
- **저장 데이터 암호화(선택)**: eFuse 키로 Wi-Fi 암호·API 토큰·Zigbee 가입 정보 등을 암호화할 수 있습니다. eFuse 는
  되돌릴 수 없어 기본은 꺼져 있습니다.
- **평문 통신**: 관리 화면과 LAN 통로는 집 네트워크 안의 평문 HTTP/TCP 입니다. 드라이버·홈 어시스턴트·위성 허브는
  HMAC 챌린지-응답으로 인증하므로 토큰이 다시 오가지는 않지만, 믿을 수 있는 집 네트워크에서만 쓰세요.
- **디버그 키**: 원격 디버그 키는 관리자 암호와 같은 힘을 가집니다(서명 없는 펌웨어도 올릴 수 있음). 관리자 암호처럼
  다루고, 쓰지 않는 키는 지우세요.

자세한 내용은 [docs/esp32-hub.md](docs/esp32-hub.md) 와 각 디렉터리의 README / 주석을 참고하세요.

---

## English

The overview is at the [top of this page](#lynnai-hub). This section follows the Korean README above.

**ESP32 hub** — [setup and operation guide](docs/esp32-hub.md) (Korean)

![Overview: boiler controller (e.g. WF-S6000) and room thermostat (e.g. RICH-WCR(N)) → Wi-Fi (hub AP) → LYNNAI hub (ESP32-C6) → home Wi-Fi → router → internet → Rinnai cloud (proxy mode); hub → Zigbee → SmartThings hub → SmartThings app](images/overview.en.svg)

**NAS hub** (no ESP32 — Docker on a NAS) — [setup and operation guide](docs/nas-hub.md) (Korean)

![NAS hub overview: devices ask the DNS server handed out by the router, which points to the NAS. The NAS runs a DNS server and the LYNNAI hub in Docker. rkiot.net from Rinnai devices is answered with the NAS address and goes to the LYNNAI hub; rkiot.net and google.com from a smartphone get the real address and go to the internet. Hub → LAN → SmartThings, and in proxy mode hub → Rinnai cloud](images/overview-nas.en.svg)

**Home Assistant** — [custom integration (experimental)](docs/home-assistant.md) (Korean), listed in the Home Assistant
Marketplace and HACS: it connects to the hub's LAN channel and adds rooms, the boiler, sensors and the gas meter.

### Quick start

Details (setup, connection, reset, troubleshooting) are in **[docs/esp32-hub.md](docs/esp32-hub.md)** (Korean).

1. **Flash the firmware**: write the release image to an ESP32-C6-DevKitC-1 (esptool or the browser web flasher).
2. **First setup**: connect your phone to the `LYNNAI-SETUP-…` AP the hub opens, and the first-setup page appears.
   Enter your home Wi-Fi, the hub AP and the admin password, and save.
3. **Install the SmartThings driver**: install the *LYNNAI Hub (Zigbee)* driver from the invite link
   <https://bestow-regional.api.smartthings.com/invite/Qrjp9gnaJbMq>.
4. **Add the hub to SmartThings**: in the SmartThings app open **Add device → Scan nearby**, then press the hub's BOOT
   button **briefly**, or press **Zigbee 가입 시도** (try Zigbee join) on the hub's admin page.
5. **Register the Rinnai devices** — one of the two, depending on the operating mode:
   - **Proxy mode**: register the device in the Rinnai SmartLink app and pick the hub AP as its Wi-Fi. The device
     then shows up under **등록 대기** (waiting for registration) on the hub's admin page — press **등록** (register).
   - **Standalone mode**: put the boiler controller or thermostat into Wi-Fi setup mode and **hold** the hub's BOOT
     button for 3 seconds; the hub sets the device up automatically.

### Tested devices

| Type | Model |
|---|---|
| Boiler controller | Rinnai **WF-S6000** |
| Room thermostat | Rinnai **RICH-WCR(N)** |
| Hub board | ESP32-C6-DevKitC-1 v1.2 |
| SmartThings | SmartThings Station, Smart Home Hub (V4) |

Other models are untested. See [docs/esp32-hub.md 1.1](docs/esp32-hub.md#11-시험한-기기) (Korean).

### Features

- **SmartThings and Home Assistant devices**: the hub, the boiler, room thermostats, a temperature/humidity sensor,
  heating-water thermometers and a gas meter.
- **Automation (built into the driver)**: when every room is off, boiler heating is turned off; when a room turns on,
  it is turned back on.
- **Automatic standalone fallback**: in proxy mode, if the Rinnai cloud cannot be reached, the hub switches to
  standalone mode on its own so SmartThings and Home Assistant control keeps working. When the server is back, it
  returns to proxy mode by itself ([Operating modes](#operating-modes)).
- **Admin page** `http://<hub-IP>/admin`: operating mode, connection type, connected devices, plugins, gas tariff and more.
- **Server integration**: read the state from `/api/v1/state` (JSON), `/metrics` (Prometheus), `/api/events` and
  `/api/stats`; the NAS recorder `server/lynnai-hub-watch` collects it into SQLite.
- **Troubleshooting**: LED error codes (red blinks N times), `diag` on the USB serial console, and the PC diagnostics
  script `tools/hub_doctor.py`.
- **Outbound traffic**: the only connections the hub makes to the outside are the Rinnai cloud (proxy mode only), the
  gas-tariff server `gas.yangsu.kim` (only with a gas meter or boiler — it fetches rates, and at the end of each billing
  period sends that period's usage and region to get the bill) and NTP. See
  [docs/esp32-hub.md §7](docs/esp32-hub.md#7-보안-메모) (Korean).

### Operating modes

- **Proxy** (default) — connects device ↔ hub ↔ Rinnai cloud. You keep using the Rinnai SmartLink app and can also
  control the devices from SmartThings and Home Assistant.
- **Standalone** — the hub does not connect to the cloud and acts as the devices' MQTT peer. SmartThings and Home
  Assistant control works without internet, but the devices no longer show up in the Rinnai app.

Change the mode under **동작 모드** (operating mode) on the admin page, or on the hub device in SmartThings or Home
Assistant.

**When the Rinnai server is unavailable (automatic standalone fallback).** Proxy mode only works while the Rinnai
cloud server can be reached. If it cannot — because of a network or cloud-server problem — the hub runs in standalone
mode in the meantime, so you can keep controlling the boiler from SmartThings and Home Assistant. When the server is
back, the hub returns to proxy mode by itself. This is on by default and can be turned off on the admin page.
Conditions and exceptions are in [docs/esp32-hub.md](docs/esp32-hub.md) (Korean).

### Repository layout

| Directory | Role |
|---|---|
| `firmware/esp32/` | **ESP32-C6 hub firmware** (ESP-IDF v5.5): hub AP, DNS, TLS relay / standalone broker, Zigbee, LAN, admin page, API, sensors, diagnostics |
| `edge-drivers/` | SmartThings Edge drivers, one folder each |
| └ `lynnai-hub/` | Hub driver (Zigbee). Shared logic in `src/core.lua`, hardware-free tests in `test/` |
| └ `lynnai-hub-lan/` | LAN driver using the same core (SSDP + TCP 8484) |
| └ `temp-humidity/` | Standalone Zigbee temperature/humidity driver (not tied to the hub): per-device Indoor/Outdoor setting, outdoor sensors left out of the app's home temperature (modified stock SmartThings driver, Apache-2.0) |
| └ `sonoff-s60/` | Standalone SONOFF S60 Zigbee plug driver: power, current, voltage, energy, SmartThings Energy reports, power-on state and LED settings (not yet tested on a real plug) |
| `custom_components/lynnai_hub/` | Home Assistant custom integration |
| `docs/` | Guides: [ESP32 hub](docs/esp32-hub.md), [NAS hub](docs/nas-hub.md) · [Rinnai cloud API notes](docs/rinnai-api.md) (Korean) |
| `tools/hub_doctor.py` | Hub diagnostics from a PC (API · SmartThings CLI · USB serial) |
| `server/lynnai-nas/` | The same hub without an ESP32, as a LAN-only **Docker container for a NAS** (Python; proxy/standalone). Requires changing your home network's DNS server — [docs/nas-hub.md](docs/nas-hub.md) |
| `server/lynnai-hub-watch/` | NAS recorder that collects the hub API into SQLite |

### Security

- **Cloud verification**: the hub checks the Rinnai cloud's certificate and connects only when it is the genuine
  Rinnai server.
- **Internal access control**: the device network (hub AP) and your home network are not bridged, and only registered
  devices can exchange data through the hub.
- **The first-setup AP** is open (no password), but the first-setup page requires you to set a WPA2 password for the
  hub AP (the device network).
- **Stored-data encryption (optional)**: Wi-Fi passwords, API tokens, Zigbee join data and so on can be encrypted with
  an eFuse key. eFuse cannot be undone, so it is off by default.
- **Plain-text traffic**: the admin page and the LAN channel are plain HTTP/TCP on your home network. Drivers, Home
  Assistant and satellite hubs authenticate with an HMAC challenge–response, so the token is not sent again after
  pairing — but use them only on a home network you trust.
- **Debug key**: the remote debug key is as powerful as the admin password (it can upload unsigned firmware). Treat it
  like the admin password and delete keys you no longer use.

For details, see [docs/esp32-hub.md](docs/esp32-hub.md) (Korean) and the README / comments in each
directory.

License: MIT (see `LICENSE`) for this repository's source. The firmware binary also contains third-party components
(BearSSL — MIT, ESP-IDF — Apache-2.0, Espressif's Zigbee library) — see `NOTICE`.
