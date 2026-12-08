/*
 * hub_location.c -- 허브 위치(설명은 hub_location.h).
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "hub_location.h"
#include "hub_freeze.h"
#include "hub_store.h"

static const char *TAG = "HUB_LOC";
static const char *NS = "hubloc";

static int32_t s_lat = HUB_LL_NONE, s_lon = HUB_LL_NONE;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

static bool read_pair(const char *ns, int32_t *la, int32_t *lo)
{
    nvs_handle_t h;
    if (nvs_open(ns, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    int32_t a = HUB_LL_NONE, b = HUB_LL_NONE;
    hs_get_i32(h, ns, "lat", &a);
    hs_get_i32(h, ns, "lon", &b);
    nvs_close(h);
    if (a == HUB_LL_NONE || b == HUB_LL_NONE) {
        return false;
    }
    *la = a;
    *lo = b;
    return true;
}

static esp_err_t save(int32_t la, int32_t lo)
{
    nvs_handle_t h;
    esp_err_t e = nvs_open(NS, NVS_READWRITE, &h);
    if (e != ESP_OK) {
        return e;
    }
    if (la == HUB_LL_NONE) {
        hs_erase(h, "lat");
        hs_erase(h, "lon");
    } else {
        e = hs_set_i32(h, "lat", la);
        if (e == ESP_OK) e = hs_set_i32(h, "lon", lo);
    }
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    return e;
}

void hub_location_load(void)
{
    int32_t la, lo;
    if (read_pair(NS, &la, &lo)) {
        ESP_LOGI(TAG, "허브 위치 있음");
    } else if (read_pair("freeze", &la, &lo)) {           /* 예전 자리(동파 방지 설정)에서 옮겨 오기 */
        esp_err_t e = save(la, lo);
        ESP_LOGI(TAG, "동파 방지 설정의 위치를 허브 위치로 옮김%s", e == ESP_OK ? "" : "(저장 실패 — 이번 부팅에만)");
    } else {
        ESP_LOGI(TAG, "허브 위치 없음");
        return;
    }
    taskENTER_CRITICAL(&s_mux);
    s_lat = la;
    s_lon = lo;
    taskEXIT_CRITICAL(&s_mux);
}

bool hub_location_get(int32_t *lat, int32_t *lon)
{
    taskENTER_CRITICAL(&s_mux);
    int32_t a = s_lat, b = s_lon;
    taskEXIT_CRITICAL(&s_mux);
    if (a == HUB_LL_NONE || b == HUB_LL_NONE) {
        return false;
    }
    *lat = a;
    *lon = b;
    return true;
}

void hub_location_set_ram(int32_t lat, int32_t lon)
{
    taskENTER_CRITICAL(&s_mux);
    s_lat = lat;
    s_lon = lon;
    taskEXIT_CRITICAL(&s_mux);
    hub_freeze_location_changed();
}

/* ---------------------------------------------------------------- 관리 화면 */

static void ll_text(char *out, size_t cap, int32_t v)
{
    if (v == HUB_LL_NONE) out[0] = 0;
    else snprintf(out, cap, "%.4f", v / 1e4);
}

void hub_location_render(char *o, size_t cap)
{
    int32_t la = HUB_LL_NONE, lo = HUB_LL_NONE;
    hub_location_get(&la, &lo);
    char a[16], b[16];
    static char t[1024];                                  /* httpd 스택이 빠듯해 static(웹 처리는 한 번에 하나) */
    ll_text(a, sizeof(a), la);
    ll_text(b, sizeof(b), lo);
    snprintf(t, sizeof(t),
             "<h2>허브 위치</h2><div class=card><p class=muted>날씨를 받을 때 씁니다 — 동파 방지의 바깥 온도, 스마트싱스·HA 의 "
             "저온 경고 바깥 조건. 밖(Open-Meteo)으로는 소수 첫째 자리(약 10 km)까지만 "
             "보냅니다. 비우고 저장하면 지웁니다.</p><form method=post action=/admin/location>"
             "<label>위도, 경도</label>"
             "<input name=lat inputmode=decimal value=\"%s\" placeholder=\"예: 37.5\"> "
             "<input name=lon inputmode=decimal value=\"%s\" placeholder=\"예: 127.0\"> "
             "<button type=button class=lnk onclick=geoLoc()>이 기기(휴대폰·PC) 위치로 채우기</button>"
             "<button class=sv>저장</button></form></div>", a, b);
    strlcat(o, t, cap);
}

/* "a=1&lat=..." 에서 key 값 하나 */
static bool form_val(const char *p, const char *key, char *v, size_t cap)
{
    size_t kl = strlen(key);
    while (p && *p) {
        if (!strncmp(p, key, kl) && p[kl] == '=') {
            const char *s = p + kl + 1, *e = strchr(s, '&');
            size_t l = e ? (size_t)(e - s) : strlen(s);
            if (l >= cap) l = cap - 1;
            memcpy(v, s, l);
            v[l] = 0;
            return true;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    return false;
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
    if (!strncmp(t, "\xe2\x88\x92", 3)) {                  /* 유니코드 빼기(−) */
        t[0] = '-';
        memmove(t + 1, t + 3, strlen(t + 3) + 1);
    }
    if (!t[0]) {
        *out = HUB_LL_NONE;
        return true;
    }
    char *e;
    double v = strtod(t, &e);
    if (*e || isnan(v) || v < -lim || v > lim) return false;
    *out = (int32_t)lround(v * 1e4);
    return true;
}

bool hub_location_apply(const char *form, char *msg, size_t msglen)
{
    char v[32];
    int32_t lat = HUB_LL_NONE, lon = HUB_LL_NONE;
    if ((form_val(form, "lat", v, sizeof(v)) && !parse_ll(v, 90, &lat)) ||
        (form_val(form, "lon", v, sizeof(v)) && !parse_ll(v, 180, &lon)) || ((lat == HUB_LL_NONE) != (lon == HUB_LL_NONE))) {
        snprintf(msg, msglen, "위치는 위도(−90~90)와 경도(−180~180)를 둘 다 숫자로");
        return false;
    }
    int32_t ola = HUB_LL_NONE, olo = HUB_LL_NONE;
    hub_location_get(&ola, &olo);
    esp_err_t e = save(lat, lon);
    if (e != ESP_OK) {
        snprintf(msg, msglen, "저장 실패(%s)", esp_err_to_name(e));
        return false;
    }
    taskENTER_CRITICAL(&s_mux);
    s_lat = lat;
    s_lon = lon;
    taskEXIT_CRITICAL(&s_mux);
    if (lat != ola || lon != olo) {
        hub_freeze_location_changed();                      /* 날씨를 새 위치로 다시 */
    }
    ESP_LOGI(TAG, "허브 위치 %s", lat == HUB_LL_NONE ? "지움" : "저장");
    snprintf(msg, msglen, lat == HUB_LL_NONE ? "허브 위치를 지웠습니다 — 날씨를 받지 않습니다" : "허브 위치 저장 — 날씨를 받아 옵니다");
    return true;
}
