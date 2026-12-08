# LYNNAI Hub (LAN) — SmartThings Edge driver

The same as `../lynnai-hub` (shared `src/core.lua` and profiles via symbolic links), but over the local
network (SSDP discovery + TCP 8484) instead of Zigbee. Also works with the NAS hub (`server/lynnai-nas`).
On Windows, clone with `core.symlinks=true` or package from WSL/Linux so the links resolve.

`../lynnai-hub` 와 같은 드라이버를 Zigbee 대신 집 네트워크(SSDP + TCP 8484)로 씁니다. NAS 허브도 이걸로 붙습니다.

## Install / 설치
Open the channel invite, sign in, enroll your hub and install **LYNNAI Hub (LAN)**:
초대 링크를 열어 스마트싱스 계정으로 로그인하고, 허브를 등록한 뒤 **LYNNAI Hub (LAN)** 을 설치합니다.

<https://bestow-regional.api.smartthings.com/invite/Qrjp9gnaJbMq>

## Test / 시험
```
python3 test/run_lan_auth.py
```
