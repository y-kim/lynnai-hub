#pragma once
#include <stdbool.h>
#include <stddef.h>

/*
 * hub_water -- 난방수·실외 온도계 플러그인: DS18B20(1-Wire)로 보일러 공급관·환수관과 바깥 온도를 잰다.
 * 설정(핀·간격·보정)은 플러그인 표(hub_plugins.c, id "water"), 센서마다 역할은 카드의 칸(NVS water/roles). 값은 HUB_RK_CMD_WATER 로
 * 스마트홈에, /api/v1/state("water")·/metrics 로 서버 API 에 나간다. 자세한 설명은 hub_water.c 맨 위.
 */
void hub_water_start(void);      /* hub_sensors_start 가 부른다 */
void hub_water_reload(void);     /* 설정 바뀜(hub_sensors_reload 가 부른다): 이 센서만 다시 */
void hub_water_refresh(void);    /* 스마트홈이 새로 붙음·새로고침: 마지막 값을 곧 다시 보낸다 */
bool hub_water_fault(void);      /* 센서가 하나도 응답하지 않음(플러그인 고장 비트 PLUG_WATER) */
/* 마지막 값(°C). 없는 쪽은 NAN. 둘 다 없거나 플러그인이 꺼져 있으면 false. age_s = 마지막으로 읽은 뒤 초 */
bool hub_water_get(float *supply, float *ret, int *age_s);
/* 실외 역할 센서의 마지막 값(°C, 보정 뒤). 없거나 멈춤·고장이면 false — 동파 방지가 날씨보다 먼저 쓴다 */
bool hub_water_outdoor(float *t, int *age_s);
void hub_water_info_json(char *out, size_t cap);
/* 계열 가리기 진단: 찾은 센서마다 ROM·스크래치패드(0xB8 뒤·변환 뒤)·변환 시간(ms) — GET /api/v1/waterdiag. 몇 초 걸린다 */
bool hub_water_diag_json(char *out, size_t cap);   /* 설치·멈춤·고장·찾은 센서(주소)·보정값 — 상태 API 의 "water_plugin" */
