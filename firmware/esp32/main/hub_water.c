/*
 * hub_water.c -- 난방수·실외 온도계 플러그인: DS18B20(1-Wire) 을 보일러 공급관·환수관에, 하나 더 이으면 바깥에.
 *
 * 배선: 센서를 같은 세 선에 나란히 — 3V3(빨강) · GND(검정) · 데이터(노랑 등) → 플러그인 핀(기본 GPIO11).
 *       데이터–3V3 사이에 4.7kΩ(칩 안의 풀업도 켜지만 선이 1m 를 넘으면 모자라다. 바깥까지 길면 2.2kΩ 도).
 * 설치: 금속(동관·분배기) 배관 겉면에 서멀 패드/그리스로 붙이고 보온재로 감싼다. 겉면에서 재므로 물보다 조금 낮게
 *       읽히고 늦게 따라간다(관리 화면 도움말). 플라스틱 배관은 오차가 크다. 실외용은 해가 들지 않는 그늘에.
 * 역할: 센서마다 고유 주소(ROM)가 있다. 관리 화면 카드에서 찾은 센서마다 역할(공급·환수·실외·안 씀)을 고른다 —
 *       NVS "water"/"roles" = ([주소 u64 LE][역할 u8]) * n. 주소로 기억하므로 센서를 더 달아도 역할이 섞이지 않는다
 *       (예전엔 주소 순서 앞의 둘이 공급·환수라, 하나를 더 달면 자리가 바뀌었다).
 *       역할이 하나도 저장되지 않았으면(처음·옛 펌웨어에서 올라옴) 찾은 센서를 예전 규칙(주소 순, 저장된 '순서' 설정
 *       plug/water.order — 0 = 작은 주소가 공급, 하나뿐이면 0 공급·1 환수)으로 정해 한 번 저장한다. 그 뒤로 새로 찾은
 *       센서는 '안 씀' 으로 두고 카드에 '역할을 고르세요' 로 보인다. 빠진 센서의 역할은 기억해 둔다(다시 꽂으면 그대로).
 * 보정: 플러그인 설정의 '공급/환수/실외 온도 보정'(°C, ±, 기본 0)을 읽은 값에 더한다(저장은 1/100 °C, 키 soff·roff·ooff).
 *       예전(v1.3)의 '맞추기' 버튼이 NVS "water"/"soff","roff" 에 둔 값은 hub_plugins 가 처음 한 번 옮겨 온다.
 * 보내기: 간격(기본 10초)마다 읽고, 어느 하나가 0.2°C 넘게 바뀌었거나 5분이 지났으면 HUB_RK_CMD_WATER
 *       [공급 s16][환수 s16][실외 s16](1/100 °C, 0x7FFF = 없음 — 옛 드라이버는 앞의 둘만 읽는다).
 *       3번 연달아 아무 센서도 읽히지 않으면 고장(플랫폼 기기 오프라인).
 * 실외 값은 동파 방지(hub_freeze.c)가 날씨보다 먼저 쓴다(hub_water_outdoor).
 * 다시 찾기: 역할이 있는 센서가 안 보이면 1분마다, 다 보이면 10분마다(새로 단 센서를 재부팅 없이 찾게).
 * 1-Wire 는 Espressif 의 onewire_bus(RMT)·ds18b20 컴포넌트(Apache-2.0). 85.0°C 전원 켬 값·CRC 오류는 버린다.
 */
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_http_server.h"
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

#define MAX_DEV        4          /* 버스에서 읽는 센서 수 */
#define MAX_ROLE       6          /* 역할을 기억하는 센서 수(빠진 것 포함) */
#define FAIL_N         3          /* 연달아 이만큼 아무것도 못 읽으면 고장 */
#define SEND_DELTA_100 20         /* 0.2°C */
#define SEND_EVERY_S   300
#define RESCAN_S       60         /* 역할이 있는 센서가 안 보일 때 다시 찾는 간격 */
#define RESCAN_OK_S    600        /* 다 보일 때(새로 단 센서 찾기) */
#define NONE16         0x7FFF
#define NS             "water"
#define NSLOT          3          /* 0 공급 1 환수 2 실외 */

enum { R_NONE = 0, R_SUPPLY = 1, R_RETURN = 2, R_OUTDOOR = 3 };
static const char *const ROLE_NAME[] = { "안 씀", "공급", "환수", "실외" };

typedef struct {
    uint64_t addr;
    uint8_t role;
} role_t;

static volatile uint32_t s_gen;
static volatile bool s_alive, s_dirty, s_fault, s_rescan;
static bool s_run_on;
static int s_run_pin = -1, s_every_s = 10;
static int16_t s_off[NSLOT];                         /* 보정(1/100 °C): 공급·환수·실외 */
static SemaphoreHandle_t s_mx;                       /* 아래 값들 */
static int16_t s_val[NSLOT] = { NONE16, NONE16, NONE16 };   /* 보정 뒤 */
static int64_t s_at_us;
static uint64_t s_addr[MAX_DEV];
static int16_t s_all[MAX_DEV] = { NONE16, NONE16, NONE16, NONE16 };   /* 찾은 센서 전부의 보정 전 값(s_addr 순서) */
static int s_nfound;
static int s_fails;
static role_t s_roles[MAX_ROLE];
static int s_nroles;
static bool s_roles_loaded;

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

/* 주소를 화면용으로: 계열(28)-일련번호 6바이트 */
static void addr_text(uint64_t a, char *o, size_t cap)
{
    snprintf(o, cap, "%02x-%02x%02x%02x%02x%02x%02x", (unsigned)(a & 0xff), (unsigned)((a >> 48) & 0xff),
             (unsigned)((a >> 40) & 0xff), (unsigned)((a >> 32) & 0xff), (unsigned)((a >> 24) & 0xff),
             (unsigned)((a >> 16) & 0xff), (unsigned)((a >> 8) & 0xff));
}

/* 폼 칸 이름용: 일련번호 12자리(16진) */
static void addr_key(uint64_t a, char *o, size_t cap)
{
    snprintf(o, cap, "r%012llx", (unsigned long long)((a >> 8) & 0xffffffffffffULL));
}

/* ---------------------------------------------------------------- 역할(s_mx 안에서) */

static int role_of(uint64_t a)
{
    for (int i = 0; i < s_nroles; i++) {
        if (s_roles[i].addr == a) return s_roles[i].role;
    }
    return R_NONE;
}

static bool role_known(uint64_t a)
{
    for (int i = 0; i < s_nroles; i++) {
        if (s_roles[i].addr == a) return true;
    }
    return false;
}

static void roles_load(void)
{
    nvs_handle_t h;
    uint8_t b[MAX_ROLE * 9];
    size_t len = sizeof(b);
    s_nroles = 0;
    if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
        if (hs_get_blob(h, NS, "roles", b, &len) == ESP_OK) {
            for (size_t i = 0; i + 9 <= len && s_nroles < MAX_ROLE; i += 9) {
                uint64_t a = 0;
                for (int k = 7; k >= 0; k--) a = (a << 8) | b[i + k];
                if (b[i + 8] <= R_OUTDOOR) {
                    s_roles[s_nroles].addr = a;
                    s_roles[s_nroles].role = b[i + 8];
                    s_nroles++;
                }
            }
        }
        nvs_close(h);
    }
    s_roles_loaded = true;
}

static bool roles_save(void)
{
    uint8_t b[MAX_ROLE * 9];
    for (int i = 0; i < s_nroles; i++) {
        for (int k = 0; k < 8; k++) b[i * 9 + k] = (uint8_t)(s_roles[i].addr >> (8 * k));
        b[i * 9 + 8] = s_roles[i].role;
    }
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return false;
    esp_err_t e = s_nroles ? hs_set_blob(h, "roles", b, (size_t)s_nroles * 9) : hs_erase(h, "roles");
    if (e == ESP_OK || e == ESP_ERR_NVS_NOT_FOUND) e = nvs_commit(h);
    nvs_close(h);
    return e == ESP_OK;
}

/* 역할 하나 바꾸기(같은 역할이 다른 센서에 있으면 그쪽은 '안 씀'으로 — 한 역할엔 센서 하나). 꽉 차면 '안 씀' 인 것부터 밀어낸다 */
static void role_set(uint64_t a, int role)
{
    if (role != R_NONE) {
        for (int i = 0; i < s_nroles; i++) {
            if (s_roles[i].addr != a && s_roles[i].role == role) s_roles[i].role = R_NONE;
        }
    }
    for (int i = 0; i < s_nroles; i++) {
        if (s_roles[i].addr == a) {
            s_roles[i].role = (uint8_t)role;
            return;
        }
    }
    if (s_nroles == MAX_ROLE) {
        int k = -1;
        for (int i = 0; i < s_nroles; i++) {
            if (s_roles[i].role == R_NONE) { k = i; break; }
        }
        if (k < 0) return;
        memmove(&s_roles[k], &s_roles[k + 1], (size_t)(s_nroles - k - 1) * sizeof(role_t));
        s_nroles--;
    }
    s_roles[s_nroles].addr = a;
    s_roles[s_nroles].role = (uint8_t)role;
    s_nroles++;
}

/* 역할이 하나도 없을 때: 찾은 센서(주소 순)를 예전 규칙으로 정해 저장. 바뀌었으면 true */
static bool roles_from_legacy(const uint64_t *addr, int n)
{
    if (s_nroles || n <= 0) return false;
    int32_t order = 0;
    nvs_handle_t h;
    if (nvs_open("plug", NVS_READONLY, &h) == ESP_OK) {
        hs_get_i32(h, "plug", "water.order", &order);
        nvs_close(h);
    }
    if (n == 1) {
        role_set(addr[0], order ? R_RETURN : R_SUPPLY);
    } else {
        role_set(addr[order ? 1 : 0], R_SUPPLY);
        role_set(addr[order ? 0 : 1], R_RETURN);
        for (int i = 2; i < n; i++) role_set(addr[i], R_NONE);
    }
    char a0[24];
    addr_text(addr[0], a0, sizeof(a0));
    ESP_LOGI(TAG, "역할을 예전 규칙(순서 %d)으로 정해 저장: 센서 %d개, 첫 센서 %s = %s", (int)order, n, a0,
             ROLE_NAME[role_of(addr[0])]);
    roles_save();
    return true;
}

static void send_now(void)
{
    int16_t p[NSLOT];
    xSemaphoreTake(s_mx, portMAX_DELAY);
    memcpy(p, s_val, sizeof(p));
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
    for (int i = 1; i < n; i++) {                    /* 주소 순으로(핸들도 같이) — 화면·예전 규칙이 늘 같은 순서 */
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

/* 역할이 있는 센서가 모두 버스에 보이나(s_mx 안에서) */
static bool all_roles_found(const uint64_t *addr, int n)
{
    for (int r = 0; r < s_nroles; r++) {
        if (s_roles[r].role == R_NONE) continue;
        bool f = false;
        for (int i = 0; i < n; i++) {
            if (addr[i] == s_roles[r].addr) f = true;
        }
        if (!f) return false;
    }
    return true;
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
    int16_t sent[NSLOT] = { NONE16, NONE16, NONE16 };
    while (gen == s_gen) {
        int64_t now = esp_timer_get_time();
        if (s_diag == 1) {
            if (bus && n) water_diag_run(bus, dev, addr, n);
            else s_dg_n = 0;
            s_diag = 2;
        }
        if (s_rescan) {                                  /* 역할을 바꿨다: 다음 읽기를 바로(값이 곧 새 역할로) */
            s_rescan = false;
            next_read = 0;
        }
        if (bus && now >= next_scan) {
            free_devs(dev, &n);
            n = scan(bus, dev, addr);
            xSemaphoreTake(s_mx, portMAX_DELAY);
            int before = s_nfound;
            bool same = before == n && !memcmp(s_addr, addr, sizeof(uint64_t) * (size_t)n);
            memcpy(s_addr, addr, sizeof(uint64_t) * (size_t)n);
            s_nfound = n;
            roles_from_legacy(addr, n);
            bool all = all_roles_found(addr, n);
            int news = 0;
            for (int i = 0; i < n; i++) {
                if (!role_known(addr[i])) news++;
            }
            xSemaphoreGive(s_mx);
            next_scan = now + (int64_t)(all && n ? RESCAN_OK_S : RESCAN_S) * 1000000;
            if (n && !same) {
                char a0[24];
                addr_text(addr[0], a0, sizeof(a0));
                ESP_LOGI(TAG, "DS18B20 %d개 찾음(첫 %s)%s%s", n, a0, news ? " · 역할을 아직 안 고른 센서 있음" : "",
                         all ? "" : " · 역할이 있는 센서 중 안 보이는 것 있음");
            }
        }
        if (bus && now >= next_read) {
            next_read = now + (int64_t)s_every_s * 1000000;
            int16_t raw[NSLOT] = { NONE16, NONE16, NONE16 }, all[MAX_DEV] = { NONE16, NONE16, NONE16, NONE16 };
            bool any = false;
            if (n && ds18b20_trigger_temperature_conversion_for_all(bus) == ESP_OK) {   /* 0.8초 기다린다 */
                for (int i = 0; i < n; i++) {
                    float t;
                    if (ds18b20_get_temperature(dev[i], &t) == ESP_OK && t > -55 && t < 126) {
                        all[i] = (int16_t)lroundf(t * 100);
                        any = true;
                    }
                }
            }
            xSemaphoreTake(s_mx, portMAX_DELAY);
            for (int i = 0; i < n; i++) {
                int r = role_of(addr[i]);
                if (r != R_NONE && all[i] != NONE16) raw[r - 1] = all[i];
            }
            int16_t val[NSLOT];
            for (int k = 0; k < NSLOT; k++) {
                val[k] = raw[k] == NONE16 ? NONE16 : (int16_t)(raw[k] + s_off[k]);
            }
            memcpy(s_val, val, sizeof(val));
            memcpy(s_all, all, sizeof(all));
            if (any) s_at_us = now;
            xSemaphoreGive(s_mx);
            if (any) {
                if (s_fails >= FAIL_N) {
                    ESP_LOGI(TAG, "온도계 다시 응답");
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
            for (int k = 0; k < NSLOT; k++) {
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

static void val_text(char *o, size_t cap, int16_t v)
{
    if (v == NONE16) strlcpy(o, "–", cap);
    else snprintf(o, cap, "%.1f°C", v / 100.0);
}

static bool water_status(char *out, size_t cap)
{
    int16_t v[NSLOT];
    int n, news = 0, missing = 0;
    int64_t at;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    n = s_nfound;
    memcpy(v, s_val, sizeof(v));
    at = s_at_us;
    for (int i = 0; i < n; i++) {
        if (!role_known(s_addr[i])) news++;
    }
    for (int r = 0; r < s_nroles; r++) {
        bool f = false;
        for (int i = 0; i < n; i++) {
            if (s_addr[i] == s_roles[r].addr) f = true;
        }
        if (!f && s_roles[r].role != R_NONE) missing++;
    }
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
    char a[16], b[16], c[16];
    val_text(a, sizeof(a), v[0]);
    val_text(b, sizeof(b), v[1]);
    val_text(c, sizeof(c), v[2]);
    int o = snprintf(out, cap, "공급 %s · 환수 %s · 실외 %s · 찾은 센서 %d개 · %d초 전", a, b, c, n,
                     (int)((esp_timer_get_time() - at) / 1000000));
    if (news && o < (int)cap) o += snprintf(out + o, cap - (size_t)o, " · 새 센서 %d개 — 아래에서 역할을 고르세요", news);
    if (missing && o < (int)cap) snprintf(out + o, cap - (size_t)o, " · 역할을 정한 센서 %d개가 안 보입니다", missing);
    return true;
}

static void water_headline(char *out, size_t cap)
{
    int16_t v[NSLOT];
    xSemaphoreTake(s_mx, portMAX_DELAY);
    memcpy(v, s_val, sizeof(v));
    xSemaphoreGive(s_mx);
    const char *sp = "<span style=\"font-size:16px;font-weight:400\">";
    out[0] = 0;
    if (v[0] != NONE16 || v[1] != NONE16) {
        char sv[12] = "–", rv[12] = "–";
        if (v[0] != NONE16) snprintf(sv, sizeof(sv), "%.1f", v[0] / 100.0);
        if (v[1] != NONE16) snprintf(rv, sizeof(rv), "%.1f", v[1] / 100.0);
        snprintf(out, cap, "%s %s→</span> %s %s°C (공급 → 환수)</span>", sv, sp, rv, sp);
    }
    if (v[2] != NONE16) {
        size_t l = strlen(out);
        snprintf(out + l, cap - l, "%s%.1f %s°C (실외)</span>", l ? "<br>" : "", v[2] / 100.0, sp);
    }
}

/* 설정 폼 안: 찾은 센서(와 역할을 기억해 둔 빠진 센서)마다 지금 값·역할 고르기 */
static void water_form(char *o, size_t cap)
{
    uint64_t a[MAX_DEV + MAX_ROLE];
    int16_t t[MAX_DEV + MAX_ROLE];
    int role[MAX_DEV + MAX_ROLE], n, m;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    n = s_nfound;
    for (int i = 0; i < n; i++) {
        a[i] = s_addr[i];
        t[i] = s_all[i];
        role[i] = role_known(a[i]) ? role_of(a[i]) : -1;      /* -1 = 처음 보는 센서 */
    }
    m = n;
    for (int r = 0; r < s_nroles; r++) {                      /* 안 보이는 센서(역할이 있는 것만) */
        bool f = false;
        for (int i = 0; i < n; i++) {
            if (a[i] == s_roles[r].addr) f = true;
        }
        if (!f && s_roles[r].role != R_NONE) {
            a[m] = s_roles[r].addr;
            t[m] = NONE16;
            role[m] = s_roles[r].role;
            m++;
        }
    }
    xSemaphoreGive(s_mx);
    static char line[420];                                   /* httpd 스택이 빠듯해 static(웹 처리는 한 번에 하나) */
    char at[24], k[16], tv[16];
    strlcat(o, "<label>센서마다 역할</label>", cap);
    if (!m) {
        strlcat(o, "<p class=muted style=\"margin:0 0 8px\">아직 찾은 센서가 없습니다.</p>", cap);
        return;
    }
    strlcat(o, "<div style=\"margin:0 0 8px\">", cap);
    for (int i = 0; i < m; i++) {
        addr_text(a[i], at, sizeof(at));
        addr_key(a[i], k, sizeof(k));
        if (i >= n) strlcpy(tv, "안 보임", sizeof(tv));
        else val_text(tv, sizeof(tv), t[i]);
        int sel = role[i] < 0 ? R_NONE : role[i];
        snprintf(line, sizeof(line), "<div class=row style=\"gap:8px;flex-wrap:wrap\"><span><code>%s</code> · <b>%s</b>%s</span>"
                 "<select name=%s style=\"width:auto\">", at, tv, role[i] < 0 ? " · <span class=warn>새 센서</span>" : "", k);
        strlcat(o, line, cap);
        for (int r = R_SUPPLY; r <= R_OUTDOOR + 1; r++) {     /* 공급·환수·실외·안 씀 순서로 */
            int rv = r > R_OUTDOOR ? R_NONE : r;
            snprintf(line, sizeof(line), "<option value=%d%s>%s</option>", rv, rv == sel ? " selected" : "", ROLE_NAME[rv]);
            strlcat(o, line, cap);
        }
        strlcat(o, "</select></div>", cap);
    }
    strlcat(o, "<p class=muted style=\"margin:4px 0 0\">값은 보정 전입니다. 한 역할에는 센서 하나 — 같은 역할을 둘에 주면 "
               "아래쪽 것만 남습니다. 안 보이는 센서를 '안 씀'으로 두면 잊습니다.</p></div>", cap);
}

/* 저장: 폼의 r<일련번호>=<역할> 들 */
static bool water_form_apply(const char *form, char *err, size_t errlen)
{
    (void)err;
    (void)errlen;
    uint64_t a[MAX_DEV + MAX_ROLE];
    int n = 0;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    for (int i = 0; i < s_nfound; i++) a[n++] = s_addr[i];
    for (int r = 0; r < s_nroles; r++) {
        bool f = false;
        for (int i = 0; i < n; i++) {
            if (a[i] == s_roles[r].addr) f = true;
        }
        if (!f) a[n++] = s_roles[r].addr;
    }
    bool changed = false;
    for (int i = 0; i < n; i++) {
        char k[16], v[4];
        addr_key(a[i], k, sizeof(k));
        if (httpd_query_key_value(form, k, v, sizeof(v)) != ESP_OK || !isdigit((unsigned char)v[0])) continue;
        int r = atoi(v);
        if (r < R_NONE || r > R_OUTDOOR) continue;
        bool known = role_known(a[i]);
        bool present = false;
        for (int j = 0; j < s_nfound; j++) {
            if (s_addr[j] == a[i]) present = true;
        }
        if (!present && r == R_NONE) {                        /* 안 보이는 센서를 '안 씀' → 잊기 */
            for (int j = 0; j < s_nroles; j++) {
                if (s_roles[j].addr == a[i]) {
                    memmove(&s_roles[j], &s_roles[j + 1], (size_t)(s_nroles - j - 1) * sizeof(role_t));
                    s_nroles--;
                    changed = true;
                    break;
                }
            }
            continue;
        }
        if (!known || role_of(a[i]) != r) {
            role_set(a[i], r);
            changed = true;
        }
    }
    bool ok = !changed || roles_save();
    xSemaphoreGive(s_mx);
    if (changed) {
        ESP_LOGI(TAG, "센서 역할 저장%s", ok ? "" : " 실패");
        s_rescan = true;
    }
    if (!ok) {
        snprintf(err, errlen, "센서 역할을 저장하지 못했습니다");
    }
    return ok;
}

/* ---------------------------------------------------------------- 시작·적용 */

static void water_apply(void)
{
    bool want = hub_plugin_enabled("water") && !hub_plugin_paused("water");
    int pin = hub_plugin_get("water", "pin");
    s_every_s = hub_plugin_get("water", "every");    /* 간격·보정은 라이브로(다음 읽기부터) */
    s_off[0] = (int16_t)hub_plugin_get("water", "soff");
    s_off[1] = (int16_t)hub_plugin_get("water", "roff");
    s_off[2] = (int16_t)hub_plugin_get("water", "ooff");
    if (want == s_run_on && (!want || pin == s_run_pin)) {
        s_rescan = true;
        return;
    }
    s_gen++;
    for (int i = 0; i < 200 && s_alive; i++) {
        vTaskDelay(pdMS_TO_TICKS(25));               /* 태스크는 0.5초 주기(변환 대기 0.8초 포함해도 5초 안) */
    }
    if (s_alive) {
        ESP_LOGE(TAG, "온도계 태스크가 끝나지 않아 다시 적용 못 함(관리 화면에서 다시 저장)");
        return;
    }
    s_run_on = want;
    s_run_pin = pin;
    s_fails = 0;
    s_fault = false;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    s_nfound = 0;
    s_at_us = 0;
    for (int k = 0; k < NSLOT; k++) s_val[k] = NONE16;
    for (int i = 0; i < MAX_DEV; i++) s_all[i] = NONE16;
    if (!s_roles_loaded) roles_load();
    xSemaphoreGive(s_mx);
    if (want) {
        ESP_LOGI(TAG, "온도계: GPIO%d, %d초마다, 역할 기억 %d개", pin, s_every_s, s_nroles);
        xTaskCreate(water_task, "hub_water", 3072, (void *)(uintptr_t)s_gen, 3, NULL);   /* 실측 사용 2.1KB(역할 전) */
    } else {
        ESP_LOGI(TAG, "온도계 %s", hub_plugin_paused("water") ? "멈춤" : "꺼짐");
    }
}

void hub_water_start(void)
{
    s_mx = xSemaphoreCreateMutex();
    hub_plugin_register_status("water", water_status);
    hub_plugin_register_headline("water", "공급 → 환수 · 실외", water_headline);
    hub_plugin_register_form("water", water_form, water_form_apply);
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

bool hub_water_outdoor(float *t, int *age_s)
{
    if (!s_mx || !hub_plugin_enabled("water") || hub_plugin_paused("water") || s_fault) {
        return false;
    }
    xSemaphoreTake(s_mx, portMAX_DELAY);
    int16_t v = s_val[2];
    int64_t at = s_at_us;
    xSemaphoreGive(s_mx);
    if (!at || v == NONE16) {
        return false;
    }
    *t = v / 100.0f;
    *age_s = (int)((esp_timer_get_time() - at) / 1000000);
    return true;
}

void hub_water_info_json(char *out, size_t cap)
{
    char a[MAX_DEV][24];
    int16_t t[MAX_DEV];
    int r[MAX_DEV];
    int n;
    xSemaphoreTake(s_mx, portMAX_DELAY);
    n = s_nfound;
    for (int i = 0; i < n; i++) {
        addr_text(s_addr[i], a[i], sizeof(a[i]));
        r[i] = role_known(s_addr[i]) ? role_of(s_addr[i]) : -1;
    }
    memcpy(t, s_all, sizeof(t));
    xSemaphoreGive(s_mx);
    int o = snprintf(out, cap, "{\"installed\":%s,\"paused\":%s,\"fault\":%s,\"fails\":%d,\"pin\":%d,"
                     "\"offset_supply\":%.2f,\"offset_return\":%.2f,\"offset_outdoor\":%.2f,\"found\":[",
                     hub_plugin_enabled("water") ? "true" : "false", hub_plugin_paused("water") ? "true" : "false",
                     s_fault ? "true" : "false", s_fails, s_run_pin, s_off[0] / 100.0, s_off[1] / 100.0, s_off[2] / 100.0);
    for (int i = 0; i < n && o < (int)cap; i++) {
        o += snprintf(out + o, cap - (size_t)o, "%s\"%s\"", i ? "," : "", a[i]);
    }
    if (o < (int)cap) o += snprintf(out + o, cap - (size_t)o, "],\"roles\":[");   /* found 와 같은 순서. null = 아직 안 고름 */
    for (int i = 0; i < n && o < (int)cap; i++) {
        static const char *const RK[] = { "none", "supply", "return", "outdoor" };
        if (r[i] < 0) o += snprintf(out + o, cap - (size_t)o, "%snull", i ? "," : "");
        else o += snprintf(out + o, cap - (size_t)o, "%s\"%s\"", i ? "," : "", RK[r[i]]);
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
