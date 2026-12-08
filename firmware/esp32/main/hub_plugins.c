/*
 * hub_plugins.c -- 플러그인 표 + 설정 저장 + 관리 화면 조각. 설명은 hub_plugins.h.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include "esp_log.h"
#include "esp_http_server.h"
#include "nvs.h"
#include "hub_store.h"

#include "hub_plugins.h"

static const char *TAG = "HUB_PLUGINS";

typedef struct {
    const char *key;        /* NVS 키 뒷부분 + 폼 이름 */
    const char *label;
    int def, min, max;
    bool pin;               /* GPIO 번호(허용 목록·겹침 검사) */
    const char *opts;       /* 있으면 목록에서 고르기: "이름|이름|…" (값 = 순서, 0부터) */
    uint8_t dec;            /* 소수 자릿수(0 = 정수). 값은 10^dec 배 정수로 저장(예: 2 → 3.2 를 320 으로), 부호 허용 */
    const char *legacy;     /* 예전 저장 자리 "ns/key"(i16) — 새 키가 아직 없으면 그 값으로 시작(옮겨 오기) */
} field_t;

#define MAX_FIELDS 6

typedef struct {
    const char *id;
    uint8_t bit;
    const char *name;
    const char *help;
    bool def_on;            /* 처음(설정 없음)에 켜져 있는지 */
    field_t fields[MAX_FIELDS];
    int nfields;
} plugin_t;

static const plugin_t PLUGINS[] = {
    {
        .id = "room", .bit = PLUG_ROOM, .name = "온습도계", .def_on = false,
        .help = "센서를 목록에서 고르면 어느 핀을 어디에 이을지 아래에 나옵니다. 세 센서는 같은 네 선에 나란히 이어도 "
                "됩니다 — 온도·습도·기압을 각각 어느 센서에서 읽을지 고릅니다(선에서 찾은 센서는 위 상태 줄에). "
                "선을 만질 때는 ⏸ 로 멈추고 하세요.",
        .fields = {
            /* type 은 예전부터 '읽을 센서' — 이제는 온도를 읽을 센서(저장값 그대로 이어짐). 순서 = hub_sensors.c 의 RS_* */
            { "type", "온도 센서", 0, 0, 2, false, "SHT31|BME280|MPL3115A2" },
            { "hsrc", "습도 센서", 0, 0, 3, false, "온도 센서와 같은 것(습도가 있으면)|SHT31|BME280|안 씀" },
            { "psrc", "기압 센서", 0, 0, 2, false, "안 씀|BME280|MPL3115A2" },
            { "sda", "SDA 핀", 6, 0, 30, true },
            { "scl", "SCL 핀", 7, 0, 30, true },
            { "every", "재는 간격 (초)", 60, 10, 3600, false },
        },
        .nfields = 6,
    },
    {
        .id = "gas", .bit = PLUG_GAS, .name = "가스 계량기 (리드 스위치)", .def_on = false,
        .help = "스위치 한쪽 → 아래 핀, 다른 쪽 → GND (내부 풀업). 선이 길면 핀–3V3 사이 10k 저항 권장.",
        .fields = {
            { "pin", "스위치 핀", 10, 0, 30, true },
            { "step", "1펄스 양 (L, 계량기에 적힌 값: 0.01㎥ = 10)", 10, 1, 1000, false },
        },
        .nfields = 2,
    },
    {
        .id = "water", .bit = PLUG_WATER, .name = "난방수·실외 온도계 (DS18B20)", .def_on = false,
        /* 선 연결 표(전원·접지·신호·풀업)는 room_wiring.js 가 데이터 핀 칸 위에 그린다(핀 번호를 따라감) */
        .help = "DS18B20 을 온수 공급·환수 금속배관에 서멀패드로 붙이고 클램프로 고정 후 보온재로 감싸세요(배관 겉면이라 "
                "실제 물 온도보다 낮게 측정됩니다). 같은 세 선에 하나 더 이어 바깥 그늘에 두면 실외 온도계가 됩니다. "
                "아래에서 찾은 센서마다 역할(공급·환수·실외)을 고릅니다 — 프로브를 손으로 쥐어 올라가는 쪽을 보고 맞추세요. "
                "보정 칸의 값(°C)은 읽은 값에 더합니다 — 프로브를 같은 자리에 묶어 두고 차이를 보아 정하세요.",
        .fields = {
            { "pin", "데이터 핀", 11, 0, 30, true },
            { "every", "재는 간격 (초)", 10, 5, 600, false },
            /* 보정(°C, 읽은 값에 더함). v1.3 의 '맞추기' 버튼이 저장하던 water/soff·roff 를 처음 한 번 옮겨 온다.
             * 예전 '순서'(order) 칸은 없어졌다 — 역할을 처음 정할 때 hub_water.c 가 저장값(plug/water.order)을 한 번 읽는다 */
            { "soff", "공급 온도 보정 (°C, + 또는 −)", 0, -1000, 1000, false, NULL, 2, "water/soff" },
            { "roff", "환수 온도 보정 (°C, + 또는 −)", 0, -1000, 1000, false, NULL, 2, "water/roff" },
            { "ooff", "실외 온도 보정 (°C, + 또는 −)", 0, -1000, 1000, false, NULL, 2 },
        },
        .nfields = 5,
    },
};
#define NPLUG (int)(sizeof(PLUGINS) / sizeof(PLUGINS[0]))

/* 보드(ESP32-C6-DevKitC-1)에 나와 있고 허브가 안 쓰는 핀.
 * 빠진 것: 2·3 외부 Zigbee 라디오(UART, 부팅 때 탐지), 8 LED, 9 버튼, 12·13 USB, 16·17 콘솔(UART), 24~30 플래시. */
static const int FREE_PINS[] = { 0, 1, 4, 5, 6, 7, 10, 11, 15, 18, 19, 20, 21, 22, 23 };

static bool s_on[NPLUG];
extern const char room_wiring_js[] asm("_binary_room_wiring_js_start");   /* 온습도계 카드의 연결 안내(고른 센서에 맞춰 그림) */
static bool s_pz[NPLUG];        /* 멈춤: 설치는 그대로(플랫폼의 기기도 그대로), 센서만 읽지 않는다 */
static int s_val[NPLUG][MAX_FIELDS];
static const char *s_act_label[NPLUG];
static const char *s_act_hint[NPLUG];
static hub_plugin_action_fn s_act_fn[NPLUG];
static const char *s_act_main[NPLUG];
static const char *s_act_alt[NPLUG];
static hub_plugin_note_fn s_act_note[NPLUG];
static const char *s_head_label[NPLUG];
static hub_plugin_note_fn s_head_fn[NPLUG];
static hub_plugin_status_fn s_stat_fn[NPLUG];
static hub_plugin_form_fn s_form_fn[NPLUG];
static hub_plugin_form_apply_fn s_form_apply[NPLUG];

static const plugin_t *find(const char *id, int *idx)
{
    for (int i = 0; i < NPLUG; i++) {
        if (!strcmp(PLUGINS[i].id, id)) {
            if (idx) {
                *idx = i;
            }
            return &PLUGINS[i];
        }
    }
    return NULL;
}

void hub_plugin_register_action(const char *id, const char *label, const char *hint, hub_plugin_action_fn fn)
{
    int i;
    if (find(id, &i)) {
        s_act_label[i] = label;
        s_act_hint[i] = hint;
        s_act_fn[i] = fn;
    }
}

void hub_plugin_action_buttons(const char *id, const char *main, const char *alt, hub_plugin_note_fn note)
{
    int i;
    if (find(id, &i)) {
        s_act_main[i] = main;
        s_act_alt[i] = alt;
        s_act_note[i] = note;
    }
}

void hub_plugin_register_headline(const char *id, const char *label, hub_plugin_note_fn fn)
{
    int i;
    if (find(id, &i)) {
        s_head_label[i] = label;
        s_head_fn[i] = fn;
    }
}

void hub_plugin_register_status(const char *id, hub_plugin_status_fn fn)
{
    int i;
    if (find(id, &i)) {
        s_stat_fn[i] = fn;
    }
}

void hub_plugin_register_form(const char *id, hub_plugin_form_fn render, hub_plugin_form_apply_fn apply)
{
    int i;
    if (find(id, &i)) {
        s_form_fn[i] = render;
        s_form_apply[i] = apply;
    }
}

static void nvs_key(char *k, size_t n, const char *id, const char *sub) { snprintf(k, n, "%s.%s", id, sub); }

/* 예전 자리("ns/key", i16)의 값 — 있으면 *v 에 */
static void legacy_i16(const char *where, int32_t *v)
{
    char ns[16];
    const char *slash = strchr(where, '/');
    if (!slash || slash - where >= (int)sizeof(ns)) {
        return;
    }
    memcpy(ns, where, slash - where);
    ns[slash - where] = 0;
    nvs_handle_t h;
    if (nvs_open(ns, NVS_READONLY, &h) == ESP_OK) {
        int16_t x;
        if (nvs_get_i16(h, slash + 1, &x) == ESP_OK) {
            *v = x;
            ESP_LOGI(TAG, "%s 의 예전 값 %d 을 옮겨 옴", where, x);
        }
        nvs_close(h);
    }
}

void hub_plugins_load(void)
{
    nvs_handle_t h;
    bool have = nvs_open("plug", NVS_READWRITE, &h) == ESP_OK;
    for (int i = 0; i < NPLUG; i++) {
        const plugin_t *p = &PLUGINS[i];
        char k[16];
        uint8_t en = p->def_on;
        nvs_key(k, sizeof(k), p->id, "en");
        if (have) {
            hs_get_u8(h, "plug", k, &en);
        }
        s_on[i] = en;
        uint8_t pz = 0;
        nvs_key(k, sizeof(k), p->id, "pz");
        if (have) {
            hs_get_u8(h, "plug", k, &pz);
        }
        s_pz[i] = pz;
        for (int f = 0; f < p->nfields; f++) {
            int32_t v = p->fields[f].def;
            nvs_key(k, sizeof(k), p->id, p->fields[f].key);
            if ((!have || hs_get_i32(h, "plug", k, &v) != ESP_OK) && p->fields[f].legacy) {
                legacy_i16(p->fields[f].legacy, &v);
            }
            s_val[i][f] = v;
        }
        ESP_LOGI(TAG, "%s: %s", p->name, !s_on[i] ? "꺼짐" : s_pz[i] ? "멈춤" : "켜짐");
    }
    if (have) {
        nvs_close(h);
    }
}

bool hub_plugin_enabled(const char *id)
{
    int i;
    return find(id, &i) && s_on[i];
}

bool hub_plugin_paused(const char *id)
{
    int i;
    return find(id, &i) && s_on[i] && s_pz[i];
}

uint8_t hub_plugins_paused_mask(void)
{
    uint8_t m = 0;
    for (int i = 0; i < NPLUG; i++) {
        if (s_on[i] && s_pz[i]) {
            m |= PLUGINS[i].bit;
        }
    }
    return m;
}

int hub_plugin_get(const char *id, const char *key)
{
    int i;
    const plugin_t *p = find(id, &i);
    if (!p) {
        return -1;
    }
    for (int f = 0; f < p->nfields; f++) {
        if (!strcmp(p->fields[f].key, key)) {
            return s_val[i][f];
        }
    }
    return -1;
}

uint8_t hub_plugins_mask(void)
{
    uint8_t m = 0;
    for (int i = 0; i < NPLUG; i++) {
        if (s_on[i]) {
            m |= PLUGINS[i].bit;
        }
    }
    return m;
}

/* ---------------------------------------------------------------- 화면 */

static void cat(char *o, size_t cap, const char *s) { strlcat(o, s, cap); }

/* 설정 칸 하나: 숫자 입력, 또는 고를 것이 정해져 있으면 목록 */
/* 소수 칸의 값 글자: 320(dec 2) → "3.2", -50 → "-0.5", 0 → "0" */
static void dec_text(char *b, size_t n, int val, int dec)
{
    int sc = 1;
    for (int i = 0; i < dec; i++) sc *= 10;
    int a = abs(val), ip = a / sc, fp = a % sc;
    int len = snprintf(b, n, "%s%d", val < 0 ? "-" : "", ip);
    if (fp && len < (int)n) {
        char f[8];
        snprintf(f, sizeof(f), "%0*d", dec, fp);
        for (int i = (int)strlen(f) - 1; i > 0 && f[i] == '0'; i--) f[i] = 0;
        snprintf(b + len, n - (size_t)len, ".%s", f);
    }
}

static void field_html(char *o, size_t cap, const field_t *fd, int val)
{
    char t[256];
    if (fd->dec) {                                   /* 부호·소수점 숫자(예: 보정 -0.5) — 휴대폰 숫자 자판엔 − 가 없을 수 있어 일반 자판 */
        char v[16];
        dec_text(v, sizeof(v), val, fd->dec);
        snprintf(t, sizeof(t), "<label>%s</label><input name=%s type=text value=\"%s\">",   /* 검증은 서버(form_num) */
                 fd->label, fd->key, v);
        cat(o, cap, t);
        return;
    }
    if (!fd->opts) {
        snprintf(t, sizeof(t), "<label>%s</label><input name=%s type=text inputmode=numeric pattern=\"[0-9]*\" "
                 "data-min=%d data-max=%d value=%d>",   /* 숫자 전용, 위아래 스피너 없음(min/max 는 서버 검증) */
                 fd->label, fd->key, fd->min, fd->max, val);
        cat(o, cap, t);
        return;
    }
    snprintf(t, sizeof(t), "<label>%s</label><select name=%s>", fd->label, fd->key);
    cat(o, cap, t);
    const char *p = fd->opts;
    for (int n = 0; *p; n++) {
        int len = (int)strcspn(p, "|");
        snprintf(t, sizeof(t), "<option value=%d%s>%.*s</option>", n, n == val ? " selected" : "", len, p);
        cat(o, cap, t);
        p += len + (p[len] == '|');
    }
    cat(o, cap, "</select>");
}

void hub_plugins_render(char *o, size_t cap)
{
    char t[768];             /* 제목 줄(삭제 확인 문구 포함) + 설명이 한 번에 들어가게 */
    cat(o, cap, "<h2>설치된 플러그인</h2><p class=muted>플랫폼에 보일지는 위 '노출 설정'의 센서 묶음에서 고릅니다. "
                "⏸ = 멈춤(센서·배선을 바꿀 때, 기기는 남음). 🗑️ = 플러그인 제거.</p>");
    bool any = false;
    for (int i = 0; i < NPLUG; i++) {
        const plugin_t *p = &PLUGINS[i];
        if (!s_on[i]) {
            continue;
        }
        any = true;
        /* 제목 줄: 이름 + 오른쪽 끝에 멈춤/다시 시작, 삭제(각각 따로 된 작은 폼 — 설정 폼에서 Enter 가 누르지 않게) */
        snprintf(t, sizeof(t), "<div class=card><div class=ptitle><h3>%s</h3><span style=\"display:flex;gap:6px\">"
                 "<form method=post action=/admin/plugin><input type=hidden name=id value=%s>"
                 "<button name=op value=%s class=ic title=\"%s\">%s</button></form>", p->name, p->id,
                 s_pz[i] ? "resume" : "pause", s_pz[i] ? "다시 시작" : "멈춤 (센서·배선을 바꿀 때)", s_pz[i] ? "▶" : "⏸");
        cat(o, cap, t);
        snprintf(t, sizeof(t), "<form method=post action=/admin/plugin><input type=hidden name=id value=%s>"
                 "<button name=op value=del class=ic title=\"플러그인 삭제\" "
                 "onclick=\"return confirm('플러그인을 삭제할까요? 센서를 더 이상 읽지 않고, 모든 플랫폼에서 기기가 빠집니다.')\">"
                 "\U0001f5d1️</button></form></span></div><p class=muted>%s</p>", p->id, p->help);
        cat(o, cap, t);
        if (s_head_fn[i]) {                         /* 카드에서 가장 먼저 보일 값 하나를 크게 */
            static char hv[256];                    /* 값 + 단위 꾸밈(span) — 64 면 잘렸다. httpd 스택이 빠듯해 static(웹 처리는 한 번에 하나) */
            hv[0] = 0;
            s_head_fn[i](hv, sizeof(hv));
            if (hv[0]) {
                snprintf(t, sizeof(t), "<div style=\"margin:12px 0 10px;padding:12px 14px;border-radius:10px;background:#222;"
                         "border:1px solid #444\"><div class=muted>%s</div>"
                         "<div style=\"font-size:30px;font-weight:700;line-height:1.2;color:#fff\">%s</div></div>",
                         s_head_label[i], hv);
                cat(o, cap, t);
            }
        }
        if (s_pz[i]) {                              /* 멈춤: 센서를 안 읽는다 — 상태 줄 대신 안내 */
            cat(o, cap, "<p class=warn>⏸ 멈춤 — 센서를 읽지 않습니다. 플랫폼에는 기기가 남고 오프라인으로 보입니다. "
                        "센서·배선을 바꾼 뒤 ▶ 를 누르면 다시 읽습니다.</p>");
        } else if (s_stat_fn[i]) {                  /* 지금 상태: 정상(값) / 오프라인(이유) */
            char st[360];                           /* 한글 문장 + 찾은 센서 목록이 들어가게 */
            st[0] = 0;
            bool ok = s_stat_fn[i](st, sizeof(st));
            snprintf(t, sizeof(t), "<p class=%s>%s %s</p>", ok ? "ok" : "warn", ok ? "●" : "● 오프라인 —", st);
            cat(o, cap, t);
        }
        /* 설정 + 노출을 한 폼, 저장 하나로 */
        snprintf(t, sizeof(t), "<form method=post action=/admin/plugin><input type=hidden name=id value=%s>", p->id);
        cat(o, cap, t);
        for (int f = 0; f < p->nfields; f++) {
            field_html(o, cap, &p->fields[f], s_val[i][f]);
        }
        if (s_form_fn[i]) {                         /* 플러그인 자기 칸(예: 찾은 센서마다 역할) */
            s_form_fn[i](o, cap);
        }
        cat(o, cap, "<button name=op value=save class=sv>저장</button></form>");
        if (s_act_fn[i]) {                          /* 즉시 동작(예: 계량기 숫자 맞추기)은 따로 */
            snprintf(t, sizeof(t), "<form method=post action=/admin/plugin-action><input type=hidden name=id value=%s>"
                     "<label>%s</label>", p->id, s_act_label[i]);
            cat(o, cap, t);
            if (s_act_note[i]) {
                char note[420];
                note[0] = 0;
                s_act_note[i](note, sizeof(note));
                if (note[0]) {
                    cat(o, cap, "<p class=muted style=\"margin:0 0 6px\">");
                    cat(o, cap, note);
                    cat(o, cap, "</p>");
                }
            }
            snprintf(t, sizeof(t), "<input name=value inputmode=decimal placeholder=\"%s\">"
                     "<button class=ghost name=opt value=\"\">%s</button>", s_act_hint[i],
                     s_act_main[i] ? s_act_main[i] : s_act_label[i]);
            cat(o, cap, t);
            if (s_act_alt[i]) {                     /* 같은 값을 다른 방식으로 적용하는 둘째 버튼 */
                snprintf(t, sizeof(t), "<button class=ghost name=opt value=alt>%s</button>", s_act_alt[i]);
                cat(o, cap, t);
            }
            cat(o, cap, "</form>");
        }
        cat(o, cap, "</div>");
    }
    if (!any) {
        cat(o, cap, "<p class=muted>없음</p>");
    }
    cat(o, cap, "<h2>추가할 수 있는 플러그인</h2><div class=card>");
    any = false;
    for (int i = 0; i < NPLUG; i++) {
        const plugin_t *p = &PLUGINS[i];
        if (s_on[i]) {
            continue;
        }
        any = true;
        /* 설치 안 된 것은 목록만: 이름 + 추가 버튼(기본값으로 켜진 뒤, 핀·센서는 '설치된 플러그인'에서 설정) */
        snprintf(t, sizeof(t), "<div class=row><span>%s</span>"
                 "<form method=post action=/admin/plugin><input type=hidden name=id value=%s>"
                 "<button name=op value=add class=lnk>추가</button></form></div>", p->name, p->id);
        cat(o, cap, t);
    }
    if (!any) {
        cat(o, cap, "<p class=muted>모두 설치됨</p>");
    }
    snprintf(t, sizeof(t), "<p class=muted>쓸 수 있는 핀:");
    cat(o, cap, t);
    for (size_t k = 0; k < sizeof(FREE_PINS) / sizeof(FREE_PINS[0]); k++) {
        snprintf(t, sizeof(t), " %d", FREE_PINS[k]);
        cat(o, cap, t);
    }
    cat(o, cap, " (보드에 인쇄된 숫자). 저장하면 센서만 다시 적용됩니다(보일러·각방 연결은 유지).</p></div><script>");
    cat(o, cap, room_wiring_js);
    cat(o, cap, "</script>");
}

/* ---------------------------------------------------------------- 적용 */

static bool pin_free(int pin);

/* 켜진 다른 플러그인(idx 말고)이 이 핀을 쓰나. 쓰면 그 플러그인 번호, 아니면 -1 */
static int pin_owner(int idx, int pin)
{
    for (int j = 0; j < NPLUG; j++) {
        if (j == idx || !s_on[j]) {
            continue;
        }
        for (int g = 0; g < PLUGINS[j].nfields; g++) {
            if (PLUGINS[j].fields[g].pin && s_val[j][g] == pin) {
                return j;
            }
        }
    }
    return -1;
}

static bool pin_free(int pin)
{
    for (size_t k = 0; k < sizeof(FREE_PINS) / sizeof(FREE_PINS[0]); k++) {
        if (FREE_PINS[k] == pin) {
            return true;
        }
    }
    return false;
}

/* 폼 값(URL 인코딩)을 숫자로. dec > 0 이면 소수·부호 허용("−3,2" 도)하고 10^dec 배 정수로.
 * 값이 없으면 false(*bad 는 그대로 — 소수 칸은 비우면 0), 숫자가 아니면 false + *bad = true */
static bool form_num(const char *form, const field_t *fd, int *out, bool *bad)
{
    char raw[40], v[24];
    if (httpd_query_key_value(form, fd->key, raw, sizeof(raw)) != ESP_OK) {
        return false;
    }
    size_t w = 0;
    for (const char *r = raw; *r && w + 1 < sizeof(v); r++) {   /* %XX 풀기, 공백('+') 버리기 */
        if (*r == '+') continue;
        if (r[0] == '%' && isxdigit((unsigned char)r[1]) && isxdigit((unsigned char)r[2])) {
            char hx[3] = { r[1], r[2], 0 };
            v[w++] = (char)strtol(hx, NULL, 16);
            r += 2;
        } else {
            v[w++] = *r;
        }
    }
    v[w] = 0;
    if (!strncmp(v, "\xe2\x88\x92", 3)) {          /* 유니코드 빼기(−) → '-' */
        v[0] = '-';
        memmove(v + 1, v + 3, strlen(v + 3) + 1);
    }
    if (!v[0]) {
        if (fd->dec) {                               /* 소수 칸(보정)을 비우면 0 */
            *out = 0;
            return true;
        }
        return false;
    }
    char *end;
    if (!fd->dec) {
        long n = strtol(v, &end, 10);
        if (*end) {
            *bad = true;
            return false;
        }
        *out = (int)n;
        return true;
    }
    for (char *c = v; *c; c++) {
        if (*c == ',') *c = '.';
    }
    double d = strtod(v, &end);
    if (*end || end == v || !isfinite(d) || fabs(d) > 1e6) {
        *bad = true;
        return false;
    }
    double sc = 1;
    for (int i = 0; i < fd->dec; i++) sc *= 10;
    *out = (int)lround(d * sc);
    return true;
}

bool hub_plugins_apply(const char *form, char *err, size_t errlen)
{
    char id[16], op[8];
    int idx;
    if (httpd_query_key_value(form, "id", id, sizeof(id)) != ESP_OK || !find(id, &idx) ||
        httpd_query_key_value(form, "op", op, sizeof(op)) != ESP_OK) {
        snprintf(err, errlen, "잘못된 요청");
        return false;
    }
    const plugin_t *p = &PLUGINS[idx];
    if (!strcmp(op, "pause") || !strcmp(op, "resume")) {    /* 멈춤/다시 시작: 설정은 안 건드린다 */
        bool pz = op[0] == 'p';
        nvs_handle_t ph;
        char pk[16];
        if (!s_on[idx]) {
            snprintf(err, errlen, "설치되지 않은 플러그인");
            return false;
        }
        nvs_key(pk, sizeof(pk), p->id, "pz");
        if (nvs_open("plug", NVS_READWRITE, &ph) != ESP_OK) {
            snprintf(err, errlen, "저장소 열기 실패");
            return false;
        }
        esp_err_t pe = hs_set_u8(ph, pk, pz);
        if (pe == ESP_OK) {
            pe = nvs_commit(ph);
        }
        nvs_close(ph);
        if (pe != ESP_OK) {
            snprintf(err, errlen, "저장하지 못했습니다(%s)", esp_err_to_name(pe));
            return false;
        }
        s_pz[idx] = pz;
        ESP_LOGI(TAG, "%s %s", p->name, pz ? "멈춤" : "다시 시작");
        return true;
    }
    bool on = strcmp(op, "del") != 0;
    int vals[MAX_FIELDS];
    bool typed[MAX_FIELDS] = { false };              /* 폼에서 사람이 넣은 값인가(아니면 기본값·저장값) */
    int moved_from[MAX_FIELDS], moved_owner[MAX_FIELDS];   /* 비어 있는 핀으로 바꿨으면 원래 핀·쓰던 플러그인 */
    for (int f = 0; f < MAX_FIELDS; f++) {
        moved_from[f] = moved_owner[f] = -1;
    }
    memcpy(vals, s_val[idx], sizeof(vals));
    if (on) {
        for (int f = 0; f < p->nfields; f++) {
            const field_t *fd = &p->fields[f];
            int v;
            bool bad = false;
            typed[f] = form_num(form, fd, &v, &bad);
            if (!typed[f]) {
                v = vals[f];                         /* 목록에서 '추가'는 폼에 필드가 없으니 기본값(저장값) 사용 */
            }
            if (bad || v < fd->min || v > fd->max) {
                char lo[16], hi[16];
                dec_text(lo, sizeof(lo), fd->min, fd->dec);
                dec_text(hi, sizeof(hi), fd->max, fd->dec);
                snprintf(err, errlen, "%s: %s~%s 사이 숫자", fd->label, lo, hi);
                return false;
            }
            if (fd->pin && !pin_free(v)) {
                snprintf(err, errlen, "%s: %d번은 쓸 수 없는 핀", fd->label, v);
                return false;
            }
            vals[f] = v;
        }
        /* 목록에서 '추가'(핀을 고를 칸이 없음)인데 기본 핀을 이미 다른 플러그인이 쓰면 비어 있는 핀을 대신 고른다 —
         * 안 그러면 핀을 바꿀 기회도 없이 추가가 막힌다. 고른 핀은 카드에 나오므로 거기서 바꾸면 된다 */
        for (int f = 0; f < p->nfields; f++) {
            if (!p->fields[f].pin || typed[f] || pin_owner(idx, vals[f]) < 0) {
                continue;
            }
            for (size_t k = 0; k < sizeof(FREE_PINS) / sizeof(FREE_PINS[0]); k++) {
                int c = FREE_PINS[k];
                bool mine = false;                   /* 이 플러그인의 다른 핀 칸과도 겹치지 않게 */
                for (int g = 0; g < p->nfields; g++) {
                    if (g != f && p->fields[g].pin && vals[g] == c) {
                        mine = true;
                    }
                }
                if (!mine && pin_owner(idx, c) < 0) {
                    ESP_LOGI(TAG, "%s: 기본 %d번 핀은 다른 플러그인이 써서 %d번으로", p->name, vals[f], c);
                    moved_from[f] = vals[f];
                    moved_owner[f] = pin_owner(idx, vals[f]);
                    vals[f] = c;
                    break;
                }
            }
        }
        /* 핀 겹침: 이 플러그인 안 + 켜진 다른 플러그인 */
        for (int f = 0; f < p->nfields; f++) {
            if (!p->fields[f].pin) {
                continue;
            }
            for (int g = f + 1; g < p->nfields; g++) {
                if (p->fields[g].pin && vals[g] == vals[f]) {
                    snprintf(err, errlen, "%d번 핀을 두 번 썼습니다", vals[f]);
                    return false;
                }
            }
            int j = pin_owner(idx, vals[f]);
            if (j >= 0) {
                snprintf(err, errlen, "%d번 핀은 '%s' 가 쓰고 있습니다", vals[f], PLUGINS[j].name);
                return false;
            }
        }
    }
    nvs_handle_t h;
    if (nvs_open("plug", NVS_READWRITE, &h) != ESP_OK) {
        snprintf(err, errlen, "저장소 열기 실패");
        return false;
    }
    char k[16];
    nvs_key(k, sizeof(k), p->id, "en");
    esp_err_t e = hs_set_u8(h, k, on);
    if (e == ESP_OK && (!on || !strcmp(op, "add"))) {       /* 지우거나 새로 넣으면 멈춤은 풀린 상태로 */
        char pk[16];
        nvs_key(pk, sizeof(pk), p->id, "pz");
        e = hs_set_u8(h, pk, 0);
    }
    for (int f = 0; e == ESP_OK && f < p->nfields; f++) {
        nvs_key(k, sizeof(k), p->id, p->fields[f].key);
        e = hs_set_i32(h, k, vals[f]);
    }
    if (e == ESP_OK) {
        e = nvs_commit(h);
    }
    nvs_close(h);
    if (e != ESP_OK) {
        snprintf(err, errlen, "저장하지 못했습니다(%s)", esp_err_to_name(e));
        return false;
    }
    s_on[idx] = on;
    if (!on || !strcmp(op, "add")) {
        s_pz[idx] = false;
    }
    memcpy(s_val[idx], vals, sizeof(vals));
    if (on && !strcmp(op, "save") && s_form_apply[idx] && !s_form_apply[idx](form, err, errlen)) {
        return false;                                /* 표의 칸들은 저장됐다 — 플러그인 자기 칸만 실패(까닭은 err) */
    }
    ESP_LOGI(TAG, "%s %s", p->name, !on ? "삭제" : !strcmp(op, "add") ? "추가" : "저장");
    /* 추가했으면 쓰게 된 핀을 알린다(배선할 곳) — 기본 핀이 쓰이고 있어 바꾼 것도 같이. 성공이어도 err 에 쓴다(알림 글) */
    if (on && !strcmp(op, "add")) {
        int o = snprintf(err, errlen, "%s 추가", p->name);
        bool first = true;
        for (int f = 0; f < p->nfields && o < (int)errlen; f++) {
            if (!p->fields[f].pin) {
                continue;
            }
            o += snprintf(err + o, errlen - (size_t)o, "%s%s %d번", first ? " — 핀: " : ", ", p->fields[f].label, vals[f]);
            first = false;
            if (moved_from[f] >= 0 && o < (int)errlen) {
                o += snprintf(err + o, errlen - (size_t)o, "(기본 %d번은 '%s' 가 써서 바꿈)", moved_from[f],
                              moved_owner[f] >= 0 ? PLUGINS[moved_owner[f]].name : "다른 플러그인");
            }
        }
        if (!first && o < (int)errlen) {
            snprintf(err + o, errlen - (size_t)o, ". 다른 핀을 쓰려면 카드에서 바꾸세요");
        }
    }
    return true;
}

bool hub_plugins_action(const char *form, char *msg, size_t msglen)
{
    char id[16], value[48], opt[8] = "";
    int idx;
    if (httpd_query_key_value(form, "id", id, sizeof(id)) != ESP_OK || !find(id, &idx) || !s_act_fn[idx]) {
        snprintf(msg, msglen, "잘못된 요청");
        return false;
    }
    httpd_query_key_value(form, "opt", opt, sizeof(opt));       /* 없으면 첫 버튼 */
    if (httpd_query_key_value(form, "value", value, sizeof(value)) != ESP_OK) {
        value[0] = 0;
    }
    if (!value[0] && strcmp(opt, "alt")) {          /* 둘째 버튼(예: 보정 지우기)은 값 없이도 — 그 플러그인이 판단 */
        snprintf(msg, msglen, "값이 필요합니다");
        return false;
    }
    /* 폼 값은 URL 인코딩: "1676,47" 은 "1676%2C47" 로 온다 */
    char *w = value;
    for (const char *r = value; *r; r++) {
        if (*r == '+') {
            *w++ = ' ';
        } else if (r[0] == '%' && isxdigit((unsigned char)r[1]) && isxdigit((unsigned char)r[2])) {
            char hx[3] = { r[1], r[2], 0 };
            *w++ = (char)strtol(hx, NULL, 16);
            r += 2;
        } else {
            *w++ = *r;
        }
    }
    *w = 0;
    return s_act_fn[idx](value, opt, msg, msglen);
}
