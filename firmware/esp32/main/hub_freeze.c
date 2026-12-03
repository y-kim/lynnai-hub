/*
 * hub_freeze.c -- 동파 방지(설명은 hub_freeze.h). 판단·명령 조합은 hub_freeze_calc.h(PC 시험).
 *
 * 저장(NVS "freeze"): en(켜기) · on(개입 °C) · set(보호 °C) · lat/lon(×1e4) · ex(제외 방 [mac3][a0]×n)
 *                     · rec(보호 중인 방과 원래 상태 [mac3][a0][stat][설정][예약 시간][다시 보낸 수]×n)
 *                     · wk(보호 때문에 깨운 보일러 [mac3][비트 1 전원 2 난방]) — 재부팅해도 되돌릴 수 있게.
 * 날씨: Open-Meteo(api.open-meteo.com, 키 없음, ISRG Root X1/X2 핀) — 위치가 있으면(꺼져 있어도) 15분마다(실패 5분 뒤).
 *       지금 기온과 1시간 뒤 기온(15분 단위 예보)을 받는다.
 *       좌표는 소수 첫째 자리(약 10 km)로만 보낸다. 가스 요금 조회와 같은 HTTPS 길(hub_https_get, 한 번에 하나).
 */
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include "hub_freeze.h"
#include "hub_freeze_calc.h"
#include "hub_events.h"
#include "hub_rinnai.h"
#include "hub_store.h"
#include "hub_tariff.h"
#include "hub_upstream.h"
#include "hub_uplink.h"

static const char *TAG = "HUB_FREEZE";
static const char *NS = "freeze";

extern const char weather_ca_pem_start[] asm("_binary_weather_ca_pem_start");
extern const char weather_ca_pem_end[]   asm("_binary_weather_ca_pem_end");

#define CHECK_S      30            /* 방 살피기 간격 */
#define WX_EVERY_S   900           /* 날씨 다시 받기 */
#define WX_RETRY_S   300           /* 실패 뒤 */
#define WX_STALE_S   3600          /* 이보다 묵으면 모르는 것으로(→ 영하로 친다) — '1시간 뒤'가 의미 없어지니 */
#define SETTLE_S     180           /* 명령 뒤 이만큼 지나서 상태를 판단(명령 확인·재전송이 끝날 시간) */
#define RESTORE_GAP_S 90           /* 마지막 되돌림 뒤 보일러를 원래대로 돌리기까지 */
#define MAX_TRIES    3             /* 명령이 안 먹으면 다시 보내는 횟수 */
#define HOLD_S       3600          /* 손을 뗀 방(누가 바꿈·명령이 안 먹음)은 이만큼 다시 개입하지 않는다(사용자와 싸우지 않게) */
#define MAX_REC      14
#define MAX_EX       16
#define MAX_DEVS     12
#define LL_NONE      INT32_MIN
#define WX_BUF       2048

typedef struct {
    uint8_t mac3[3], a0, st, target, resv, tries;
} rec_t;

typedef struct {
    uint8_t mac3[3], a0;
} ex_t;

static SemaphoreHandle_t s_mx;
static uint8_t s_en, s_on_c = 5, s_set_c = 10;
static int32_t s_lat = LL_NONE, s_lon = LL_NONE;
static ex_t s_ex[MAX_EX];
static int s_nex;
static rec_t s_rec[MAX_REC];
static int64_t s_rec_t[MAX_REC];          /* 마지막으로 명령을 보낸 때(부팅 후 초) — 저장 안 함, 재부팅 뒤엔 그때부터 */
static int s_nrec;
static uint8_t s_wk[4];                   /* [보일러 mac3][깨운 것 비트] */
static int64_t s_last_restore;
typedef struct {
    uint8_t mac3[3], a0;
    int64_t until;
} hold_t;
static hold_t s_hold[MAX_REC];            /* RAM 만(재부팅하면 풀림) */

static void hold_add(const uint8_t *mac3, int a0, int64_t until)
{
    int k = 0;
    for (int i = 1; i < MAX_REC; i++) {        /* 빈 칸이나 가장 먼저 끝나는 칸 */
        if (s_hold[i].until < s_hold[k].until) k = i;
    }
    memcpy(s_hold[k].mac3, mac3, 3);
    s_hold[k].a0 = (uint8_t)a0;
    s_hold[k].until = until;
}

static bool held(const uint8_t *mac3, int a0, int64_t now)
{
    for (int i = 0; i < MAX_REC; i++) {
        if (s_hold[i].until > now && s_hold[i].a0 == a0 && !memcmp(s_hold[i].mac3, mac3, 3)) return true;
    }
    return false;
}

static bool s_wx_ok;
static float s_wx_now, s_wx_1h;     /* 지금 · 1시간 뒤 */
static int64_t s_wx_up = -1, s_wx_next;
static char s_wx_err[48];
static volatile bool s_wx_want;
/* 시험(GET /api/v1/bootlog?freezetest=<조절기 MAC끝3 6자리>-<a0>-<개입 °C>, 0 = 끝; 재부팅하면 풀림, 저장 안 함):
 * 그 방 하나만, 영하로 치고, 개입 온도를 그 값으로 — 보호 → 되돌림을 실제 방에서 한 바퀴 돌려 보려고 */
static bool s_test;
static uint8_t s_t_mac3[3], s_t_a0, s_t_on_c;
static volatile bool s_dirty = true;
static uint32_t s_sent_sig;

static void lk(void) { xSemaphoreTake(s_mx, portMAX_DELAY); }
static void ulk(void) { xSemaphoreGive(s_mx); }
static int64_t up_s(void) { return esp_timer_get_time() / 1000000; }

static bool freezing_at(int64_t now)
{
    if (!s_wx_ok || s_wx_up < 0 || now - s_wx_up > WX_STALE_S) {
        return true;                       /* 모르면 영하로(동파를 놓치지 않게) */
    }
    return fz_outdoor_low(s_wx_now, s_wx_1h) <= 0.0f;
}

/* ---------------------------------------------------------------- 저장 */

static void save_recs(void)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    if (s_nrec) {
        hs_set_blob(h, "rec", s_rec, s_nrec * sizeof(rec_t));
    } else {
        hs_erase(h, "rec");
    }
    if (s_wk[3]) {
        hs_set_blob(h, "wk", s_wk, sizeof(s_wk));
    } else {
        hs_erase(h, "wk");
    }
    nvs_commit(h);
    nvs_close(h);
}

static esp_err_t save_cfg(void)
{
    nvs_handle_t h;
    esp_err_t e = nvs_open(NS, NVS_READWRITE, &h);
    if (e != ESP_OK) {
        return e;
    }
    e = hs_set_u8(h, "en", s_en);
    if (e == ESP_OK) e = hs_set_u8(h, "on", s_on_c);
    if (e == ESP_OK) e = hs_set_u8(h, "set", s_set_c);
    if (e == ESP_OK) e = hs_set_i32(h, "lat", s_lat);
    if (e == ESP_OK) e = hs_set_i32(h, "lon", s_lon);
    if (e == ESP_OK) e = s_nex ? hs_set_blob(h, "ex", s_ex, s_nex * sizeof(ex_t)) : (hs_erase(h, "ex"), ESP_OK);
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    return e;
}

static void load(void)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    uint8_t v;
    if (hs_get_u8(h, NS, "en", &v) == ESP_OK) s_en = v ? 1 : 0;
    if (hs_get_u8(h, NS, "on", &v) == ESP_OK && v >= 1 && v <= 15) s_on_c = v;
    if (hs_get_u8(h, NS, "set", &v) == ESP_OK && v >= 5 && v <= 25) s_set_c = v;
    int32_t i;
    if (hs_get_i32(h, NS, "lat", &i) == ESP_OK) s_lat = i;
    if (hs_get_i32(h, NS, "lon", &i) == ESP_OK) s_lon = i;
    size_t n = sizeof(s_ex);
    if (hs_get_blob(h, NS, "ex", s_ex, &n) == ESP_OK) s_nex = (int)(n / sizeof(ex_t));
    n = sizeof(s_rec);
    if (hs_get_blob(h, NS, "rec", s_rec, &n) == ESP_OK) s_nrec = (int)(n / sizeof(rec_t));
    n = sizeof(s_wk);
    if (hs_get_blob(h, NS, "wk", s_wk, &n) != ESP_OK || n != sizeof(s_wk)) memset(s_wk, 0, sizeof(s_wk));
    nvs_close(h);
    int64_t now = up_s();
    for (int k = 0; k < s_nrec; k++) {
        s_rec_t[k] = now;                 /* 재부팅 뒤: 지금부터 다시 지켜본다 */
    }
}

/* ---------------------------------------------------------------- 날씨 */

static void fetch_weather(int64_t now)
{
    if (s_lat == LL_NONE || s_lon == LL_NONE) {
        strlcpy(s_wx_err, "위치를 넣으세요", sizeof(s_wx_err));
        s_wx_next = now + WX_RETRY_S;
        return;
    }
    char url[256];
    snprintf(url, sizeof(url),
             "https://api.open-meteo.com/v1/forecast?latitude=%.1f&longitude=%.1f&current=temperature_2m"
             "&minutely_15=temperature_2m&forecast_minutely_15=5&timezone=UTC",
             s_lat / 1e4, s_lon / 1e4);
    char *buf = malloc(WX_BUF);
    if (!buf) {
        strlcpy(s_wx_err, "허브 메모리 부족", sizeof(s_wx_err));
        s_wx_next = now + WX_RETRY_S;
        return;
    }
    char err[40] = "";
    int n = hub_https_get(url, weather_ca_pem_start, (size_t)(weather_ca_pem_end - weather_ca_pem_start), buf, WX_BUF,
                          err, sizeof(err));
    float t = 0, lo = 0;
    bool ok = n > 0 && fz_parse_weather(buf, &t, &lo);
    free(buf);
    lk();
    if (ok) {
        bool was = freezing_at(now);
        s_wx_ok = true;
        s_wx_now = t;
        s_wx_1h = lo;
        s_wx_up = up_s();
        s_wx_err[0] = 0;
        s_wx_next = s_wx_up + WX_EVERY_S;
        if (was != freezing_at(s_wx_up)) {
            s_dirty = true;
        }
        ESP_LOGI(TAG, "바깥 %.1f°C, 1시간 뒤 %.1f°C", t, lo);
    } else {
        strlcpy(s_wx_err, n > 0 ? "날씨 응답을 읽지 못함" : (err[0] ? err : "날씨를 받지 못함"), sizeof(s_wx_err));
        s_wx_next = up_s() + WX_RETRY_S;
        ESP_LOGW(TAG, "날씨 실패: %s", s_wx_err);
    }
    s_dirty = true;
    ulk();
}

/* ---------------------------------------------------------------- 살피기 */

static bool excluded(const uint8_t *mac3, int a0)
{
    for (int i = 0; i < s_nex; i++) {
        if (!memcmp(s_ex[i].mac3, mac3, 3) && s_ex[i].a0 == a0) return true;
    }
    return false;
}

static int rec_find(const uint8_t *mac3, int a0)
{
    for (int i = 0; i < s_nrec; i++) {
        if (!memcmp(s_rec[i].mac3, mac3, 3) && s_rec[i].a0 == a0) return i;
    }
    return -1;
}

static void rec_drop(int i)
{
    memmove(&s_rec[i], &s_rec[i + 1], (s_nrec - i - 1) * sizeof(rec_t));
    memmove(&s_rec_t[i], &s_rec_t[i + 1], (s_nrec - i - 1) * sizeof(int64_t));
    s_nrec--;
}

static const hub_dev_t *dev_find(const hub_dev_t *d, int n, uint8_t kind, const uint8_t *mac3)
{
    for (int i = 0; i < n; i++) {
        if (d[i].kind == kind && !memcmp(d[i].mac3, mac3, 3)) return &d[i];
    }
    return NULL;
}

static int nib(const uint8_t *b, int i) { return i % 2 ? b[i / 2] & 0xf : b[i / 2] >> 4; }

static void ev(const uint8_t *mac3, int what, int a0, int cur)
{
    uint8_t m6[6] = { mac3[0], mac3[1], mac3[2], 0, 0, 0 };
    hub_event(EV_FREEZE, m6, what | (a0 << 8), cur);   /* what: 1 보호 시작 0 되돌림 2 누가 바꿈 3 다시 보냄 4 포기 5 방 없어짐 */
}

#define OUT_MAX 1024
static hub_dev_t s_devs[MAX_DEVS];       /* 태스크 하나만 쓴다(스택을 아끼려고 정적) */

static void cat_cmd(char *out, const char *one)
{
    if (!one[0]) return;
    size_t l = strlen(out);
    if (l + strlen(one) + 2 >= OUT_MAX) return;
    if (l) strlcat(out, "\n", OUT_MAX);   /* 방마다 한 줄 — 보낼 때 줄 단위로 */
    strlcat(out, one, OUT_MAX);
}

static void control(int64_t now)
{
    int n = hub_rinnai_snapshot(s_devs, MAX_DEVS);
    n += hub_upstream_snapshot(s_devs + n, MAX_DEVS - n);
    const hub_dev_t *boiler = NULL;
    int nb = 0;
    for (int i = 0; i < n; i++) {
        if (s_devs[i].kind == HUB_KIND_F06) {
            boiler = &s_devs[i];
            nb++;
        }
    }
    if (nb != 1) {
        boiler = NULL;                    /* 보일러가 둘 이상이면 어느 것을 깨울지 몰라 깨우지 않는다(방만) */
    }
    char *out = calloc(1, OUT_MAX);
    if (!out) {
        return;
    }
    char one[200], mac[8];
    bool changed = false;
    lk();
    bool en = s_en || s_test;
    bool frz = s_test || freezing_at(now);
    /* 1. 보호 중인 방 */
    for (int i = s_nrec - 1; i >= 0; i--) {
        rec_t *r = &s_rec[i];
        const hub_dev_t *d = dev_find(s_devs, n, HUB_KIND_F09, r->mac3);
        if (!d || !d->linked) {
            continue;                     /* 연결이 돌아오면 다시 본다 */
        }
        int sa = fz_stat_at(r->a0);
        if (sa + 4 >= d->n || !(d->blob[sa] & 0x01)) {
            ev(r->mac3, 5, r->a0, 0);
            rec_drop(i);
            changed = true;
            continue;
        }
        uint8_t st = d->blob[sa];
        int cur = d->blob[sa + 3], target = d->blob[sa + 4];
        snprintf(mac, sizeof(mac), "%02x%02x%02x", r->mac3[0], r->mac3[1], r->mac3[2]);
        fz_seen_t seen = fz_check(st, target, r->st, r->target, s_set_c);
        if (seen == FZ_KEEP && (cur >= s_set_c || !en)) {
            one[0] = 0;
            fz_restore_cmds(one, sizeof(one), mac, r->a0, r->st, r->target, r->resv, s_set_c);
            cat_cmd(out, one);
            ESP_LOGI(TAG, "되돌림 %s 방%d (%d°C)", mac, r->a0, cur);
            ev(r->mac3, 0, r->a0, cur);
            rec_drop(i);
            s_last_restore = now;
            changed = true;
        } else if (seen == FZ_KEEP || now - s_rec_t[i] < SETTLE_S) {
            /* 보호 중(조절기가 지킴) 또는 명령 뒤 기다리는 중 */
        } else if (seen == FZ_UNCHANGED && en && r->tries < MAX_TRIES) {
            one[0] = 0;
            fz_protect_cmds(one, sizeof(one), mac, r->a0, st, target, s_set_c);
            cat_cmd(out, one);
            r->tries++;
            s_rec_t[i] = now;
            ev(r->mac3, 3, r->a0, cur);
            changed = true;
        } else {
            if (seen == FZ_UNCHANGED && target != r->target && r->target >= 5 && r->target <= 40) {
                one[0] = 0;                       /* 설정만 보호 온도로 남았으면 그것만 원래대로 */
                fz_add(one, sizeof(one), "f09@%s a0=%d,d4=%02X", mac, r->a0, r->target);
                cat_cmd(out, one);
            }
            ev(r->mac3, seen == FZ_UNCHANGED ? 4 : 2, r->a0, cur);   /* 안 먹음(포기) / 누가 바꿈 → 손을 뗀다 */
            ESP_LOGI(TAG, "%s %s 방%d — 1시간 동안 다시 개입 안 함", seen == FZ_UNCHANGED ? "명령이 안 먹어 그만둠" : "사용자가 바꿈 — 손 뗌",
                     mac, r->a0);
            hold_add(r->mac3, r->a0, now + HOLD_S);
            rec_drop(i);
            changed = true;
        }
    }
    /* 2. 새로 보호할 방 */
    for (int i = 0; en && frz && i < n; i++) {
        const hub_dev_t *d = &s_devs[i];
        if (d->kind != HUB_KIND_F09 || !d->linked) {
            continue;
        }
        for (int a0 = 1; a0 <= 7 && s_nrec < MAX_REC; a0++) {
            int sa = fz_stat_at(a0);
            if (sa + 4 >= d->n || rec_find(d->mac3, a0) >= 0 || held(d->mac3, a0, now)) {
                continue;
            }
            uint8_t st = d->blob[sa];
            int cur = d->blob[sa + 3], target = d->blob[sa + 4];
            bool test_room = s_test && !memcmp(d->mac3, s_t_mac3, 3) && a0 == s_t_a0;
            if (s_test && !s_en && !test_room) {
                continue;                 /* 시험만 켜져 있으면 그 방 하나만 */
            }
            if (!fz_should_protect(st, cur, test_room ? s_t_on_c : s_on_c, frz, excluded(d->mac3, a0) && !test_room)) {
                continue;
            }
            one[0] = 0;
            if (boiler && boiler->linked && boiler->n >= 8) {
                char bm[8];
                snprintf(bm, sizeof(bm), "%02x%02x%02x", boiler->mac3[0], boiler->mac3[1], boiler->mac3[2]);
                bool power = nib(boiler->blob, 0) == 1, heat = nib(boiler->blob, 2) == 1;
                if (!power || !heat) {
                    memcpy(s_wk, boiler->mac3, 3);
                    s_wk[3] |= (!power ? 1 : 0) | (!heat ? 2 : 0);
                }
                if (!power) snprintf(one + strlen(one), sizeof(one) - strlen(one), "f06@%s 80=1;", bm);
                if (!heat) snprintf(one + strlen(one), sizeof(one) - strlen(one), "f06@%s b1=1;", bm);
            }
            snprintf(mac, sizeof(mac), "%02x%02x%02x", d->mac3[0], d->mac3[1], d->mac3[2]);
            char rest[160] = "";
            fz_protect_cmds(rest, sizeof(rest), mac, a0, st, target, s_set_c);
            strlcat(one, rest, sizeof(one));
            cat_cmd(out, one);
            rec_t *r = &s_rec[s_nrec];
            memcpy(r->mac3, d->mac3, 3);
            r->a0 = (uint8_t)a0;
            r->st = st;
            r->target = (uint8_t)target;
            r->resv = d->blob[sa + 1];
            r->tries = 0;
            s_rec_t[s_nrec++] = now;
            ESP_LOGW(TAG, "보호 시작 %s 방%d: %d°C ≤ %d°C (바깥 %.1f°C)", mac, a0, cur, s_on_c, s_wx_ok ? fz_outdoor_low(s_wx_now, s_wx_1h) : NAN);
            ev(d->mac3, 1, a0, cur);
            changed = true;
        }
    }
    /* 3. 보호 때문에 깨운 보일러: 보호가 다 끝나고 잠시 뒤, 켜진 방이 없으면 원래대로(꺼짐) */
    if (!s_nrec && s_wk[3] && now - s_last_restore >= RESTORE_GAP_S) {
        bool any_on = false;
        for (int i = 0; i < n; i++) {
            for (int a0 = 1; s_devs[i].kind == HUB_KIND_F09 && a0 <= 7; a0++) {
                int sa = fz_stat_at(a0);
                if (sa < s_devs[i].n && (s_devs[i].blob[sa] & 0x03) == 0x03) any_on = true;
            }
        }
        const hub_dev_t *b = dev_find(s_devs, n, HUB_KIND_F06, s_wk);
        if (!any_on && b && b->linked) {
            snprintf(mac, sizeof(mac), "%02x%02x%02x", s_wk[0], s_wk[1], s_wk[2]);
            one[0] = 0;
            if (s_wk[3] & 2) snprintf(one + strlen(one), sizeof(one) - strlen(one), "f06@%s b1=0;", mac);
            if (s_wk[3] & 1) snprintf(one + strlen(one), sizeof(one) - strlen(one), "f06@%s 80=0;", mac);
            size_t l = strlen(one);
            if (l && one[l - 1] == ';') one[l - 1] = 0;
            cat_cmd(out, one);
            ESP_LOGI(TAG, "보호로 깨웠던 보일러 %s 원래대로", mac);
        }
        if (any_on || (b && b->linked)) {
            memset(s_wk, 0, sizeof(s_wk));   /* 되돌렸거나, 켜진 방이 있으면 사용자 몫으로 넘긴다(보일러가 끊겨 있으면 기다림) */
            changed = true;
        }
    }
    if (changed) {
        save_recs();
        s_dirty = true;
    }
    ulk();
    /* 명령은 잠금 밖에서(방마다 한 줄) */
    for (char *p = out; *p;) {
        char *e = strchr(p, '\n');
        int len = e ? (int)(e - p) : (int)strlen(p);
        ESP_LOGI(TAG, "→ %.*s", len, p);
        hub_rinnai_command(p, len);
        p += len + (e ? 1 : 0);
    }
    free(out);
}

/* ---------------------------------------------------------------- 스마트홈 쪽(0x11) */

static int build_frame(uint8_t *p, int cap, int64_t now)
{
    int16_t wn = 0x7FFF, wm = 0x7FFF;
    if (s_wx_ok && s_wx_up >= 0 && now - s_wx_up <= WX_STALE_S) {
        wn = (int16_t)lroundf(s_wx_now * 100);
        wm = (int16_t)lroundf(s_wx_1h * 100);
    }
    int k = 0;
    p[k++] = (s_en ? 1 : 0) | (freezing_at(now) ? 2 : 0) | (wn != 0x7FFF ? 4 : 0);
    p[k++] = wn & 0xff; p[k++] = (uint8_t)(wn >> 8);
    p[k++] = wm & 0xff; p[k++] = (uint8_t)(wm >> 8);
    p[k++] = s_on_c;
    p[k++] = s_set_c;
    p[k++] = 0;                          /* 아래 방 수 */
    int cnt = 0;
    for (int i = 0; i < s_nrec && k + 5 <= cap; i++) {
        p[k++] = 9;
        memcpy(p + k, s_rec[i].mac3, 3);
        k += 3;
        p[k++] = s_rec[i].a0;
        cnt++;
    }
    p[7] = (uint8_t)cnt;
    return k;
}

static void send_frame(bool force)
{
    uint8_t p[8 + MAX_REC * 5];
    lk();
    int k = build_frame(p, sizeof(p), up_s());
    ulk();
    uint32_t sig = 2166136261u;
    for (int i = 0; i < k; i++) {
        sig = (sig ^ p[i]) * 16777619u;
    }
    if (force || sig != s_sent_sig) {
        s_sent_sig = sig;
        hub_uplink_send(HUB_RK_CMD_FREEZE, p, (uint16_t)k);
    }
}

void hub_freeze_resend(void) { s_dirty = true; s_sent_sig = 0; }

static void task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(20000));    /* 부팅 직후(기기 연결·OTA 확정)와 겹치지 않게 */
    int64_t last_send = 0;
    for (;;) {
        int64_t now = up_s();
        if ((s_lat != LL_NONE && now >= s_wx_next) || s_wx_want) {   /* 위치만 있으면 꺼져 있어도 받는다(드라이버·HA 저온 경고의 바깥 조건) */
            s_wx_want = false;
            fetch_weather(now);
        }
        if (s_en || s_test || s_nrec || s_wk[3]) {
            control(up_s());
        }
        now = up_s();
        if (s_dirty || now - last_send >= 300) {
            s_dirty = false;
            send_frame(now - last_send >= 300);
            last_send = now;
        }
        for (int i = 0; i < CHECK_S && !s_wx_want && !s_dirty; i++) {
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    }
}

void hub_freeze_test(const char *arg)
{
    unsigned m = 0;
    int a0 = 0, on = 0;
    lk();
    if (arg && sscanf(arg, "%6x-%d-%d", &m, &a0, &on) == 3 && a0 >= 1 && a0 <= 7 && on >= 1 && on <= 40) {
        s_test = true;
        s_t_mac3[0] = m >> 16; s_t_mac3[1] = (m >> 8) & 0xff; s_t_mac3[2] = m & 0xff;
        s_t_a0 = (uint8_t)a0;
        s_t_on_c = (uint8_t)on;
        ESP_LOGW(TAG, "시험: %06x 방%d, 개입 %d°C", m, a0, on);
    } else {
        s_test = false;
        ESP_LOGW(TAG, "시험 끝");
    }
    s_dirty = true;
    ulk();
}

/* 시험: 날씨 한 번 받아 보기(GET /api/v1/bootlog?freezewx=<위도>,<경도>) — 위치는 RAM 에만(저장 안 함) */
void hub_freeze_test_wx(const char *arg)
{
    double la, lo;
    if (arg && sscanf(arg, "%lf,%lf", &la, &lo) == 2 && la >= -90 && la <= 90 && lo >= -180 && lo <= 180) {
        lk();
        s_lat = (int32_t)lround(la * 1e4);
        s_lon = (int32_t)lround(lo * 1e4);
        ulk();
    }
    s_wx_want = true;
}

void hub_freeze_init(void)
{
    if (s_mx) {
        return;
    }
    s_mx = xSemaphoreCreateMutex();
    load();
    xTaskCreate(task, "hub_freeze", 6144, NULL, 3, NULL);
}

/* ---------------------------------------------------------------- 관리 화면 */

static void room_name(char *out, size_t cap, const uint8_t *mac3, int a0)
{
    char lbl[32];
    int l = hub_upstream_label_of(HUB_KIND_F09, mac3, lbl, sizeof(lbl));
    char base[12];
    if (a0 == 7) strlcpy(base, "거실", sizeof(base));
    else snprintf(base, sizeof(base), "방%d", a0);
    snprintf(out, cap, "%s%s%s", l > 0 ? lbl : "", l > 0 ? " " : "", base);
}

static void cat_f(char *o, size_t cap, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void cat_f(char *o, size_t cap, const char *fmt, ...)
{
    size_t l = strlen(o);
    if (l >= cap) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(o + l, cap - l, fmt, ap);
    va_end(ap);
}

static void ll_text(char *out, size_t cap, int32_t v)
{
    if (v == LL_NONE) out[0] = 0;
    else snprintf(out, cap, "%.4f", v / 1e4);
}

void hub_freeze_render(char *o, size_t cap)
{
    hub_dev_t *dv = malloc(sizeof(hub_dev_t) * MAX_DEVS);   /* 관리 화면은 httpd 태스크 — 살피기 태스크의 s_devs 와 따로 */
    int nn = 0;
    if (dv) {
        nn = hub_rinnai_snapshot(dv, MAX_DEVS);
        nn += hub_upstream_snapshot(dv + nn, MAX_DEVS - nn);
    }
    lk();
    int64_t now = up_s();
    strlcat(o, "<h2>동파 방지</h2><div class=card>", cap);
    strlcat(o, "<p class=muted>바깥이 영하일 때(지금이나 1시간 뒤 기온 ≤ 0°C — 날씨를 못 받으면 영하로 침) "
               "방 온도가 <b>개입 온도</b> 이하로 떨어지면 그 방(꺼짐·외출·예약·시간 난방)을 <b>보호 온도</b>로 난방합니다. "
               "보호 온도에 닿으면 원래 상태로 되돌리고, 그 사이 누가 방을 바꾸면 손을 뗍니다. 그냥 난방 중인 방은 "
               "건드리지 않습니다. 멀티 허브라면 중심 허브 한 곳에서만 켜세요. 위치만 넣어 두면 꺼 둬도 바깥 온도를 받아 "
               "스마트싱스·HA 의 저온 경고 바깥 조건에 씁니다.</p>", cap);
    /* 상태 */
    if (s_wx_ok && s_wx_up >= 0) {
        cat_f(o, cap, "<p>바깥 <b>%.1f°C</b> · 1시간 뒤 <b>%.1f°C</b> <span class=muted>(%lld분 전, Open-Meteo)</span>",
              s_wx_now, s_wx_1h, (long long)((now - s_wx_up) / 60));
    } else {
        strlcat(o, "<p>바깥 온도 <b>모름</b>", cap);
    }
    if (s_wx_err[0]) {
        strlcat(o, " <span class=warn>", cap);
        strlcat(o, s_wx_err, cap);
        strlcat(o, "</span>", cap);
    }
    cat_f(o, cap, " → %s</p>", !s_en ? "꺼짐" : freezing_at(now) ? "<b>영하 — 보호 가능</b>" : "영상 — 쉼");
    if (s_nrec) {
        strlcat(o, "<p>보호 중: ", cap);
        for (int i = 0; i < s_nrec; i++) {
            char nm[40];
            room_name(nm, sizeof(nm), s_rec[i].mac3, s_rec[i].a0);
            cat_f(o, cap, "%s<b>%s</b>", i ? ", " : "", nm);
        }
        strlcat(o, "</p>", cap);
    }
    /* 설정 */
    char la[16], lo[16];
    ll_text(la, sizeof(la), s_lat);
    ll_text(lo, sizeof(lo), s_lon);
    strlcat(o, "<form method=post action=/admin/freeze>", cap);
    cat_f(o, cap, "<label><input type=checkbox name=en value=1%s> 동파 방지 켜기</label>", s_en ? " checked" : "");
    cat_f(o, cap, "<label>개입 온도 (°C, 이 온도 이하면 보호)</label><input name=on type=number min=1 max=15 value=%u>", s_on_c);
    cat_f(o, cap, "<label>보호 온도 (°C, 이 온도로 난방)</label><input name=set type=number min=5 max=25 value=%u>", s_set_c);
    cat_f(o, cap, "<label>위치 (위도, 경도 — 날씨용, 소수 첫째 자리까지만 보냄)</label>"
                  "<input name=lat inputmode=decimal value=\"%s\" placeholder=\"예: 37.5\"> "
                  "<input name=lon inputmode=decimal value=\"%s\" placeholder=\"예: 127.0\"> "
                  "<button type=button class=lnk onclick=geoLoc()>이 기기(휴대폰·PC) 위치로 채우기</button>", la, lo);
    /* 제외할 방: 지금 아는 방 + 저장된 제외 */
    strlcat(o, "<label>제외할 방 (보호하지 않음)</label><div>", cap);
    bool any = false;
    for (int i = 0; i < nn; i++) {
        if (dv[i].kind != HUB_KIND_F09) continue;
        for (int a0 = 1; a0 <= 7; a0++) {
            int sa = fz_stat_at(a0);
            if (sa + 4 >= dv[i].n || !(dv[i].blob[sa] & 0x01)) continue;
            char nm[40];
            room_name(nm, sizeof(nm), dv[i].mac3, a0);
            cat_f(o, cap, "<label class=inl><input type=checkbox name=ex value=%02x%02x%02x-%d%s> %s (%d°C)</label> ",
                  dv[i].mac3[0], dv[i].mac3[1], dv[i].mac3[2], a0,
                  excluded(dv[i].mac3, a0) ? " checked" : "", nm, dv[i].blob[sa + 3]);
            any = true;
        }
    }
    if (!any) strlcat(o, "<span class=muted>아는 방이 없습니다</span>", cap);
    strlcat(o, "</div><button class=sv>저장</button></form></div>", cap);
    ulk();
    free(dv);
}

/* "a=1&ex=aabbcc-1&ex=ddeeff-7" 에서 key 값들을 차례로 */
static const char *next_val(const char *p, const char *key, char *v, size_t cap)
{
    size_t kl = strlen(key);
    while (p && *p) {
        if (!strncmp(p, key, kl) && p[kl] == '=') {
            const char *s = p + kl + 1, *e = strchr(s, '&');
            size_t l = e ? (size_t)(e - s) : strlen(s);
            if (l >= cap) l = cap - 1;
            memcpy(v, s, l);
            v[l] = 0;
            return e ? e + 1 : s + strlen(s);
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    return NULL;
}

static bool parse_ll(const char *s, double lim, int32_t *out)
{
    char t[24];
    size_t j = 0;
    for (size_t i = 0; s[i] && j + 1 < sizeof(t); i++) {    /* %2D(-)·%2E(.)·+ 정도만 풀면 된다 */
        if (s[i] == '%' && s[i + 1] && s[i + 2]) {
            char h[3] = { s[i + 1], s[i + 2], 0 };
            t[j++] = (char)strtol(h, NULL, 16);
            i += 2;
        } else if (s[i] != '+') {
            t[j++] = s[i] == ',' ? '.' : s[i];
        }
    }
    t[j] = 0;
    if (!t[0]) {
        *out = LL_NONE;
        return true;
    }
    char *e;
    double v = strtod(t, &e);
    if (*e || isnan(v) || v < -lim || v > lim) return false;
    *out = (int32_t)lround(v * 1e4);
    return true;
}

bool hub_freeze_apply(const char *form, char *msg, size_t msglen)
{
    char v[32];
    int on = next_val(form, "on", v, sizeof(v)) ? atoi(v) : -1;
    int set = next_val(form, "set", v, sizeof(v)) ? atoi(v) : -1;
    if (on < 1 || on > 15 || set < 5 || set > 25 || set < on + 2) {
        snprintf(msg, msglen, "개입 온도 1~15°C, 보호 온도 5~25°C(개입보다 2°C 이상 높게)");
        return false;
    }
    int32_t lat = LL_NONE, lon = LL_NONE;
    if ((next_val(form, "lat", v, sizeof(v)) && !parse_ll(v, 90, &lat)) ||
        (next_val(form, "lon", v, sizeof(v)) && !parse_ll(v, 180, &lon)) || ((lat == LL_NONE) != (lon == LL_NONE))) {
        snprintf(msg, msglen, "위치는 위도(−90~90)와 경도(−180~180)를 둘 다 숫자로");
        return false;
    }
    bool en = next_val(form, "en", v, sizeof(v)) && v[0] == '1';
    if (en && lat == LL_NONE) {
        snprintf(msg, msglen, "켜려면 위치(위도·경도)를 넣으세요 — 바깥이 영하인지 볼 때 씁니다");
        return false;
    }
    ex_t ex[MAX_EX];
    int nex = 0;
    for (const char *p = form; nex < MAX_EX && (p = next_val(p, "ex", v, sizeof(v)));) {
        unsigned m;
        int a0;
        if (sscanf(v, "%6x-%d", &m, &a0) == 2 && a0 >= 1 && a0 <= 7) {
            ex[nex].mac3[0] = m >> 16; ex[nex].mac3[1] = (m >> 8) & 0xff; ex[nex].mac3[2] = m & 0xff;
            ex[nex].a0 = (uint8_t)a0;
            nex++;
        }
    }
    lk();
    bool loc_changed = lat != s_lat || lon != s_lon;
    s_en = en;
    s_on_c = (uint8_t)on;
    s_set_c = (uint8_t)set;
    s_lat = lat;
    s_lon = lon;
    memcpy(s_ex, ex, sizeof(ex_t) * nex);
    s_nex = nex;
    esp_err_t e = save_cfg();
    if (loc_changed) {
        s_wx_ok = false;
        s_wx_up = -1;
    }
    ulk();
    if (e != ESP_OK) {
        snprintf(msg, msglen, "저장 실패(%s)", esp_err_to_name(e));
        return false;
    }
    if (lat != LL_NONE && (loc_changed || !s_wx_ok)) {
        s_wx_want = true;
    }
    s_dirty = true;
    snprintf(msg, msglen, en ? "동파 방지 켬 — 바깥 온도를 받아 옵니다" : "동파 방지 꺼짐%s%s", s_nrec ? " — 보호 중인 방은 되돌립니다" : "",
             lat != LL_NONE ? " (바깥 온도는 저온 경고용으로 계속 받음)" : "");
    return true;
}

/* ---------------------------------------------------------------- API */

void hub_freeze_json(char *o, size_t cap)
{
    o[0] = 0;
    lk();
    int64_t now = up_s();
    bool fresh = s_wx_ok && s_wx_up >= 0 && now - s_wx_up <= WX_STALE_S;
    char a[16] = "null", b[16] = "null", age[16] = "null";
    if (fresh) {
        snprintf(a, sizeof(a), "%.1f", s_wx_now);
        snprintf(b, sizeof(b), "%.1f", s_wx_1h);
    }
    if (s_wx_up >= 0) snprintf(age, sizeof(age), "%lld", (long long)(now - s_wx_up));
    cat_f(o, cap, "{\"test\":%s,", s_test ? "true" : "false");
    cat_f(o, cap, "\"enabled\":%s,\"freezing\":%s,\"outdoor\":%s,\"outdoor_1h\":%s,\"weather_age_s\":%s,\"weather_err\":\"%s\","
                  "\"on_c\":%u,\"set_c\":%u,\"located\":%s,\"excluded\":%d,\"protecting\":[",
          s_en ? "true" : "false", freezing_at(now) ? "true" : "false", a, b, age, s_wx_err, s_on_c, s_set_c,
          s_lat != LL_NONE ? "true" : "false", s_nex);
    for (int i = 0; i < s_nrec; i++) {
        cat_f(o, cap, "%s{\"mac\":\"%02x%02x%02x\",\"a0\":%u,\"orig_stat\":%u,\"orig_target\":%u,\"tries\":%u,\"since_s\":%lld}",
              i ? "," : "", s_rec[i].mac3[0], s_rec[i].mac3[1], s_rec[i].mac3[2], s_rec[i].a0, s_rec[i].st, s_rec[i].target,
              s_rec[i].tries, (long long)(now - s_rec_t[i]));
    }
    strlcat(o, "]}", cap);
    ulk();
}

void hub_freeze_metrics(char *o, size_t cap)
{
    o[0] = 0;
    lk();
    int64_t now = up_s();
    cat_f(o, cap, "# TYPE lynnai_freeze_enabled gauge\nlynnai_freeze_enabled %d\n"
                  "# TYPE lynnai_freeze_protecting gauge\nlynnai_freeze_protecting %d\n"
                  "# TYPE lynnai_freeze_freezing gauge\nlynnai_freeze_freezing %d\n",
          s_en, s_nrec, freezing_at(now) ? 1 : 0);
    if (s_wx_ok && s_wx_up >= 0 && now - s_wx_up <= WX_STALE_S) {
        cat_f(o, cap, "# TYPE lynnai_outdoor_celsius gauge\nlynnai_outdoor_celsius %.1f\n"
                      "# TYPE lynnai_outdoor_1h_celsius gauge\nlynnai_outdoor_1h_celsius %.1f\n", s_wx_now, s_wx_1h);
    }
    ulk();
}
