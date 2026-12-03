/*
 * hub_water.c -- 난방수 온도계 플러그인: 보일러 공급관·환수관에 붙인 DS18B20 두 개.
 *
 * 배선: 두 센서를 같은 세 선에 나란히 — 3V3(빨강) · GND(검정) · 데이터(노랑 등) → 플러그인 핀(기본 GPIO11).
 *       데이터–3V3 사이에 4.7kΩ(칩 안의 풀업도 켜지만 선이 1m 를 넘으면 모자라다).
 * 설치: 금속(동관·분배기) 배관 겉면에 서멀 패드/그리스로 붙이고 보온재로 감싼다. 겉면에서 재므로 물보다 조금 낮게
 *       읽히고 늦게 따라간다(관리 화면 도움말). 플라스틱 배관은 오차가 크다.
 * 공급/환수: 센서마다 고유 주소(ROM)가 있다. 주소 순으로 놓고 '순서' 설정(0 = 작은 주소가 공급, 1 = 큰 주소가 공급)으로
 *       정한다 — 한 프로브를 손으로 쥐어 올라가는 쪽을 보고 맞춘다. 셋 이상이면 앞의 둘만 쓴다.
 *       하나만 달아도 된다: 그때는 '순서' 가 그 하나의 역할(0 = 공급, 1 = 환수) — 없는 쪽은 0x7FFF 로 보내 차이는 안 나온다.
 * 보정: 플러그인 설정의 '공급/환수 온도 보정'(°C, ±, 기본 0)을 읽은 값에 더한다(저장은 1/100 °C, 키 soff·roff).
 *       예전(v1.3)의 '맞추기' 버튼이 NVS "water"/"soff","roff" 에 둔 값은 hub_plugins 가 처음 한 번 옮겨 온다.
 * 보내기: 간격(기본 10초)마다 읽고, 어느 한쪽이 0.2°C 넘게 바뀌었거나 5분이 지났으면 HUB_RK_CMD_WATER
 *       [공급 s16][환수 s16](1/100 °C, 0x7FFF = 없음). 3번 연달아 아무 센서도 읽히지 않으면 고장(플랫폼 기기 오프라인).
 * 1-Wire 는 Espressif 의 onewire_bus(RMT)·ds18b20 컴포넌트(Apache-2.0). 85.0°C 전원 켬 값·CRC 오류는 버린다.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_rom_sys.h"
#include "onewire_bus.h"
#include "onewire_crc.h"
#include "ds18b20.h"

#include "hub_water.h"
#include "hub_plugins.h"
#include "hub_sensors.h"
#include "hub_store.h"
#include "hub_uplink.h"

static const char *TAG = "HUB_WATER";

#define MAX_DEV        4
#define FAIL_N         3          /* 연달아 이만큼 아무것도 못 읽으면 고장 */
#define SEND_DELTA_100 20         /* 0.2°C */
#define SEND_EVERY_S   300
#define RESCAN_S       60         /* 센서가 둘보다 적으면 이만큼마다 다시 찾는다 */
#define NONE16         0x7FFF
#define NS             "water"

static volatile uint32_t s_gen;
static volatile bool s_alive, s_dirty, s_fault;
static bool s_run_on;
static int s_run_pin = -1, s_every_s = 10, s_order;
static int16_t s_soff, s_roff;                       /* 보정(1/100 °C) */
static SemaphoreHandle_t s_mx;                       /* 아래 값들 */
static int16_t s_raw[2] = { NONE16, NONE16 };        /* 보정 전(공급, 환수) */
static int16_t s_val[2] = { NONE16, NONE16 };        /* 보정 뒤 */
static int64_t s_at_us;
static uint64_t s_addr[MAX_DEV];
static int16_t s_all[MAX_DEV] = { NONE16, NONE16, NONE16, NONE16 };   /* 찾은 센서 전부의 보정 전 값(s_addr 순서) */
static int s_nfound;
static int s_fails;

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

/* 주소를 화면용으로: 계열(28)-일련번호 6바이트(빠른 비교용으로 뒤 4자리만 쓰기도) */
static void addr_text(uint64_t a, char *o, size_t cap)
{
    snprintf(o, cap, "%02x-%02x%02x%02x%02x%02x%02x", (unsigned)(a & 0xff), (unsigned)((a >> 48) & 0xff),
             (unsigned)((a >> 40) & 0xff), (unsigned)((a >> 32) & 0xff), (unsigned)((a >> 24) & 0xff),
             (unsigned)((a >> 16) & 0xff), (unsigned)((a >> 8) & 0xff));
}

static void send_now(void)
{
    int16_t p[2];
    xSemaphoreTake(s_mx, portMAX_DELAY);
    p[0] = s_val[0];
    p[1] = s_val[1];
    xSemaphoreGive(s_mx);
    hub_uplink_send(HUB_RK_CMD_WATER, (uint8_t *)p, sizeof(p));
}

static void set_fault(bool f)
{
    if (s_fault != f) {
        s_fault = f;
        hub_sensors_plugins_changed();               /* 플러그인 알림(고장 비트)을 곧 다시 */
    }
}

/* 버스의 DS18B20 을 찾아 주소 순으로. 돌려주는 값 = 찾은 수 */
static int scan(onewire_bus_handle_t bus, ds18b20_device_handle_t dev[MAX_DEV], uint64_t addr[MAX_DEV])
{
    onewire_device_iter_handle_t it = NULL;
    int n = 0;
    if (onewire_new_device_iter(bus, &it) != ESP_OK) {
        return 0;
    }
    onewire_device_t d;
    while (n < MAX_DEV && onewire_device_iter_get_next(it, &d) == ESP_OK) {
        ds18b20_config_t cfg = {};
        ds18b20_device_handle_t h;
        if (ds18b20_new_device_from_enumeration(&d, &cfg, &h) == ESP_OK) {   /* 계열 0x28 이 아니면 거절 */
            ds18b20_set_resolution(h, DS18B20_RESOLUTION_12B);
            dev[n] = h;
            addr[n] = d.address;
            n++;
        }
    }
    onewire_del_device_iter(it);
    /* 주소 순으로(핸들도 같이) */
    for (int i = 1; i < n; i++) {
        for (int j = i; j > 0 && cmp_u64(&addr[j - 1], &addr[j]) > 0; j--) {
            uint64_t ta = addr[j]; addr[j] = addr[j - 1]; addr[j - 1] = ta;
            ds18b20_device_handle_t th = dev[j]; dev[j] = dev[j - 1]; dev[j - 1] = th;
        }
    }
    return n;
}

static void free_devs(ds18b20_device_handle_t dev[MAX_DEV], int *n)
{
    for (int i = 0; i < *n; i++) {
        ds18b20_del_device(dev[i]);
    }
    *n = 0;
}

/* ---------------------------------------------------------------- 진단(계열 가리기)
 * cpetrich/counterfeit_DS18B20 의 '해 없는' 검사만: ROM 꼴, EEPROM 에서 다시 불러온(0xB8) 스크래치패드(경보 바이트 2·3
 * 기본값), 한 센서만 변환(0x44)시켜 끝날 때까지 걸린 시간(1ms 간격으로 읽기 비트), 변환 뒤 스크래치패드(예약 바이트
 * 5·6·7). 문서에 없는 명령(0x68·0x93 등)은 센서를 망가뜨릴 수 있어 보내지 않는다. 판정은 받는 쪽이 한다. */
typedef struct {
    uint8_t rom[8];
    uint8_t sp0[9], sp1[9];      /* 0xB8 뒤 / 변환 뒤 */
    bool ok0, ok1;               /* CRC 맞음 */
    int conv_ms;                 /* -1 = 1.5초 안에 안 끝남 */
} water_diag_t;
static volatile int s_diag;      /* 0 없음, 1 요청, 2 끝 */
static water_diag_t s_dg[MAX_DEV];
static int s_dg_n;

static bool dg_match(onewire_bus_handle_t bus, const uint8_t rom[8], uint8_t cmd)
{
    uint8_t tx[10] = { 0x55 };                       /* MATCH ROM + 주소 8 + 명령 */
    memcpy(tx + 1, rom, 8);
    tx[9] = cmd;
    return onewire_bus_reset(bus) == ESP_OK && onewire_bus_write_bytes(bus, tx, sizeof(tx)) == ESP_OK;
}

static bool dg_read_sp(onewire_bus_handle_t bus, const uint8_t rom[8], uint8_t sp[9])
{
    memset(sp, 0, 9);
    if (!dg_match(bus, rom, 0xBE) || onewire_bus_read_bytes(bus, sp, 9) != ESP_OK) {
        return false;
    }
    return onewire_crc8(0, sp, 8) == sp[8];
}

static void water_diag_run(onewire_bus_handle_t bus, ds18b20_device_handle_t dev[], const uint64_t addr[], int n)
{
    s_dg_n = n;
    for (int i = 0; i < n; i++) {
        water_diag_t *d = &s_dg[i];
        for (int k = 0; k < 8; k++) d->rom[k] = (uint8_t)(addr[i] >> (8 * k));
        dg_match(bus, d->rom, 0xB8);                 /* RECALL E2: 경보·설정 바이트를 EEPROM 값으로 */
        vTaskDelay(pdMS_TO_TICKS(20));
        d->ok0 = dg_read_sp(bus, d->rom, d->sp0);
        d->conv_ms = -1;
        if (dg_match(bus, d->rom, 0x44)) {           /* 이 센서만 변환, 끝나면 읽기 비트가 1 */
            int64_t t0 = esp_timer_get_time();
            for (;;) {
                uint8_t b = 0;
                esp_rom_delay_us(1000);
                if (onewire_bus_read_bit(bus, &b) == ESP_OK && b) {
                    d->conv_ms = (int)((esp_timer_get_time() - t0) / 1000);
                    break;
                }
                if (esp_timer_get_time() - t0 > 1500000) break;
            }
        }
        d->ok1 = dg_read_sp(bus, d->rom, d->sp1);
        ds18b20_set_resolution(dev[i], DS18B20_RESOLUTION_12B);   /* 평소 설정으로 되돌림(RAM 만, EEPROM 은 안 건드림) */
    }
}

static void water_task(void *arg)
{
    uint32_t gen = (uint32_t)(uintptr_t)arg;
    s_alive = true;
    onewire_bus_handle_t bus = NULL;
    onewire_bus_config_t bc = { .bus_gpio_num = s_run_pin, .flags = { .en_pull_up = 1 } };
    onewire_bus_rmt_config_t rc = { .max_rx_bytes = 10 };   /* ROM 8 + 명령 / 스크래치패드 9 */
    if (onewire_new_bus_rmt(&bc, &rc, &bus) != ESP_OK) {
        ESP_LOGE(TAG, "1-Wire 버스를 열지 못함(GPIO%d)", s_run_pin);
        set_fault(true);
        bus = NULL;
    }
    ds18b20_device_handle_t dev[MAX_DEV];
    uint64_t addr[MAX_DEV];
    int n = 0;
    int64_t next_read = 0, next_scan = 0, last_send = 0;
    int16_t sent[2] = { NONE16, NONE16 };
    while (gen == s_gen) {
        int64_t now = esp_timer_get_time();
        if (s_diag == 1) {
            if (bus && n) water_diag_run(bus, dev, addr, n);
            else s_dg_n = 0;
            s_diag = 2;
        }
        if (bus && (n < 2 && now >= next_scan)) {
            free_devs(dev, &n);
            n = scan(bus, dev, addr);
            next_scan = now + (int64_t)RESCAN_S * 1000000;
            xSemaphoreTake(s_mx, portMAX_DELAY);
            memcpy(s_addr, addr, sizeof(uint64_t) * (size_t)n);
            s_nfound = n;
            xSemaphoreGive(s_mx);
            if (n) {
                char a0[24], a1[24] = "";
                addr_text(addr[0], a0, sizeof(a0));
                if (n > 1) addr_text(addr[1], a1, sizeof(a1));
                ESP_LOGI(TAG, "DS18B20 %d개 찾음: %s %s%s", n, a0, a1, n > 2 ? " …(앞의 둘만 씀)" : "");
            }
        }
        if (bus && now >= next_read) {
            next_read = now + (int64_t)s_every_s * 1000000;
            int16_t raw[2] = { NONE16, NONE16 }, all[MAX_DEV] = { NONE16, NONE16, NONE16, NONE16 };
            bool any = false;
            if (n && ds18b20_trigger_temperature_conversion_for_all(bus) == ESP_OK) {   /* 0.8초 기다린다 */
                for (int i = 0; i < n; i++) {           /* 전부 읽어 둔다(API 의 temps) — 공급·환수는 앞의 둘 */
                    float t;
                    if (ds18b20_get_temperature(dev[i], &t) == ESP_OK && t > -55 && t < 126) {
                        all[i] = (int16_t)lroundf(t * 100);
                        if (i >= 2) continue;
                        int slot = s_order ? 1 - i : i;          /* 순서 0: 작은 주소 = 공급 */
                        if (n == 1) slot = s_order ? 1 : 0;      /* 하나뿐이면 '순서' 가 그 역할(0 공급, 1 환수) */
                        raw[slot] = (int16_t)lroundf(t * 100);
                        any = true;
                    }
                }
            }
            int16_t val[2];
            for (int k = 0; k < 2; k++) {
                val[k] = raw[k] == NONE16 ? NONE16 : (int16_t)(raw[k] + (k ? s_roff : s_soff));
            }
            xSemaphoreTake(s_mx, portMAX_DELAY);
            memcpy(s_raw, raw, sizeof(raw));
            memcpy(s_val, val, sizeof(val));
            memcpy(s_all, all, sizeof(all));
            if (any) s_at_us = now;
            xSemaphoreGive(s_mx);
            if (any) {
                if (s_fails >= FAIL_N) {
                    ESP_LOGI(TAG, "난방수 온도계 다시 응답");
                }
                s_fails = 0;
                set_fault(false);
            } else if (++s_fails == FAIL_N) {
                ESP_LOGW(TAG, "DS18B20 이 %d번 연달아 읽히지 않음(찾은 센서 %d개) — 배선 3V3·GND·데이터 GPIO%d·4.7kΩ 확인",
                         FAIL_N, n, s_run_pin);
                set_fault(true);
                next_scan = 0;                           /* 다시 찾아 본다 */
                free_devs(dev, &n);
            }
            bool moved = false;
            for (int k = 0; k < 2; k++) {
                if ((val[k] == NONE16) != (sent[k] == NONE16) ||
                    (val[k] != NONE16 && abs(val[k] - sent[k]) >= SEND_DELTA_100)) {
                    moved = true;
                }
            }
            if (any && (moved || now - last_send >= (int64_t)SEND_EVERY_S * 1000000)) {
                memcpy(sent, val, sizeof(val));
                last_send = now;
                s_dirty = false;
                send_now();
            }
        }
        if (s_dirty) {                                   /* 새로고침: 마지막 값을 바로 */
            s_dirty = false;
            if (s_at_us) {
                send_now();
            }
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    free_devs(dev, &n);
    if (bus) {
        onewire_bus_del(bus);
    }
    s_alive = false;
    vTaskDelete(NULL);
}

/* ---------------------------------------------------------------- 관리 화면 */

static bool water_status(char *out, size_t cap)
{
    char a[2][24] = { "", "" };
    int16_t v[2];
    int n;
    int64_t at;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    n = s_nfound;
    for (int i = 0; i < 2 && i < n; i++) addr_text(s_addr[i], a[i], sizeof(a[i]));
    memcpy(v, s_val, sizeof(v));
    at = s_at_us;
    xSemaphoreGive(s_mx);
    if (s_fault || (!n && at == 0 && esp_timer_get_time() > 20000000)) {
        snprintf(out, cap, "DS18B20 이 응답하지 않습니다(찾은 센서 %d개). 배선(3V3·GND·데이터 GPIO%d)과 데이터–3V3 사이 "
                 "4.7kΩ 를 확인하세요.", n, s_run_pin);
        return false;
    }
    if (!at) {
        snprintf(out, cap, "확인 중… (찾은 센서 %d개)", n);
        return true;
    }
    if (n == 1) {                                    /* 하나만: 그 역할과 값만 */
        int k = s_order ? 1 : 0;
        char one[16] = "읽기 실패";
        if (v[k] != NONE16) snprintf(one, sizeof(one), "%.1f°C", v[k] / 100.0);
        snprintf(out, cap, "%s %s (%s) · 센서 하나 · %d초 전", k ? "환수" : "공급", one, a[0],
                 (int)((esp_timer_get_time() - at) / 1000000));
        return true;
    }
    /* 주소는 정렬 순서. 공급이 어느 주소인지 같이 보인다(손으로 쥐어 보고 '순서' 를 맞추게) */
    const char *sa = a[s_order ? 1 : 0], *ra = a[s_order ? 0 : 1];
    char sv[16] = "없음", rv[16] = "없음", dv[24] = "";
    if (v[0] != NONE16) snprintf(sv, sizeof(sv), "%.1f°C", v[0] / 100.0);
    if (v[1] != NONE16) snprintf(rv, sizeof(rv), "%.1f°C", v[1] / 100.0);
    if (v[0] != NONE16 && v[1] != NONE16) snprintf(dv, sizeof(dv), " · 차이 %.1f°C", (v[0] - v[1]) / 100.0);
    snprintf(out, cap, "공급 %s (%s) · 환수 %s (%s)%s · %d초 전%s", sv, sa, rv, ra, dv,
             (int)((esp_timer_get_time() - at) / 1000000), n > 2 ? " · 센서가 셋 이상(앞의 둘만 씀)" : "");
    return true;
}

static void water_headline(char *out, size_t cap)
{
    int16_t v[2];
    xSemaphoreTake(s_mx, portMAX_DELAY);
    memcpy(v, s_val, sizeof(v));
    xSemaphoreGive(s_mx);
    if (v[0] == NONE16 && v[1] == NONE16) {
        out[0] = 0;
        return;
    }
    if (s_nfound == 1) {                             /* 하나만 */
        int k = v[0] != NONE16 ? 0 : 1;
        snprintf(out, cap, "%.1f <span style=\"font-size:16px;font-weight:400\">°C (%s)</span>", v[k] / 100.0,
                 k ? "환수" : "공급");
        return;
    }
    char sv[12] = "–", rv[12] = "–";
    if (v[0] != NONE16) snprintf(sv, sizeof(sv), "%.1f", v[0] / 100.0);
    if (v[1] != NONE16) snprintf(rv, sizeof(rv), "%.1f", v[1] / 100.0);
    snprintf(out, cap, "%s <span style=\"font-size:16px;font-weight:400\">→</span> %s "
             "<span style=\"font-size:16px;font-weight:400\">°C (공급 → 환수)</span>", sv, rv);
}

/* ---------------------------------------------------------------- 시작·적용 */

static void water_apply(void)
{
    bool want = hub_plugin_enabled("water") && !hub_plugin_paused("water");
    int pin = hub_plugin_get("water", "pin");
    s_every_s = hub_plugin_get("water", "every");    /* 간격·순서는 라이브로 읽힌다 */
    s_order = hub_plugin_get("water", "order");
    s_soff = (int16_t)hub_plugin_get("water", "soff");   /* 보정도 라이브로(다음 읽기부터) */
    s_roff = (int16_t)hub_plugin_get("water", "roff");
    if (want == s_run_on && (!want || pin == s_run_pin)) {
        return;
    }
    s_gen++;
    for (int i = 0; i < 200 && s_alive; i++) {
        vTaskDelay(pdMS_TO_TICKS(25));               /* 태스크는 0.5초 주기(변환 대기 0.8초 포함해도 5초 안) */
    }
    if (s_alive) {
        ESP_LOGE(TAG, "난방수 온도계 태스크가 끝나지 않아 다시 적용 못 함(관리 화면에서 다시 저장)");
        return;
    }
    s_run_on = want;
    s_run_pin = pin;
    s_fails = 0;
    s_fault = false;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    s_nfound = 0;
    s_at_us = 0;
    s_raw[0] = s_raw[1] = s_val[0] = s_val[1] = NONE16;
    for (int i = 0; i < MAX_DEV; i++) s_all[i] = NONE16;
    xSemaphoreGive(s_mx);
    if (want) {
        ESP_LOGI(TAG, "난방수 온도계: GPIO%d, %d초마다", pin, s_every_s);
        xTaskCreate(water_task, "hub_water", 2816, (void *)(uintptr_t)s_gen, 3, NULL);   /* 실측 사용 2.1KB */
    } else {
        ESP_LOGI(TAG, "난방수 온도계 %s", hub_plugin_paused("water") ? "멈춤" : "꺼짐");
    }
}

void hub_water_start(void)
{
    s_mx = xSemaphoreCreateMutex();
    hub_plugin_register_status("water", water_status);
    hub_plugin_register_headline("water", "공급 → 환수", water_headline);
    water_apply();
}

void hub_water_reload(void) { water_apply(); }
void hub_water_refresh(void) { s_dirty = true; }
bool hub_water_fault(void) { return s_run_on && s_fault; }

bool hub_water_get(float *supply, float *ret, int *age_s)
{
    if (!s_mx || !hub_plugin_enabled("water")) {
        return false;
    }
    xSemaphoreTake(s_mx, portMAX_DELAY);
    int16_t v0 = s_val[0], v1 = s_val[1];
    int64_t at = s_at_us;
    xSemaphoreGive(s_mx);
    if (!at || (v0 == NONE16 && v1 == NONE16)) {
        return false;
    }
    *supply = v0 == NONE16 ? NAN : v0 / 100.0f;
    *ret = v1 == NONE16 ? NAN : v1 / 100.0f;
    *age_s = (int)((esp_timer_get_time() - at) / 1000000);
    return true;
}

void hub_water_info_json(char *out, size_t cap)
{
    char a[MAX_DEV][24];
    int16_t t[MAX_DEV];
    int n;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    n = s_nfound;
    for (int i = 0; i < n; i++) addr_text(s_addr[i], a[i], sizeof(a[i]));
    memcpy(t, s_all, sizeof(t));
    xSemaphoreGive(s_mx);
    int o = snprintf(out, cap, "{\"installed\":%s,\"paused\":%s,\"fault\":%s,\"fails\":%d,\"pin\":%d,\"order\":%d,"
                     "\"offset_supply\":%.2f,\"offset_return\":%.2f,\"found\":[",
                     hub_plugin_enabled("water") ? "true" : "false", hub_plugin_paused("water") ? "true" : "false",
                     s_fault ? "true" : "false", s_fails, s_run_pin, s_order, s_soff / 100.0, s_roff / 100.0);
    for (int i = 0; i < n && o < (int)cap; i++) {
        o += snprintf(out + o, cap - (size_t)o, "%s\"%s\"", i ? "," : "", a[i]);
    }
    if (o < (int)cap) o += snprintf(out + o, cap - (size_t)o, "],\"temps\":[");   /* found 와 같은 순서, 보정 전 °C */
    for (int i = 0; i < n && o < (int)cap; i++) {
        if (t[i] == NONE16) o += snprintf(out + o, cap - (size_t)o, "%snull", i ? "," : "");
        else o += snprintf(out + o, cap - (size_t)o, "%s%.2f", i ? "," : "", t[i] / 100.0);
    }
    if (o < (int)cap) {
        snprintf(out + o, cap - (size_t)o, "]}");
    }
}

static void hexs(char *o, const uint8_t *b, int n)
{
    for (int i = 0; i < n; i++) sprintf(o + 2 * i, "%02x", b[i]);
}

bool hub_water_diag_json(char *out, size_t cap)
{
    if (!s_run_on || !s_alive) {
        snprintf(out, cap, "{\"error\":\"난방수 온도계가 돌고 있지 않습니다\"}");
        return false;
    }
    s_diag = 1;
    for (int i = 0; i < 100 && s_diag != 2; i++) {   /* 센서당 1초 남짓, 넉넉히 10초 */
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (s_diag != 2) {
        s_diag = 0;
        snprintf(out, cap, "{\"error\":\"시간 안에 끝나지 않음\"}");
        return false;
    }
    s_diag = 0;
    int o = snprintf(out, cap, "{\"sensors\":[");
    for (int i = 0; i < s_dg_n && o < (int)cap; i++) {
        const water_diag_t *d = &s_dg[i];
        char rom[17], a[19], b[19];
        hexs(rom, d->rom, 8);
        hexs(a, d->sp0, 9);
        hexs(b, d->sp1, 9);
        o += snprintf(out + o, cap - (size_t)o, "%s{\"rom\":\"%s\",\"sp_recall\":\"%s\",\"crc_recall\":%s,"
                      "\"conv_ms\":%d,\"sp_after\":\"%s\",\"crc_after\":%s}", i ? "," : "", rom, a,
                      d->ok0 ? "true" : "false", d->conv_ms, b, d->ok1 ? "true" : "false");
    }
    if (o < (int)cap) snprintf(out + o, cap - (size_t)o, "]}");
    return true;
}
