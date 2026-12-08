#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

/*
 * hub_plugins -- 허브에 꽂는 센서 '플러그인' 목록과 설정(켜짐·핀·값). 관리 화면에서 추가/삭제/핀 변경.
 * 설정은 NVS("plug") 에 저장되고, 저장 즉시 hub_sensors_reload() 로 센서만 다시 적용된다(재부팅 없음).
 *
 * 새 플러그인 추가 = hub_plugins.c 의 PLUGINS 표에 한 줄 + 그 플러그인 코드에서 hub_plugin_get() 으로 읽기.
 * 플랫폼(SmartThings)에는 켜진 플러그인 비트(HUB_RK_CMD_PLUGINS)를 보내, 꺼진 플러그인의 기기는 지운다.
 */

#define PLUG_ROOM  0x01     /* 온습도계(센서 종류는 설정에서 고름) */
#define PLUG_GAS   0x02     /* 가스 계량기 리드 스위치 */
#define PLUG_WATER 0x04     /* 난방수 온도계(DS18B20 — 센서마다 공급·환수·실외 역할, hub_water.c) */

/* 플러그인이 등록하는 '즉시 동작'(재부팅 없음): 값 문자열 하나를 받아 처리. msg 에 결과 문구를 쓴다. */
/* opt = 누른 버튼: ""(첫 버튼) 또는 "alt"(둘째 버튼 — hub_plugin_action_buttons 로 둔 경우) */
typedef bool (*hub_plugin_action_fn)(const char *value, const char *opt, char *msg, size_t msglen);
void hub_plugin_register_action(const char *id, const char *label, const char *hint, hub_plugin_action_fn fn);
/* 즉시 동작의 버튼 글자와 안내 줄. main = 첫 버튼(NULL 이면 label), alt = 둘째 버튼(NULL 이면 없음),
 * note = 입력 칸 위에 보일 한 줄을 쓰는 함수(NULL 이면 없음). 같은 값을 두 가지 방식으로 적용할지 물을 때 쓴다. */
typedef void (*hub_plugin_note_fn)(char *out, size_t cap);
void hub_plugin_action_buttons(const char *id, const char *main, const char *alt, hub_plugin_note_fn note);
/* 카드 맨 위에 크게 보일 값(예: 현재 계량기 지침). label = 작은 제목, fn 이 큰 글자로 보일 값을 쓴다(비우면 안 그림) */
void hub_plugin_register_headline(const char *id, const char *label, hub_plugin_note_fn fn);
bool hub_plugins_action(const char *form, char *msg, size_t msglen);   /* POST /admin/plugin-action */
/* 플러그인이 등록하는 '지금 상태'(관리 화면 카드에 한 줄): out 에 문구를 쓰고, 정상이면 true(오프라인이면 false) */
typedef bool (*hub_plugin_status_fn)(char *out, size_t cap);
void hub_plugin_register_status(const char *id, hub_plugin_status_fn fn);
/* 설정 폼 안에 플러그인이 자기 칸을 더 그릴 때(예: 찾은 센서마다 역할 고르기). render 는 저장 버튼 앞에 HTML 을 덧붙이고
 * (out 끝에 strlcat), apply 는 '저장' 때 표의 칸들을 저장한 뒤 폼 전체를 받는다(실패면 false + err). */
typedef void (*hub_plugin_form_fn)(char *out, size_t cap);
typedef bool (*hub_plugin_form_apply_fn)(const char *form, char *err, size_t errlen);
void hub_plugin_register_form(const char *id, hub_plugin_form_fn render, hub_plugin_form_apply_fn apply);

void hub_plugins_load(void);
bool hub_plugin_enabled(const char *id);
bool hub_plugin_paused(const char *id);         /* 설치돼 있지만 멈춤(센서를 읽지 않음, 플랫폼의 기기는 남음) */
uint8_t hub_plugins_paused_mask(void);          /* 멈춘 플러그인 비트 */
int hub_plugin_get(const char *id, const char *key);
uint8_t hub_plugins_mask(void);                 /* 켜진 플러그인 비트 */

/* 관리 화면 */
void hub_plugins_render(char *out, size_t cap);  /* 카드들(HTML) */
/* 폼 적용: op = "save"(설정+노출) | "add" | "del" | "pause" | "resume". 성공이면 true(호출부가 hub_sensors_reload), 실패면 err 에 이유 */
/* 실패하면 false + err 에 까닭. 성공해도 err 에 알림 글을 쓸 수 있다(추가: 쓰게 된 핀, 기본 핀이 쓰이고 있어 바꾼 것) */
bool hub_plugins_apply(const char *form, char *err, size_t errlen);
