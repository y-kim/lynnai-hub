#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * hub_location -- 허브 위치(위도·경도). 허브 전체가 쓰는 설정 하나 — 날씨(동파 방지의 바깥 온도·스마트홈 저온 경고의
 * 바깥 조건)가 이 값으로 받는다. 관리 화면의 '허브 위치' 카드에서 넣는다
 * (이 기기 위치로 채우기 = 브라우저 위치, geo.html 도우미).
 *
 * 저장: NVS "hubloc"/lat·lon(×1e4, i32). 예전엔 동파 방지 설정(NVS "freeze"/lat·lon)에 있었다 — 새 자리가 비어 있으면
 * 처음 한 번 옮겨 온다(옛 값은 지우지 않음: 옛 펌웨어로 되돌려도 위치가 남게).
 * 밖으로는 날씨를 받을 때 소수 첫째 자리(약 10 km)로만 나간다.
 */

#define HUB_LL_NONE INT32_MIN

void hub_location_load(void);                                   /* 부팅 때 한 번(옮겨 오기 포함) */
bool hub_location_get(int32_t *lat, int32_t *lon);              /* ×1e4. 없으면 false */
void hub_location_set_ram(int32_t lat, int32_t lon);            /* 시험: 저장하지 않고 이번 부팅에만(bootlog?freezewx=) */
void hub_location_render(char *out, size_t cap);                /* 관리 화면 '허브 위치' 카드 */
bool hub_location_apply(const char *form, char *msg, size_t msglen);   /* POST /admin/location */
