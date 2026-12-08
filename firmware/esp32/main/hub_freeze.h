#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * hub_freeze -- 동파 방지(관리 화면에서 켤 때만, 기본 꺼짐).
 *
 * 바깥 조건이 맞을 때(지금이나 1시간 뒤 기온 ≤ 바깥 조건 °C — 기본 0, 30 이면 바깥과 상관없이. '지금'은 실외 센서(난방수·실외 온도계 플러그인)가 있으면 그 값,
 * 없으면 Open-Meteo. 위치는 관리 화면의 '허브 위치'(hub_location)에서 넣고, 바깥 온도를 모르면(날씨를 못 받거나 1시간 넘게 묵음) 영하로 친다)에 방 온도가 '개입 온도'(기본 5°C) 이하로 떨어지면, 그 방(꺼짐·외출·예약·시간 난방)을
 * '난방 보호 온도'(기본 10°C)로 켠다. 보호 온도는 조절기가 지키므로 명령 뒤에 허브가 멈춰도 방은 계속 보호된다.
 * 방이 보호 온도에 닿으면 원래 상태로 되돌린다. 그 사이 누가 그 방을 바꾸면 손을 뗀다(되돌리지 않음).
 * 그냥 '난방 N°C' 인 방은 이미 조절기가 지키므로 손대지 않는다. 방마다 제외할 수 있다.
 * 멀티 허브 중심이면 위성의 방도 본다(명령은 위성으로 넘어간다). 한 집에서는 한 허브에서만 켠다.
 *
 * 스마트홈 쪽: HUB_RK_CMD_FREEZE(0x11) — 바뀔 때·새로고침 때.
 */

void hub_freeze_init(void);                           /* 설정·보호 기록 읽고 태스크 시작 */
void hub_freeze_render(char *out, size_t cap);        /* 관리 화면 '동파 방지' 카드 */
bool hub_freeze_apply(const char *form, char *msg, size_t msglen);   /* POST /admin/freeze */
void hub_freeze_json(char *out, size_t cap);          /* /api/v1/state 의 "freeze" 값(객체) */
void hub_freeze_metrics(char *out, size_t cap);       /* /metrics 줄들 */
void hub_freeze_test(const char *arg);                /* 시험 손잡이(bootlog?freezetest=<mac6>-<a0>-<°C> / 0), 재부팅하면 풀림 */
void hub_freeze_test_wx(const char *arg);             /* 시험: 날씨 한 번(bootlog?freezewx=<위도>,<경도>, 위치는 저장 안 함) */
void hub_freeze_resend(void);                         /* 스마트홈 쪽에 상태(0x11)를 다시 보낸다 */
void hub_freeze_location_changed(void);               /* 허브 위치가 바뀜(hub_location): 날씨를 새로 받는다 */
/* 스마트홈 쪽 요청 "freeze_en=0|1" / "freeze_on=<°C>" / "freeze_set=<°C>" / "freeze_out=<−30~30>" (앞의 "hub " 뗀 것).
 * 받아들이든 아니든 0x11 을 다시 보낸다 */
void hub_freeze_request(const char *text, int len);
