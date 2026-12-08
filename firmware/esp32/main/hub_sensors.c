/*
 * hub_sensors.c -- 허브에 직접 꽂는 센서: 온습도계(SHT31·BME280·MPL3115A2) + 가스 계량기 펄스(리드 스위치).
 * Pi 의 roomsensor.py / gasmeter.py 를 옮긴 것. 값은 hub_uplink 로 SmartThings 에 보낸다(Zigbee/LAN).
 *
 * 각각 '플러그인'이라 관리 화면(/admin)에서 추가·삭제하고 핀을 바꾼다(hub_plugins.c, 기본값 아래).
 *   온습도계  : 모두 I2C — SDA = GPIO6, SCL = GPIO7, 3.3V. 1분마다 잰다.
 *              SHT31 0x44(온도·습도) · BME280 0x76/0x77(온도·습도·기압, BMP280 이면 습도 없음) · MPL3115A2 0x60(온도·기압)
 *              주소가 서로 달라 같은 네 선에 나란히 물려도 된다. 온도·습도·기압을 각각 어느 센서에서 읽을지
 *              관리 화면에서 고른다(type = 온도 센서, hsrc·psrc).
 *              보고 HUB_RK_CMD_ROOM [온도 s16][습도 s16][기압 u16 1/10 hPa] — 옛 드라이버는 앞의 둘만.
 *   가스 계량기: 리드 스위치 한쪽 = GPIO10, 다른 쪽 = GND (내부 풀업). 1펄스 = 0.01 m³.
 *              닫힘 0.1초 이상 + 그 전에 열림 0.3초 이상이어야 1개로 센다(접점 떨림·자석 앞 정지 대비).
 *              누적 개수와 보정값(계량기 숫자)은 NVS 에 저장해 재부팅해도 이어진다.
 *
 *   가스 값은 허브 공용 서버 API(/api/v1/state·/metrics)로 나간다(플러그인이 자기 경로를 열지 않는다).
 *   계량기 숫자 맞추기는 관리 화면(로그인 필요)에서.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "hub_store.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include "hub_sensors.h"
#include "hub_proxy.h"
#include "hub_uplink.h"
#include "hub_plugins.h"
#include "hub_expose.h"
#include "hub_tariff.h"
#include "hub_events.h"
#include "hub_api.h"
#include "hub_room_calc.h"
#include "hub_bbox.h"
#include "hub_water.h"
#include "hub_freeze.h"

static const char *TAG = "HUB_SENSORS";

#define SHT_ADDR     0x44

/* 핀·간격·펄스 양은 플러그인 설정(관리 화면, hub_plugins.c)에서 온다 */
static int s_sda, s_scl, s_every_s, s_gas_pin;
static uint32_t s_step_l;
#define GAS_STEP_L   s_step_l
#define GAS_LOW_MS   100
#define GAS_HIGH_MS  300
#define GAS_POLL_MS  20
#define FLOW_STOP_S  900              /* 이만큼 펄스가 없으면 유량 0 */
/* 고장 판정. 온습도계: 읽기 실패하면 20초 뒤 다시, 3번 연속이면 오프라인(그 뒤로는 30초마다 다시 본다).
 * 가스 계량기: 보일러를 쓰는 동안 펄스가 없으면 '펄스 없음' 경고(고장 비트). 펄스가 오면 0부터 다시 센다.
 *   보일러 조절기 상태의 연소 표시(난방·온수)가 켜져 있던 시간을 더한다. 한도 = 1펄스 양(L) × 60초, 최소 10분.
 *   실측(2026-11-24 새벽, 난방만): 연소 시작 → 첫 펄스 20~32초, 펄스 사이에 쌓인 연소 시간 보통 67~69초·가장 길게 85초.
 *   온수만 쓸 때(약한 불)는 아직 못 봤다 — 펄스마다 '직전 펄스 뒤 연소 시간'을 난방/온수로 나눠 세어 두고(아래 bp_*,
 *   플래시에 남음) 그 분포를 보면서 한도를 줄인다.
 *   보일러 조절기가 연결돼 있지 않으면 예전처럼 각방 '난방 중' 시간으로: 한도 = 1펄스 양 × 180초, 최소 30분(버너가
 *   켜졌다 꺼졌다 하는 것을 감안). */
#define ROOM_FAIL_N       3
#define ROOM_RETRY_S      20
#define ROOM_RETRY_BAD_S  30
#define GAS_FAULT_MIN_S   1800
#define GAS_FAULT_S_PER_L 180
#define GAS_WATCH_S       5
#define GAS_BURN_MIN_S    600
#define GAS_BURN_S_PER_L  60
#define RING         1024             /* 최근 24시간 펄스 시각(초). 넘치면 '하루' 가 적게 나온다 */
#define NS           "gas"
#define UNSET        0xFFFFFFFFu

static SemaphoreHandle_t s_lock;
static uint32_t s_count;              /* 누적 펄스 */
static uint32_t s_base_l = UNSET;     /* 보정: 이 개수일 때 계량기 숫자(L) */
static uint32_t s_base_count;
static uint32_t s_ring[RING];
static uint32_t s_ring_n, s_ring_head;
static uint32_t s_last_s, s_gap_s;    /* 마지막 펄스 시각(부팅 후 초), 직전 간격 */
static volatile bool s_gas_dirty, s_plug_dirty, s_room_dirty;
static uint32_t s_count_unsaved;     /* 아직 NVS 에 안 쓴 펄스 수 */
/* 센서마다 독립: 세대 번호가 바뀌면 그 센서 태스크만 스스로 종료한다(다른 센서는 안 건드림). */
static volatile uint32_t s_gas_gen, s_room_gen;
static volatile bool s_gas_alive, s_room_alive;
/* 일부러 재시작할 때(주기 재부팅, 펌웨어 올리기 등) 리드 스위치의 상태를 플래시로 넘겨준다. 재시작부터 가스 태스크가
 * 다시 돌 때까지 약 2초는 스위치를 못 본다. 그 사이에 자석이 와서 닫혔고 다시 볼 때도 닫혀 있으면, 예전에는 "이미 센
 * 닫힘인지" 몰라서 세지 않았다(그 펄스를 잃음). 재시작 직전에 "다음 닫힘은 새 펄스" 였는지를 넘겨주면 그 펄스를 센다.
 * RAM 이 아니라 플래시에 두는 까닭: 다른 빌드로 넘어가는 펌웨어 업데이트에서도 이어져야 한다(RAM 은 배치가 달라진다).
 * 부팅할 때 한 번 읽고 바로 지운다 — 전원이 끊겼다 켜졌거나 저절로 재시작했으면 값이 없고, 예전처럼 세지 않는
 * 쪽(두 번 세지 않는 쪽)으로 둔다. */
#define GK_NONE 0
#define GK_NEXT_NEW 1                         /* 다음에 닫히면(또는 지금 닫혀 있는 것이) 새 펄스 */
#define GK_COUNTED 2                          /* 닫혀 있고 이미 셌다 */
static uint8_t s_gas_keep;                    /* 부팅 때 플래시에서 읽은 값(첫 가스 태스크가 한 번 쓴다) */
static volatile bool s_gas_next_new;          /* 지금 닫히면(또는 닫혀 있는 것이) 새 펄스인가 — 가스 태스크가 갱신 */
static volatile uint32_t s_gas_closed_ms;     /* 마지막으로 닫혀 있던 길이(자석이 스위치 앞에 머문 시간) */
/* 지금 돌고 있는 설정(바뀐 센서만 다시 적용하려고 비교용) */
static bool s_run_gas_on, s_run_room_on;
static int s_run_gas_pin = -1, s_run_sda = -1, s_run_scl = -1, s_run_rtype = -1;
static int16_t s_room_t100, s_room_h100;      /* 마지막 온습도(서버 API 용). 습도가 없으면 h100 = NO_HUM */
static uint16_t s_room_p10;                   /* 기압 1/10 hPa, 0 = 없음 */
static int64_t s_room_at_us;
static volatile bool s_room_fault, s_gas_fault;
static volatile int s_room_fails;             /* 연속 읽기 실패 */
static volatile uint32_t s_gas_heat_s;        /* 마지막 펄스 뒤로 '난방 중' 이었던 시간(초) — 보일러 조절기가 없을 때만 */
static volatile uint32_t s_gas_burn_s;        /* 마지막 펄스 뒤로 보일러가 연소한 시간(초) */
static volatile bool s_heating_now;           /* 마지막으로 본 '난방 중'(diag 용) */
static volatile int s_burning_now = -1;       /* 마지막으로 본 연소 표시(비트 1 난방 2 온수, 0 없음, -1 모름) */
static volatile bool s_gas_hw_seen;           /* 마지막 펄스 뒤로 온수 연소가 있었나 */
/* 펄스마다 '직전 펄스 뒤 연소한 시간'의 분포 — 한도를 정하려고 센다. [0] 난방만, [1] 온수 연소가 끼었음.
 * 칸 경계(초) BP_EDGE, 마지막 칸은 그 이상. 경고 중에 온 펄스(고장에서 풀리는 펄스)는 세지 않는다. 플래시에 남는다. */
#define BP_N 8
static const uint16_t BP_EDGE[BP_N - 1] = { 30, 60, 90, 120, 180, 300, 600 };
#define BP_MAGIC 0x42503031u                  /* "BP01" */
typedef struct {
    uint32_t magic;
    uint32_t hist[2][BP_N];
    uint32_t max_s[2];
} bp_stat_t;
static bp_stat_t s_bp = { .magic = BP_MAGIC };
static uint32_t s_bp_last_s;                  /* 마지막 펄스의 값(이번 부팅) */
static volatile bool s_bp_dirty;

uint8_t hub_sensors_faults(void)
{
    return (uint8_t)((s_room_fault && s_run_room_on ? PLUG_ROOM : 0) | (s_gas_fault && s_run_gas_on ? PLUG_GAS : 0) |
                     (hub_water_fault() ? PLUG_WATER : 0) |
                     hub_plugins_paused_mask());     /* 멈춘 센서도 값이 안 오므로 오프라인으로 */
}

void hub_sensors_plugins_changed(void) { s_plug_dirty = true; }

/* 플랫폼에 알림: [켜진 플러그인 비트][고장 비트]. 옛 드라이버는 첫 바이트만 본다 */
static void send_plugins(void)
{
    /* 켜진 플러그인 · 오프라인으로 볼 것(고장 + 멈춤) · 그 가운데 멈춤(드라이버가 이유를 "멈춤" 으로 적는다) */
    uint8_t m[3] = { hub_plugins_mask(), hub_sensors_faults(), hub_plugins_paused_mask() };
    hub_uplink_send(HUB_RK_CMD_PLUGINS, m, 3);
}

static uint32_t gas_fault_limit_s(void)
{
    uint32_t lim = s_step_l * GAS_FAULT_S_PER_L;
    return lim < GAS_FAULT_MIN_S ? GAS_FAULT_MIN_S : lim;
}

static uint32_t gas_burn_limit_s(void)
{
    uint32_t lim = s_step_l * GAS_BURN_S_PER_L;
    return lim < GAS_BURN_MIN_S ? GAS_BURN_MIN_S : lim;
}

static uint32_t now_s(void) { return (uint32_t)(esp_timer_get_time() / 1000000); }

/* ---- 재부팅을 넘기는 사용량(지난 하루·한 시간) ----
 * 펄스 시각(s_ring)은 RAM 에만 있어서, 재부팅하면 '지난 하루'와 '지난 한 시간'이 0 부터 다시 셌다(재부팅 직후엔 둘이
 * 같은 값). 10분 칸 144개(24시간)에 칸마다 펄스 수를 담아 플래시에 둔다. 칸은 벽시계 기준(epoch/600)이라 시계가 맞은
 * 뒤에만 쓰고 읽는다.
 *   s_carry   부팅 때 플래시에서 읽은 것 = 이번 부팅 전의 펄스(그 뒤로 안 바뀜)
 *   저장      s_carry + 이번 부팅의 펄스(s_ring)를 지금 시각 기준으로 다시 깔아서 쓴다
 * 저장은 10분 칸이 넘어갈 때와 일부러 재시작하기 직전에만(플래시를 아낀다) — 갑자기 꺼지면 마지막 10분쯤은 빠진다. */
#define BK_S     600
#define BK_N     144
#define BK_MAGIC 0x676b3031u          /* "gk01" */
typedef struct {
    uint32_t magic;
    uint32_t last;                    /* b[0] 이 가리키는 칸 번호(epoch / BK_S). b[k] 는 칸 (last - k) */
    uint8_t  b[BK_N];
} gas_bk_t;
static gas_bk_t s_carry;              /* magic 이 맞을 때만 유효 */
static uint32_t s_bk_saved_idx;       /* 마지막으로 저장한 때의 칸 번호 */
static volatile bool s_bk_dirty;      /* 저장한 뒤로 펄스가 있었다 */

static bool wall_now(uint32_t *epoch)
{
    time_t t = time(NULL);
    if (t < 1700000000) {
        return false;                 /* 시계가 아직 안 맞음 */
    }
    *epoch = (uint32_t)t;
    return true;
}

/* 이번 부팅 전의 펄스 가운데 지난 하루·한 시간에 드는 수(칸 단위 — 10분까지 어긋날 수 있다). 호출자가 s_lock 보유 */
static void carry_counts(uint32_t *hour, uint32_t *day)
{
    uint32_t now;
    *hour = *day = 0;
    if (s_carry.magic != BK_MAGIC || !wall_now(&now)) {
        return;
    }
    for (int k = 0; k < BK_N; k++) {
        if (!s_carry.b[k] || s_carry.last < (uint32_t)k) {
            continue;
        }
        uint32_t end = (s_carry.last - (uint32_t)k + 1) * BK_S;      /* 그 칸이 끝나는 시각 */
        if (end > now) {
            end = now;
        }
        if (now - end < 86400) {
            *day += s_carry.b[k];
        }
        if (now - end < 3600) {
            *hour += s_carry.b[k];
        }
    }
}

/* 지금 시각 기준으로 칸을 다시 깔아 플래시에 쓴다(시계가 안 맞으면 건너뜀) */
static void bk_save(void)
{
    uint32_t now;
    if (!wall_now(&now)) {
        return;
    }
    gas_bk_t *n = calloc(1, sizeof(*n));
    if (!n) {
        return;
    }
    n->magic = BK_MAGIC;
    n->last = now / BK_S;
    uint32_t up = now_s();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_carry.magic == BK_MAGIC) {                 /* 이번 부팅 전의 것: 칸 번호만 옮긴다 */
        for (int k = 0; k < BK_N; k++) {
            if (s_carry.b[k] && s_carry.last >= (uint32_t)k) {
                uint32_t idx = s_carry.last - (uint32_t)k;
                if (idx <= n->last && n->last - idx < BK_N) {
                    n->b[n->last - idx] = s_carry.b[k];
                }
            }
        }
    }
    for (uint32_t i = 0; i < s_ring_n; i++) {        /* 이번 부팅의 펄스: 부팅 후 초 → 벽시계 → 칸 */
        uint32_t ts = s_ring[(s_ring_head + RING - 1 - i) % RING];
        uint32_t idx = (now - (up - ts)) / BK_S;
        if (idx <= n->last && n->last - idx < BK_N && n->b[n->last - idx] < 0xff) {
            n->b[n->last - idx]++;
        }
    }
    xSemaphoreGive(s_lock);
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_blob(h, "bk", n, sizeof(*n));
        nvs_commit(h);
        nvs_close(h);
        s_bk_saved_idx = n->last;
        s_bk_dirty = false;
    }
    free(n);
}

/* ---------------------------------------------------------------- 저장 */

static void gas_load(void)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) == ESP_OK) {
        hs_get_u32(h, NS, "count", &s_count);
        hs_get_u32(h, NS, "base_l", &s_base_l);
        hs_get_u32(h, NS, "base_cnt", &s_base_count);
        size_t sz = sizeof(s_carry);
        if (nvs_get_blob(h, "bk", &s_carry, &sz) != ESP_OK || sz != sizeof(s_carry) || s_carry.magic != BK_MAGIC) {
            memset(&s_carry, 0, sizeof(s_carry));    /* 없거나 다른 형식 — 이번 부팅부터 센다 */
        }
        size_t bsz = sizeof(s_bp);
        if (hs_get_blob(h, NS, "bp", &s_bp, &bsz) != ESP_OK || bsz != sizeof(s_bp) || s_bp.magic != BP_MAGIC) {
            memset(&s_bp, 0, sizeof(s_bp));
            s_bp.magic = BP_MAGIC;
        }
        s_gas_keep = GK_NONE;                        /* 재시작 직전에 넘겨준 스위치 상태: 한 번 읽고 지운다 */
        if (hs_get_u8(h, NS, "keep", &s_gas_keep) == ESP_OK && s_gas_keep != GK_NONE) {
            hs_erase(h, "keep");
            nvs_commit(h);
        }
        if (s_gas_keep != GK_NEXT_NEW && s_gas_keep != GK_COUNTED) {
            s_gas_keep = GK_NONE;
        }
        nvs_close(h);
    }
}

static void bp_save(void)
{
    if (!s_bp_dirty) {
        return;
    }
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) == ESP_OK) {
        s_bp_dirty = false;
        hs_set_blob(h, "bp", &s_bp, sizeof(s_bp));
        nvs_commit(h);
        nvs_close(h);
    }
}

static void gas_save(bool base)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    hs_set_u32(h, "count", s_count);
    if (base) {
        hs_set_u32(h, "base_l", s_base_l);
        hs_set_u32(h, "base_cnt", s_base_count);
    }
    nvs_commit(h);
    nvs_close(h);
}

/* ---------------------------------------------------------------- 가스 */

static gas_view_t gas_view(void)
{
    gas_view_t v = { 0 };
    uint32_t t = now_s(), hour = 0, day = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    v.count = s_count;
    v.reading_l = s_base_l == UNSET ? UNSET : s_base_l + (s_count - s_base_count) * GAS_STEP_L;
    for (uint32_t i = 0; i < s_ring_n; i++) {
        uint32_t ts = s_ring[(s_ring_head + RING - 1 - i) % RING];
        if (t - ts <= 3600) {
            hour++;
        }
        if (t - ts <= 86400) {
            day++;
        }
    }
    {
        uint32_t ch, cd;                             /* 이번 부팅 전의 펄스(플래시에서 읽은 것) */
        carry_counts(&ch, &cd);
        hour += ch;
        day += cd;
    }
    if (s_last_s && t - s_last_s <= FLOW_STOP_S) {
        uint32_t since = t - s_last_s;
        uint32_t gap = s_gap_s > since ? s_gap_s : since;
        if (gap < 1) {
            gap = 1;
        }
        v.flow_lph = GAS_STEP_L * 3600 / gap;
    }
    xSemaphoreGive(s_lock);
    v.hour_l = hour * GAS_STEP_L;
    v.day_l = day * GAS_STEP_L;
    v.closed_ms = s_gas_closed_ms;
    v.closed_now = s_run_gas_on && s_run_gas_pin >= 0 && gpio_get_level(s_run_gas_pin) == 0;
    v.no_pulse = s_gas_fault;
    v.burn_s = s_gas_burn_s;
    return v;
}

static void gas_pulse(void)
{
    uint32_t t = now_s();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_count++;
    s_gap_s = s_last_s ? t - s_last_s : 0;
    s_last_s = t;
    s_ring[s_ring_head] = t;
    s_ring_head = (s_ring_head + 1) % RING;
    if (s_ring_n < RING) {
        s_ring_n++;
    }
    xSemaphoreGive(s_lock);
    s_count_unsaved++;        /* NVS 저장은 펄스마다 하지 않고 모아서(아래) — Zigbee 자격증명 있는 플래시 마모·간섭 줄임 */
    s_bk_dirty = true;
    if (s_gas_burn_s && !s_gas_fault) {   /* 한도를 정하려고: 이 펄스까지 연소한 시간을 센다 */
        int k = s_gas_hw_seen ? 1 : 0, b = 0;
        while (b < BP_N - 1 && s_gas_burn_s >= BP_EDGE[b]) {
            b++;
        }
        s_bp.hist[k][b]++;
        if (s_gas_burn_s > s_bp.max_s[k]) {
            s_bp.max_s[k] = s_gas_burn_s;
        }
        s_bp_last_s = s_gas_burn_s;
        s_bp_dirty = true;
    }
    s_gas_heat_s = 0;
    s_gas_burn_s = 0;
    s_gas_hw_seen = false;
    if (s_gas_fault) {        /* 펄스가 다시 온다: 값 보고보다 먼저 '정상' 을 알린다 */
        s_gas_fault = false;
        ESP_LOGI(TAG, "가스 계량기: 펄스가 다시 들어옴 — 정상");
        hub_event(EV_GAS_NO_PULSE, NULL, 0, 0);
        send_plugins();
    }
    s_gas_dirty = true;
    hub_event(EV_GAS_PULSE, NULL, (int32_t)s_count, (int32_t)s_step_l);   /* 서버가 정확한 시각으로 다시 셀 수 있게 */
    ESP_LOGI(TAG, "가스 펄스 %lu", (unsigned long)s_count);
}

static void send_gas(void);

/* 일부러 재시작하기 직전(OTA·재부팅 버튼·Zigbee 되살리기): 아직 안 쓴 누적 펄스와 사용량 칸을 플래시에 쓴다 */
static void gas_flush(void)
{
    if (!s_lock || !s_run_gas_on) {
        return;
    }
    if (s_count_unsaved) {
        s_count_unsaved = 0;
        gas_save(false);
    }
    bp_save();
    bk_save();
}

void hub_sensors_flush(void)
{
    gas_flush();
    if (s_run_gas_on && s_gas_alive) {              /* 재시작 뒤의 가스 태스크에게 스위치 상태를 넘긴다 */
        nvs_handle_t h;
        if (nvs_open(NS, NVS_READWRITE, &h) == ESP_OK) {
            hs_set_u8(h, "keep", s_gas_next_new ? GK_NEXT_NEW : GK_COUNTED);
            nvs_commit(h);
            nvs_close(h);
        }
    }
}

/* GAS_WATCH_S 초마다: 보일러가 연소한 시간(보일러 조절기가 없으면 '난방 중' 인 시간)을 쌓고, 한도를 넘도록 펄스가
 * 없으면 '펄스 없음' 경고를 낸다. 경고 중에도 연소 시간은 계속 센다(관리 화면·API 에 보인다) */
static void gas_watch(void)
{
    int burn = hub_api_burning();
    s_burning_now = burn;
    s_heating_now = burn < 0 && hub_api_heating();
    if (burn > 0) {
        s_gas_burn_s += GAS_WATCH_S;
        if (burn & 2) {
            s_gas_hw_seen = true;
        }
    }
    if (s_heating_now) {
        s_gas_heat_s += GAS_WATCH_S;
    }
    if (s_gas_fault) {
        return;
    }
    bool by_burn = s_gas_burn_s >= gas_burn_limit_s();
    if (by_burn || s_gas_heat_s >= gas_fault_limit_s()) {
        s_gas_fault = true;
        ESP_LOGW(TAG, "가스 계량기: 보일러가 %s %lu분 동안 펄스 없음 — 경고(스위치 선·자석 위치 확인)",
                 by_burn ? "연소한" : "난방한", (unsigned long)((by_burn ? s_gas_burn_s : s_gas_heat_s) / 60));
        hub_event(EV_GAS_NO_PULSE, NULL, 1, (int32_t)(by_burn ? s_gas_burn_s : s_gas_heat_s));
        send_plugins();
    }
}

static void gas_task(void *arg)
{
    uint32_t gen = (uint32_t)(uintptr_t)arg;
    int pin = s_gas_pin;
    s_gas_alive = true;
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << pin,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&io);
    int low_ms = 0, high_ms = 0;
    bool armed = false;
    if (s_gas_keep != GK_NONE) {                     /* 일부러 한 재시작: 직전 상태를 이어받는다 */
        armed = s_gas_keep == GK_NEXT_NEW;
        bool closed = gpio_get_level(pin) == 0;
        ESP_LOGI(TAG, "가스: 재시작 전 상태 이어받음 — 다음 닫힘은 %s, 지금 스위치 %s", armed ? "새 펄스" : "이미 센 것",
                 closed ? "닫힘" : "열림");
        hub_bbox_note("gas: switch state kept over restart: next_new=%d closed_now=%d count=%lu", armed, closed,
                      (unsigned long)s_count);       /* 부팅 기록에도 남긴다(닫힘 + 새 펄스 = 재시작 틈에 온 펄스를 살린 경우) */
    }
    s_gas_keep = GK_NONE;
    int64_t next_gas = 0, next_save = 60LL * 1000000, next_watch = 0, next_bk = 0;
    for (;;) {
        if (gen != s_gas_gen) {                        /* 가스 설정이 바뀜 — 이 태스크만 종료 */
            s_gas_alive = false;
            vTaskDelete(NULL);
        }
        vTaskDelay(pdMS_TO_TICKS(GAS_POLL_MS));
        if (gpio_get_level(pin) == 0) {                /* 자석이 스위치 앞: 닫힘 */
            high_ms = 0;
            low_ms += GAS_POLL_MS;
            if (armed && low_ms >= GAS_LOW_MS) {
                armed = false;
                gas_pulse();
            }
            s_gas_next_new = armed;                    /* 닫혀 있고 아직 안 셌으면 새 펄스, 셌으면 아님 */
        } else {
            if (low_ms) {
                s_gas_closed_ms = (uint32_t)low_ms;
            }
            low_ms = 0;
            high_ms += GAS_POLL_MS;
            if (high_ms >= GAS_HIGH_MS) {
                armed = true;
            }
            s_gas_next_new = true;                     /* 열려 있다 — 다음에 닫히면 새 펄스 */
        }
        /* 보고: 펄스가 오면 곧바로(최소 5초 간격), 아니면 1분마다. 센 적·보정한 적 없으면 안 보냄 */
        int64_t t = esp_timer_get_time();
        if (t >= next_watch) {
            next_watch = t + GAS_WATCH_S * 1000000LL;
            gas_watch();
        }
        if ((s_count || s_base_l != UNSET) && (t >= next_gas || (s_gas_dirty && t >= next_gas - 55LL * 1000000))) {
            s_gas_dirty = false;
            next_gas = t + 60LL * 1000000;
            send_gas();
        }
        if (s_count_unsaved && t >= next_save) {       /* 모아서 저장(최대 60초에 한 번) */
            next_save = t + 60LL * 1000000;
            s_count_unsaved = 0;
            gas_save(false);
            bp_save();
        }
        if (s_bk_dirty && t >= next_bk) {              /* 10분 칸이 넘어갔으면 사용량 칸도 저장 */
            uint32_t now;
            next_bk = t + 30LL * 1000000;
            if (wall_now(&now) && now / BK_S != s_bk_saved_idx) {
                bk_save();
            }
        }
    }
}

static void send_gas(void)
{
    gas_view_t v = gas_view();
    /* 여섯째 = 1펄스 양(L). 옛 드라이버는 앞의 다섯만 읽는다. 일곱째·여덟째 = 이번 청구 기간의 사용량(L)과 예상
     * 청구액(원) — 허브가 아직 모르면(시계 전) 붙이지 않는다 */
    uint32_t p[8] = { v.count, v.reading_l, v.hour_l, v.day_l, v.flow_lph, GAS_STEP_L };
    int src = 0;          /* 계량기로 센 기간만 — 보일러 누계로 세고 있으면 계량기 카드의 '이번달'은 드라이버가 스스로 센다 */
    bool period = hub_tariff_period(&p[6], &p[7], &src) && src == 1;
    if (s_gas_fault) {
        send_plugins();       /* 고장 중엔 값보다 먼저 다시 알린다(드라이버가 재시작해 잊었어도 온라인으로 되돌리지 않게) */
    }
    hub_uplink_send(HUB_RK_CMD_GAS, (uint8_t *)p, period ? sizeof(p) : 6 * sizeof(uint32_t));   /* 리틀엔디언 u32 x6 또는 x8 */
}

/* ---------------------------------------------------------------- 온습도 */

static uint8_t crc8(const uint8_t *d, int n)
{
    uint8_t c = 0xff;
    for (int i = 0; i < n; i++) {
        c ^= d[i];
        for (int b = 0; b < 8; b++) {
            c = c & 0x80 ? (c << 1) ^ 0x31 : c << 1;
        }
    }
    return c;
}

/* 센서 종류(관리 화면의 목록 순서 = 저장되는 숫자. 순서를 바꾸면 안 된다) */
enum { RS_SHT31, RS_BME280, RS_MPL3115A2, RS_N };
static const char *const RS_NAME[RS_N] = { "SHT31", "BME280", "MPL3115A2" };
#define NO_HUM INT16_MIN                /* 습도가 없는 센서: 보고의 습도 자리에 이 값(드라이버가 습도를 건너뛴다) */

static int s_rtype;                     /* 온도를 읽는 센서(설정 type) */
static volatile int s_hsrc, s_psrc;   /* 습도 0 온도 센서와 같은 것 1 SHT31 2 BME280 3 안 씀 / 기압 0 안 씀 1 BME280 2 MPL3115A2 */
static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_dev[RS_N];   /* 센서마다 자기 주소의 장치(같은 버스에 나란히) */
static bool s_dev_ready[RS_N];          /* 칩 확인·보정값 읽기까지 끝났나(읽기가 실패하면 처음부터 다시) */
#define NO_P10  0                       /* 기압 없음(보고의 기압 자리, 1/10 hPa) */

/* I2C 버스를 열고 ty 센서의 장치를 붙인다(addrs 가운데 응답하는 주소에). 주소가 하나면 묻지 않고(읽을 때 실패로 드러난다) */
static bool i2c_open(int ty, const uint8_t *addrs, int n)
{
    i2c_master_bus_config_t bc = {
        .i2c_port = -1,
        .sda_io_num = s_sda,
        .scl_io_num = s_scl,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    if (!s_bus && i2c_new_master_bus(&bc, &s_bus) != ESP_OK) {      /* 실패하면 다음 차례에 다시 해 본다 */
        s_bus = NULL;
        return false;
    }
    if (s_dev[ty]) {
        return true;
    }
    uint8_t addr = addrs[0];
    if (n > 1) {
        int i = 0;
        while (i < n && i2c_master_probe(s_bus, addrs[i], 50) != ESP_OK) {
            i++;
        }
        if (i == n) {
            return false;
        }
        addr = addrs[i];
    }
    i2c_device_config_t dc = { .dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = addr, .scl_speed_hz = 100000 };
    if (i2c_master_bus_add_device(s_bus, &dc, &s_dev[ty]) != ESP_OK) {
        s_dev[ty] = NULL;
        return false;
    }
    s_dev_ready[ty] = false;
    return true;
}

static void dev_drop(int ty)
{
    if (s_dev[ty]) {
        i2c_master_bus_rm_device(s_dev[ty]);
        s_dev[ty] = NULL;
    }
    s_dev_ready[ty] = false;
}

static bool reg_rd(int ty, uint8_t reg, uint8_t *d, int n) { return i2c_master_transmit_receive(s_dev[ty], &reg, 1, d, n, 100) == ESP_OK; }
static bool reg_wr(int ty, uint8_t reg, uint8_t v)
{
    const uint8_t b[2] = { reg, v };
    return i2c_master_transmit(s_dev[ty], b, 2, 100) == ESP_OK;
}

/* 센서 하나를 한 번 읽은 값. 없는 것은 has_* = false */
typedef struct {
    float t, h, p;                      /* °C · % · Pa */
    bool has_h, has_p;
} rs_val_t;

/* ---- SHT31 ---- */
static bool sht_read(rs_val_t *v)
{
    static const uint8_t ADDR[] = { SHT_ADDR };
    const uint8_t cmd[2] = { 0x24, 0x00 };              /* 한 번 재기, 높은 정밀도, 클럭 늘이기 없음 */
    uint8_t d[6];
    if (!i2c_open(RS_SHT31, ADDR, 1) || i2c_master_transmit(s_dev[RS_SHT31], cmd, 2, 100) != ESP_OK) {
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(20));
    if (i2c_master_receive(s_dev[RS_SHT31], d, 6, 100) != ESP_OK || crc8(d, 2) != d[2] || crc8(d + 3, 2) != d[5]) {
        return false;
    }
    v->t = -45 + 175 * ((d[0] << 8) | d[1]) / 65535.0f;
    v->h = 100 * ((d[3] << 8) | d[4]) / 65535.0f;
    v->has_h = true;
    return true;
}

/* ---- BME280 (같은 자리의 BMP280 은 습도가 없다 — 온도·기압만) ---- */
static bme_cal_t s_bme;

static bool bme_read(rs_val_t *v)
{
    static const uint8_t ADDR[] = { 0x76, 0x77 };
    const int B = RS_BME280;
    if (!i2c_open(B, ADDR, 2)) {
        return false;
    }
    if (!s_dev_ready[B]) {
        uint8_t id = 0, c[24], h1 = 0, hb[7] = { 0 };
        if (!reg_rd(B, 0xD0, &id, 1) || (id != 0x60 && id != 0x58 && id != 0x57 && id != 0x56) || !reg_rd(B, 0x88, c, 24)) {
            return false;                           /* 0x60 = BME280, 0x56~0x58 = BMP280 */
        }
        s_bme.hum = id == 0x60;
        if (s_bme.hum && (!reg_rd(B, 0xA1, &h1, 1) || !reg_rd(B, 0xE1, hb, 7))) {
            return false;
        }
        bme280_unpack(&s_bme, c, h1, hb);
        s_dev_ready[B] = true;
    }
    uint8_t d[8] = { 0 };
    bool ok = (!s_bme.hum || reg_wr(B, 0xF2, 0x01)) && reg_wr(B, 0xF4, 0x25);    /* 습도·온도·기압 1회씩, 한 번 재고 잠들기 */
    if (ok) {
        vTaskDelay(pdMS_TO_TICKS(20));
        ok = reg_rd(B, 0xF7, d, s_bme.hum ? 8 : 6);
    }
    int32_t adc_t = ((int32_t)d[3] << 12) | (d[4] << 4) | (d[5] >> 4);
    int32_t adc_p = ((int32_t)d[0] << 12) | (d[1] << 4) | (d[2] >> 4);
    if (!ok || adc_t == 0x80000) {                  /* 0x80000 = 재지 않음 */
        s_dev_ready[B] = false;
        return false;
    }
    float h = 0;
    bme280_comp(&s_bme, adc_t, adc_p, (d[6] << 8) | d[7], &v->t, &v->p, &h);
    v->has_p = !isnan(v->p) && v->p > 30000 && v->p < 110000;
    v->has_h = s_bme.hum;
    v->h = h;
    return true;
}

/* ---- MPL3115A2 (기압·온도 센서 — 습도 없음) ---- */
static bool mpl_read(rs_val_t *v)
{
    static const uint8_t ADDR[] = { 0x60 };
    const int M = RS_MPL3115A2;
    if (!i2c_open(M, ADDR, 1)) {
        return false;
    }
    if (!s_dev_ready[M]) {
        uint8_t id = 0;
        if (!reg_rd(M, 0x0C, &id, 1) || id != 0xC4 || !reg_wr(M, 0x13, 0x07)) {   /* 칩 확인, 측정 완료 표시 켜기 */
            return false;
        }
        s_dev_ready[M] = true;
    }
    uint8_t ctl = 0x02, d[5];
    bool ok = reg_wr(M, 0x26, 0x18) && reg_wr(M, 0x26, 0x1A);              /* 기압계 모드, 8회 평균(약 34ms), 한 번 재기 */
    for (int i = 0; ok && i < 30 && (ctl & 0x02); i++) {                    /* 다 재면 칩이 '재기' 비트를 내린다 */
        vTaskDelay(pdMS_TO_TICKS(10));
        ok = reg_rd(M, 0x26, &ctl, 1);
    }
    if (!ok || (ctl & 0x02) || !reg_rd(M, 0x01, d, 5)) {                    /* 기압 3바이트 + 온도 2바이트 */
        s_dev_ready[M] = false;
        return false;
    }
    v->t = mpl3115_temp(d[3], d[4]);
    v->p = mpl3115_pressure(d[0], d[1], d[2]);
    v->has_p = v->p > 30000 && v->p < 110000;
    return true;
}

/* 선에 물려 응답하는 센서 찾기(주소만 불러 본다). 여러 개를 나란히 꽂았을 때 무엇이 붙어 있는지 관리 화면에 보여 주고,
 * 고르는 칸에 '선에 없음' 을 붙인다. 0x76/0x77 은 BMP280 일 수도 있다. */
static volatile uint8_t s_found;        /* 비트 = RS_* */
static SemaphoreHandle_t s_room_mx;     /* 버스를 쓰는 동안: 온습도 태스크의 읽기 ↔ 시험(hub_sensors_room_test) */

static void room_scan(void)
{
    if (!s_bus) {
        return;
    }
    uint8_t m = 0;
    if (i2c_master_probe(s_bus, SHT_ADDR, 20) == ESP_OK) {
        m |= 1 << RS_SHT31;
    }
    if (i2c_master_probe(s_bus, 0x76, 20) == ESP_OK || i2c_master_probe(s_bus, 0x77, 20) == ESP_OK) {
        m |= 1 << RS_BME280;
    }
    if (i2c_master_probe(s_bus, 0x60, 20) == ESP_OK) {
        m |= 1 << RS_MPL3115A2;
    }
    s_found = m;
}

static void found_text(char *o, size_t cap)
{
    uint8_t m = s_found;
    o[0] = 0;
    for (int i = 0; i < RS_N; i++) {
        if (m & (1 << i)) {
            strlcat(o, o[0] ? ", " : "", cap);
            strlcat(o, RS_NAME[i], cap);
        }
    }
    if (!o[0]) {
        strlcpy(o, "없음", cap);
    }
}

/* 센서 하나 읽기(종류별) */
static bool rs_read(int ty, rs_val_t *v)
{
    memset(v, 0, sizeof(*v));
    switch (ty) {
    case RS_BME280:
        return bme_read(v);
    case RS_MPL3115A2:
        return mpl_read(v);
    default:
        return sht_read(v);
    }
}

/* 설정의 고르기 값 → 센서(RS_*), 없으면 -1 */
static int hum_sensor(int hsrc) { return hsrc == 1 ? RS_SHT31 : hsrc == 2 ? RS_BME280 : -1; }
static int baro_sensor(int src) { return src == 1 ? RS_BME280 : src == 2 ? RS_MPL3115A2 : -1; }

/* 옛 온습도 태스크가 끝난 뒤에만 부른다: I2C 버스 정리 */
static void room_close(void)
{
    for (int i = 0; i < RS_N; i++) {
        dev_drop(i);
    }
    if (s_bus) {
        i2c_del_master_bus(s_bus);
        s_bus = NULL;
    }
}

/* ---------------------------------------------------------------- 보내기 */

/* 마지막 값 보내기: [온도 s16 1/100 °C][습도 s16 1/100 %, NO_HUM 없음][기압 u16 1/10 hPa, 0 없음].
 * 옛 드라이버는 앞의 4바이트만 읽는다 */
static void room_send(void)
{
    int16_t p[3] = { s_room_t100, s_room_h100, (int16_t)s_room_p10 };
    hub_uplink_send(HUB_RK_CMD_ROOM, (uint8_t *)p, sizeof(p));
}

/* 한 번 재기: 온도 센서 + 습도·기압에 고른 센서(겹치면 한 번만 읽는다). 온도를 못 읽으면 false */
static bool room_measure(void)
{
    rs_val_t v[RS_N];
    bool tried[RS_N] = { false }, ok[RS_N] = { false };
    int hs = s_hsrc == 0 ? s_rtype : hum_sensor(s_hsrc), ps = baro_sensor(s_psrc);
    const int want[3] = { s_rtype, hs, ps };
    static uint8_t s_bad2;                              /* 습도·기압 센서가 실패 중(같은 말을 되풀이하지 않게) */
    for (int k = 0; k < 3; k++) {
        int ty = want[k];
        if (ty >= 0 && !tried[ty]) {
            tried[ty] = true;
            ok[ty] = rs_read(ty, &v[ty]) || (k && rs_read(ty, &v[ty]));   /* 온도 말고 다른 센서는 한 번 더 해 본다 */
        }
    }
    room_scan();
    if (!ok[s_rtype]) {
        return false;
    }
    float hum = NAN, pa = NAN;
    if (hs >= 0 && ok[hs] && v[hs].has_h) hum = v[hs].h;
    if (ps >= 0 && ok[ps] && v[ps].has_p) pa = v[ps].p;
    uint8_t bad = 0;
    for (int k = 1; k < 3; k++) {
        if (want[k] >= 0 && want[k] != s_rtype && !ok[want[k]]) bad |= 1 << want[k];
    }
    if (bad && bad != s_bad2) {
        ESP_LOGW(TAG, "습도·기압용으로 고른 센서가 응답하지 않음(비트 %02x) — 그 값만 빼고 보냅니다", bad);
    }
    s_bad2 = bad;
    s_room_t100 = (int16_t)lroundf(v[s_rtype].t * 100);
    s_room_h100 = isnan(hum) ? NO_HUM : (int16_t)lroundf(hum * 100);
    s_room_p10 = isnan(pa) ? NO_P10 : (uint16_t)lroundf(pa / 10.0f);
    return true;
}

/* 온습도계 전용 태스크: 센서 초기화(자기 I2C 버스)·읽기·보고. 가스와 독립. */
static void room_task(void *arg)
{
    uint32_t gen = (uint32_t)(uintptr_t)arg;
    s_room_alive = true;
    bool sht_seen = false;
    int64_t next_sht = 0;
    s_room_dirty = false;                              /* 곧 새로 읽어 보낸다 — 옛 값을 다시 보낼 일 없음 */
    for (;;) {
        if (gen != s_room_gen) {                       /* 온습도 설정이 바뀜 — 이 태스크만 종료 */
            s_room_alive = false;
            vTaskDelete(NULL);
        }
        int64_t t = esp_timer_get_time();
        if (s_room_dirty) {                            /* 플랫폼이 새로 붙었거나 새로고침을 청함: 다음 읽기를 기다리지 않고 */
            s_room_dirty = false;                      /* 마지막 값을 바로 다시 보낸다(안 그러면 기기가 읽기 간격만큼 늦게 뜬다) */
            if (sht_seen && !s_room_fault && t < next_sht) {
                room_send();
            }
        }
        if (t >= next_sht) {
            const char *name = RS_NAME[s_rtype];
            xSemaphoreTake(s_room_mx, portMAX_DELAY);
            bool got = room_measure();
            xSemaphoreGive(s_room_mx);
            if (got) {
                next_sht = t + (int64_t)s_every_s * 1000000;   /* 간격은 매번 다시 읽음(재시작 불필요) */
                if (!sht_seen || s_room_fault) {
                    ESP_LOGI(TAG, "%s %s: %.1f°C", name, s_room_fault ? "다시 응답" : "찾음", s_room_t100 / 100.0f);
                }
                sht_seen = true;
                s_room_fails = 0;
                if (s_room_fault) {                    /* 값 보고보다 먼저 '정상' 을 알린다 */
                    s_room_fault = false;
                    send_plugins();
                }
                s_room_at_us = esp_timer_get_time();
                room_send();
            } else {
                int retry = s_room_fault ? ROOM_RETRY_BAD_S : ROOM_RETRY_S;
                if (retry > s_every_s) {
                    retry = s_every_s;
                }
                next_sht = t + (int64_t)retry * 1000000;
                if (s_room_fails < ROOM_FAIL_N && ++s_room_fails == ROOM_FAIL_N) {
                    s_room_fault = true;
                    ESP_LOGW(TAG, "%s 이(가) %d번 연속 응답하지 않음 — 오프라인으로 알림(센서 종류, 배선 3V3·GND·SDA %d·SCL %d 확인)",
                             name, ROOM_FAIL_N, s_sda, s_scl);
                    send_plugins();
                } else if (sht_seen && s_room_fails == 1) {
                    ESP_LOGW(TAG, "%s 읽기 실패 — %d초 뒤 다시", name, retry);
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

/* 허브 수준(센서 아님): 켜진 플러그인 목록 + 노출 설정을 플랫폼에 알린다. 센서 재적용과 무관하게 계속 돈다. */
static void announce_task(void *arg)
{
    int64_t next = 10LL * 1000000;
    for (;;) {
        int64_t t = esp_timer_get_time();
        if (t >= next || s_plug_dirty) {
            s_plug_dirty = false;
            next = t + 300LL * 1000000;
            send_plugins();
            hub_expose_send_all();
            hub_proxy_send_mode();
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

bool hub_sensors_room(float *t, float *h, int *age_s)
{
    if (!s_room_at_us || !hub_plugin_enabled("room")) {
        return false;
    }
    *t = s_room_t100 / 100.0f;
    *h = s_room_h100 == NO_HUM ? NAN : s_room_h100 / 100.0f;     /* 습도가 없는 센서면 NAN */
    *age_s = (int)((esp_timer_get_time() - s_room_at_us) / 1000000);
    return true;
}

bool hub_sensors_room_pressure(float *p_hpa)
{
    if (!s_room_at_us || !hub_plugin_enabled("room") || s_room_p10 == NO_P10) {
        return false;
    }
    *p_hpa = s_room_p10 / 10.0f;
    return true;
}

bool hub_sensors_gas(gas_view_t *v, uint32_t *step_l)
{
    if (!s_lock || !hub_plugin_enabled("gas")) {
        return false;
    }
    *v = gas_view();
    *step_l = s_step_l;
    return true;
}

/* 서버 API(/api/v1/state)용: 온습도계 설정과 지금 상태를 JSON 한 덩이로. 값마다 읽는 센서(없으면 null) */
static void src_json(char *o, size_t cap, int ty)
{
    if (ty < 0) strlcpy(o, "null", cap);
    else snprintf(o, cap, "\"%s\"", RS_NAME[ty]);
}

void hub_sensors_room_info(char *out, size_t cap)
{
    char fnd[40], hs[16], ps[16];
    found_text(fnd, sizeof(fnd));
    bool on = hub_plugin_enabled("room"), pz = hub_plugin_paused("room");
    int rt = s_run_rtype >= 0 && s_run_rtype < RS_N ? s_run_rtype : 0;
    src_json(hs, sizeof(hs), s_hsrc == 0 ? rt : hum_sensor(s_hsrc));
    src_json(ps, sizeof(ps), baro_sensor(s_psrc));
    snprintf(out, cap, "{\"installed\":%s,\"paused\":%s,\"type\":\"%s\",\"humidity_src\":%s,\"pressure_src\":%s,"
             "\"fault\":%s,\"fails\":%d,\"found\":\"%s\"}",
             on ? "true" : "false", pz ? "true" : "false", RS_NAME[rt], hs, ps,
             s_room_fault ? "true" : "false", s_room_fails, s_run_room_on ? fnd : "");
}

/* 시험: 고른 종류와 상관없이 세 센서를 한 번씩 읽어 JSON 으로 돌려준다(GET /api/v1/roomtest).
 * 여러 개를 나란히 꽂았을 때 "전부 읽히나"를 종류를 바꿔 가며 기다리지 않고 한 번에 본다. 멈춤 중이어도 된다 —
 * 그때는 설정된 핀으로 버스를 잠깐 열었다 닫는다. 평소 읽기와 겹치지 않게 s_room_mx 로 막는다. */
void hub_sensors_room_test(char *out, size_t cap)
{
    if (!s_room_mx || xSemaphoreTake(s_room_mx, pdMS_TO_TICKS(5000)) != pdTRUE) {
        snprintf(out, cap, "{\"error\":\"busy\"}");
        return;
    }
    bool own_bus = !s_run_room_on;                  /* 태스크가 안 도는 중(멈춤·꺼짐) — 버스를 여기서 열고 닫는다 */
    int keep_type = s_rtype;                        /* 센서마다 자기 장치가 있어 바꿀 일은 없지만 그대로 둔다 */
    if (own_bus) {
        s_sda = hub_plugin_get("room", "sda");
        s_scl = hub_plugin_get("room", "scl");
    }
    int o = snprintf(out, cap, "{\"sda\":%d,\"scl\":%d,\"paused\":%s", s_sda, s_scl, hub_plugin_paused("room") ? "true" : "false");
    for (int i = 0; i < RS_N && o < (int)cap - 110; i++) {
        rs_val_t v;
        bool ok = rs_read(i, &v) || rs_read(i, &v);     /* 한 번은 다시 해 본다 */
        if (!ok) {
            o += snprintf(out + o, cap - (size_t)o, ",\"%s\":{\"ok\":false}", RS_NAME[i]);
            continue;
        }
        char h[12] = "null", p[16] = "null";
        if (v.has_h) snprintf(h, sizeof(h), "%.1f", v.h);
        if (v.has_p) snprintf(p, sizeof(p), "%.2f", v.p / 100.0f);
        o += snprintf(out + o, cap - (size_t)o, ",\"%s\":{\"ok\":true,\"temp\":%.2f,\"hum\":%s,\"pressure\":%s}", RS_NAME[i], v.t, h, p);
    }
    room_scan();
    char fnd[40];
    found_text(fnd, sizeof(fnd));
    snprintf(out + o, cap - (size_t)o, ",\"found\":\"%s\"}", fnd);
    s_rtype = keep_type;
    if (own_bus) {
        room_close();
        s_found = 0;
    }
    xSemaphoreGive(s_room_mx);
}

/* 관리 화면 카드의 상태 줄 */
static bool room_status(char *out, size_t cap)
{
    /* 두 줄: 선에 물려 응답하는 센서들 / 읽은 값과 그 센서. 둘째 줄의 ● 는 여기서 붙인다(첫 줄은 그리는 쪽이 붙임) */
    char fnd[40];
    const char *name = RS_NAME[s_rtype];
    found_text(fnd, sizeof(fnd));
    if (s_room_fault) {
        snprintf(out, cap, "연결된 센서: %s<br>● 온도 센서 %s — 응답하지 않습니다. 센서 종류와 배선(3V3·GND·SDA·SCL)을 확인하세요.",
                 fnd, name);
        return false;
    }
    if (!s_room_at_us) {
        snprintf(out, cap, "연결된 센서: 확인 중…<br>● 온도 센서: %s · 확인 중…", name);
        return true;
    }
    int age = (int)((esp_timer_get_time() - s_room_at_us) / 1000000);
    int o = snprintf(out, cap, "연결된 센서: %s<br>● 온도 %.1f°C (%s)", fnd, s_room_t100 / 100.0f, name);
    int hs = s_hsrc == 0 ? s_rtype : hum_sensor(s_hsrc), ps = baro_sensor(s_psrc);
    if (hs >= 0 && o < (int)cap) {
        if (s_room_h100 == NO_HUM) o += snprintf(out + o, cap - (size_t)o, " · 습도 없음 (%s)", RS_NAME[hs]);
        else o += snprintf(out + o, cap - (size_t)o, " · 습도 %.0f%% (%s)", s_room_h100 / 100.0f, RS_NAME[hs]);
    }
    if (ps >= 0 && o < (int)cap) {
        if (s_room_p10 == NO_P10) o += snprintf(out + o, cap - (size_t)o, " · 기압 없음 (%s)", RS_NAME[ps]);
        else o += snprintf(out + o, cap - (size_t)o, " · 기압 %.1f hPa (%s)", s_room_p10 / 10.0f, RS_NAME[ps]);
    }
    if (o < (int)cap) snprintf(out + o, cap - (size_t)o, " (%d초 전)", age);
    return true;
}

/* 설정 폼 안: 선에서 찾은 센서(비트) — room_wiring.js 가 고르는 칸에 '선에 없음' 을 붙인다 */
static void room_form(char *o, size_t cap)
{
    char t[64];
    snprintf(t, sizeof(t), "<input type=hidden name=_found value=%d>", s_run_room_on ? (int)s_found : -1);
    strlcat(o, t, cap);
}

static bool gas_status(char *out, size_t cap)
{
    uint32_t last = s_last_s, t = now_s();
    if (s_gas_fault) {
        bool closed = s_run_gas_pin >= 0 && gpio_get_level(s_run_gas_pin) == 0;
        snprintf(out, cap, "보일러가 %s %lu분 동안 펄스가 없습니다. 스위치 선과 자석 위치를 확인하세요.%s",
                 s_gas_burn_s ? "연소한" : "난방한", (unsigned long)((s_gas_burn_s ? s_gas_burn_s : s_gas_heat_s) / 60),
                 closed ? " 지금 스위치가 닫혀 있습니다(자석이 스위치 앞에 머물러 있거나 선이 붙어 있음)." : "");
        return false;
    }
    gas_view_t g = gas_view();
    if (!last) {
        snprintf(out, cap, "정상 · 유량 %.2f ㎥/h · 누적 %lu펄스 · 켜진 뒤 펄스 없음", g.flow_lph / 1000.0, (unsigned long)s_count);
    } else {
        snprintf(out, cap, "정상 · 유량 %.2f ㎥/h · 누적 %lu펄스 · 마지막 펄스 %lu분 전", g.flow_lph / 1000.0,
                 (unsigned long)s_count, (unsigned long)((t - last) / 60));
    }
    return true;
}

void hub_sensors_print(void)
{
    printf("sensor room on=%d fault=%d fails=%d age=%llds\n", s_run_room_on, s_room_fault, s_room_fails,
           s_room_at_us ? (long long)((esp_timer_get_time() - s_room_at_us) / 1000000) : -1LL);
    printf("sensor gas on=%d fault=%d pin=%d level=%d pulses=%lu last=%lds burning=%d burn_s=%lu/%lu heating=%d heat_s=%lu/%lu\n",
           s_run_gas_on, s_gas_fault, s_run_gas_pin, s_run_gas_on && s_run_gas_pin >= 0 ? gpio_get_level(s_run_gas_pin) : -1,
           (unsigned long)s_count, s_last_s ? (long)(now_s() - s_last_s) : -1L, s_burning_now, (unsigned long)s_gas_burn_s,
           (unsigned long)gas_burn_limit_s(), s_heating_now, (unsigned long)s_gas_heat_s, (unsigned long)gas_fault_limit_s());
}

void hub_sensors_refresh(void)
{
    s_gas_dirty = true;
    s_plug_dirty = true;
    s_room_dirty = true;
    hub_water_refresh();
    hub_freeze_resend();
}

/* 가스 플러그인의 '즉시 동작'(관리 화면): 지금 계량기 숫자에 맞춘다 */
/* 계량기 숫자 맞추기. 허브가 알던 지침과 새 숫자의 차이를 어떻게 볼지는 사람이 고른다:
 *   apply = false  숫자만 바로잡는다 — 펄스 수는 그대로라 이번 달 사용량·요금이 변하지 않는다(처음 맞출 때는 늘 이쪽)
 *   apply = true   차이를 허브가 놓친 사용량으로 본다 — 그만큼 펄스를 더해 이번 달 사용량·요금에 들어간다.
 *                  24시간·1시간 사용량과 유량에는 넣지 않는다(언제 쓴 것인지 모른다). 새 숫자가 더 작으면 넣을 것이 없다.
 * delta_l = 새 숫자 − 알던 지침(L, 처음이면 0), added = 더한 펄스 수 */
static bool gas_set_reading(double m3, bool apply, int64_t *delta_l, uint32_t *added)
{
    if (!isfinite(m3) || m3 <= 0 || m3 > 4000000) {
        return false;
    }
    uint32_t new_l = (uint32_t)(m3 * 1000 + 0.5);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool had = s_base_l != UNSET;
    uint32_t cur_l = had ? s_base_l + (s_count - s_base_count) * GAS_STEP_L : 0;
    *delta_l = had ? (int64_t)new_l - (int64_t)cur_l : 0;
    *added = 0;
    if (apply && had && new_l > cur_l) {
        *added = (new_l - cur_l + GAS_STEP_L / 2) / GAS_STEP_L;
        s_count += *added;
    }
    s_base_l = new_l;
    s_base_count = s_count;
    s_count_unsaved = 0;
    xSemaphoreGive(s_lock);
    gas_save(true);                                 /* 누적 펄스와 보정값을 같이 */
    s_gas_dirty = true;
    ESP_LOGI(TAG, "가스 계량기 보정: %.2f m³ (펄스 %lu, 차이 %lld L, 더한 펄스 %lu)", m3, (unsigned long)s_count,
             (long long)*delta_l, (unsigned long)*added);
    return true;
}

bool hub_sensors_set_reading(double m3)
{
    int64_t d;
    uint32_t n;
    return gas_set_reading(m3, false, &d, &n);
}

static void gas_buttons(void);

static bool gas_calibrate(const char *value, const char *opt, char *msg, size_t msglen)
{
    char v[32];
    strlcpy(v, value, sizeof(v));
    for (char *c = v; *c; c++) {
        if (*c == ',') *c = '.';
    }
    char *end;
    double m3 = strtod(v, &end);
    bool apply = opt && !strcmp(opt, "alt");
    int64_t delta_l = 0;
    uint32_t added = 0;
    if (end == v || *end || !isfinite(m3) || !gas_set_reading(m3, apply, &delta_l, &added)) {   /* "nan"·"inf" 도 거절 */
        snprintf(msg, msglen, "계량기 숫자를 확인해 주세요 (예: 1676.47)");
        return false;
    }
    gas_buttons();                                  /* 처음 맞춘 뒤부터는 '차이를 넣을지' 를 묻는다 */
    if (added) {
        snprintf(msg, msglen, "계량기 숫자를 %.2f ㎥ 로 맞췄습니다 — 차이 %+.2f ㎥ 를 이번 달 사용량·요금에 넣었습니다", m3,
                 delta_l / 1000.0);
    } else if (apply && delta_l < 0) {
        snprintf(msg, msglen, "계량기 숫자를 %.2f ㎥ 로 맞췄습니다 — 새 숫자가 더 작아서(%+.2f ㎥) 사용량에 넣을 것이 없습니다", m3,
                 delta_l / 1000.0);
    } else if (delta_l) {
        snprintf(msg, msglen, "계량기 숫자를 %.2f ㎥ 로 맞췄습니다 — 차이 %+.2f ㎥ 는 사용량·요금에 넣지 않았습니다", m3,
                 delta_l / 1000.0);
    } else {
        snprintf(msg, msglen, "계량기 숫자를 %.2f ㎥ 로 맞췄습니다", m3);
    }
    return true;
}

/* 카드 맨 위에 크게: 현재 계량기 지침 */
static void gas_headline(char *out, size_t cap)
{
    gas_view_t g = gas_view();
    if (g.reading_l == UNSET) {
        snprintf(out, cap, "<span style=\"font-size:18px;color:#f88\">아직 맞추지 않음</span>");
    } else {
        snprintf(out, cap, "%.2f <span style=\"font-size:16px;font-weight:400\">㎥</span>", g.reading_l / 1000.0);
    }
}

/* 맞추기 칸 위의 안내 줄: 두 버튼의 뜻 */
static void gas_note(char *out, size_t cap)
{
    gas_view_t g = gas_view();
    if (g.reading_l == UNSET) {
        snprintf(out, cap, "아직 맞춘 적이 없습니다. 계량기에 보이는 숫자를 넣으세요(빨간 칸은 소수점 아래).");
    } else {
        snprintf(out, cap, "위의 지침이 실제 계량기와 다르면 계량기의 숫자를 넣으세요. "
                 "그 차이가 허브가 세지 못한 사용량이면 <b>넣음</b>을, 숫자만 바로잡는 것이면 <b>넣지 않음</b>을 누릅니다.");
    }
}

static void gas_buttons(void)
{
    bool had = s_base_l != UNSET;
    hub_plugin_action_buttons("gas", had ? "맞추기 — 차이를 사용량·요금에 넣지 않음" : NULL,
                              had ? "맞추기 — 차이를 사용량·요금에 넣음" : NULL, gas_note);
}

/* ---- 가스 센서: 자기 세대만 다룬다(온습도는 안 건드림) ---- */
static void gas_apply(void)
{
    bool want = hub_plugin_enabled("gas") && !hub_plugin_paused("gas");    /* 멈춤이면 태스크를 내리고 핀을 놓는다 */
    int pin = hub_plugin_get("gas", "pin");
    s_step_l = hub_plugin_get("gas", "step");       /* 펄스 양은 라이브로 읽히므로 재시작 불필요 */
    if (want == s_run_gas_on && (!want || pin == s_run_gas_pin)) {
        return;                                     /* 켜짐·핀 그대로면 가스 태스크는 안 건드림 */
    }
    s_gas_gen++;                                    /* 돌던 가스 태스크만 종료 */
    s_gas_fault = false;                            /* 켜짐·핀이 바뀌면 처음부터 다시 본다 */
    s_gas_heat_s = 0;
    for (int i = 0; i < 40 && s_gas_alive; i++) {
        vTaskDelay(pdMS_TO_TICKS(25));
    }
    gas_flush();                                    /* 내리기 전에 누적·사용량 칸을 플래시에(아직 s_run_gas_on 은 옛 값) */
    if (s_run_gas_on && s_run_gas_pin >= 0) {
        gpio_reset_pin(s_run_gas_pin);              /* 옛 핀 되돌림 */
    }
    s_gas_pin = pin;
    s_run_gas_on = want;
    s_run_gas_pin = pin;
    if (want) {
        ESP_LOGI(TAG, "가스 계량기: 핀 %d, 1펄스 %lu L, 누적 %lu", pin, (unsigned long)s_step_l, (unsigned long)s_count);
        hub_plugin_register_action("gas", "계량기 숫자 맞추기 (㎥)", "예: 1676.47", gas_calibrate);
        gas_buttons();
        hub_plugin_register_status("gas", gas_status);
        hub_plugin_register_headline("gas", "현재 계량기 지침", gas_headline);
        xTaskCreate(gas_task, "hub_gas", 4096, (void *)(uintptr_t)s_gas_gen, 6, NULL);
    } else {
        ESP_LOGI(TAG, "가스 계량기 %s", hub_plugin_paused("gas") ? "멈춤" : "꺼짐");
    }
}

/* ---- 온습도 센서: 자기 세대만 다룬다(가스는 안 건드림). 간격 변경은 라이브라 재시작 불필요 ---- */
static void room_apply(void)
{
    bool want = hub_plugin_enabled("room") && !hub_plugin_paused("room");  /* 멈춤이면 태스크를 내리고 버스·핀을 놓는다 */
    int sda = hub_plugin_get("room", "sda"), scl = hub_plugin_get("room", "scl"), type = hub_plugin_get("room", "type");
    if (type < 0 || type >= RS_N) {
        type = RS_SHT31;
    }
    s_every_s = hub_plugin_get("room", "every");
    s_hsrc = hub_plugin_get("room", "hsrc");         /* 습도·기압의 센서는 라이브로(다음 읽기부터) */
    s_psrc = hub_plugin_get("room", "psrc");
    if (want == s_run_room_on && (!want || (sda == s_run_sda && scl == s_run_scl && type == s_run_rtype))) {
        return;                                     /* 켜짐·종류·핀 그대로면 온습도 태스크는 안 건드림 */
    }
    s_room_gen++;
    for (int i = 0; i < 400 && s_room_alive; i++) {
        vTaskDelay(pdMS_TO_TICKS(25));              /* 최대 10초: room_task 는 1초 주기(센서 읽기가 길어도) */
    }
    if (s_room_alive) {                             /* 옛 태스크가 아직 버스를 쓰는 중 — 지우면 안 된다 */
        ESP_LOGE(TAG, "온습도계 태스크가 끝나지 않아 다시 적용 못 함(관리 화면에서 다시 저장)");
        return;
    }
    room_close();                                   /* 옛 room_task 가 끝난 뒤에만 정리 */
    s_sda = sda;                                    /* 태스크가 읽는 값은 옛 태스크가 끝난 뒤에 바꾼다 */
    s_scl = scl;
    s_rtype = type;
    s_run_room_on = want;
    s_run_sda = sda;
    s_run_scl = scl;
    s_run_rtype = type;
    s_room_fault = false;                           /* 켜짐·핀이 바뀌면 처음부터 다시 본다 */
    s_found = 0;
    s_room_fails = 0;
    s_room_at_us = 0;
    s_room_p10 = NO_P10;
    if (want) {
        hub_plugin_register_status("room", room_status);
        hub_plugin_register_form("room", room_form, NULL);
        ESP_LOGI(TAG, "온습도계 %s: SDA %d, SCL %d, %d초마다", RS_NAME[type], sda, scl, s_every_s);
        xTaskCreate(room_task, "hub_room", 4096, (void *)(uintptr_t)s_room_gen, 3, NULL);
    } else {
        ESP_LOGI(TAG, "온습도계 %s", hub_plugin_paused("room") ? "멈춤" : "꺼짐");
    }
}

/* 핀·켜짐이 바뀌었을 때(관리 화면): 허브를 재부팅하지 않고, 바뀐 센서만 다시 적용한다.
 * 다른 센서와 보일러·각방 클라우드 중계는 그대로 둔다. */
void hub_sensors_reload(void)
{
    static SemaphoreHandle_t mx;                    /* 다시 적용이 겹치지 않게(태스크·I2C 버스를 둘이 만들거나 지우지 않게) */
    if (!mx) {
        mx = xSemaphoreCreateMutex();
    }
    xSemaphoreTake(mx, portMAX_DELAY);
    gas_apply();
    room_apply();
    hub_water_reload();
    xSemaphoreGive(mx);
    s_plug_dirty = true;                            /* 새 플러그인 목록을 플랫폼에 다시 알림 */
}

void hub_sensors_start(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_room_mx = xSemaphoreCreateMutex();
    gas_load();
    gas_apply();
    room_apply();
    hub_water_start();
    xTaskCreate(announce_task, "hub_announce", 3072, NULL, 3, NULL);
}

void hub_sensors_gas_burn_json(char *out, size_t cap)
{
    int n = snprintf(out, cap, "{\"edges_s\":[");
    for (int i = 0; i < BP_N - 1 && n < (int)cap; i++) {
        n += snprintf(out + n, cap - n, "%s%u", i ? "," : "", BP_EDGE[i]);
    }
    for (int k = 0; k < 2 && n < (int)cap; k++) {
        n += snprintf(out + n, cap - n, "],\"%s\":[", k ? "with_hw" : "heat");
        for (int i = 0; i < BP_N && n < (int)cap; i++) {
            n += snprintf(out + n, cap - n, "%s%lu", i ? "," : "", (unsigned long)s_bp.hist[k][i]);
        }
    }
    if (n < (int)cap) {
        snprintf(out + n, cap - n, "],\"max_heat_s\":%lu,\"max_with_hw_s\":%lu,\"last_s\":%lu}",
                 (unsigned long)s_bp.max_s[0], (unsigned long)s_bp.max_s[1], (unsigned long)s_bp_last_s);
    }
}
