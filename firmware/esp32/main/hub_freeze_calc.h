#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * hub_freeze_calc -- 동파 방지의 판단·명령 조합(하드웨어 없이 PC 에서 시험할 수 있게 계산만 떼어 둔 것). 쓰는 곳은 hub_freeze.c.
 *
 * 방(f09 슬롯) 상태 바이트 stat: 0x01 응답함 · 0x02 켜짐 · 0x04 시간 모드 · 0x08 예약 · 0x10 외출 · 0x40 난방 중.
 * 슬롯 위치는 a0(1~7)로: stat = (a0-1)*7, 예약 시간 = stat+1, 현재 = stat+3, 설정 = stat+4 (드라이버 core.lua ZONES 와 같다).
 */

#define FZ_ON    0x02
#define FZ_TIME  0x04
#define FZ_RESV  0x08
#define FZ_OUT   0x10
#define FZ_MODES (FZ_ON | FZ_TIME | FZ_RESV | FZ_OUT)

static inline int fz_stat_at(int a0) { return (a0 - 1) * 7; }

/* 그냥 '난방 N°C'(켜짐이고 시간·예약·외출이 아님) — 조절기가 이미 온도를 지키는 중 */
static inline bool fz_plain_heating(uint8_t st) { return (st & FZ_MODES) == FZ_ON; }

/* 보호를 시작할 방인가: 영하인 날, 제외가 아니고, 그냥 난방 중이 아닌데(꺼짐·외출·예약·시간) 현재 ≤ 개입 온도.
 * 그냥 난방 중인데도 이만큼 차면 보일러 쪽 문제라 손대지 않는다(경고는 드라이버의 '저온 경고'). */
static inline bool fz_should_protect(uint8_t st, int cur, int on_c, bool freezing, bool excluded)
{
    return freezing && !excluded && (st & 0x01) && !fz_plain_heating(st) && cur <= on_c;
}

/* 보호 중인 방이 지금 어떤 상태인가: 보호 상태 그대로 / 아직 원래 상태(명령이 안 먹음) / 그 밖(누가 바꿈).
 * 모드는 원래대로인데 설정만 보호 온도인 것도 '안 먹음'으로 친다 — 제어기가 켜기를 받았다가 1초 뒤 되돌리고 설정만
 * 남긴 일이 있다(2026-12-03, 같은 방에 명령을 붙여 보냄). 사람이 그 방 설정을 하필 보호 온도로 바꿨을 때와는 못 가른다. */
typedef enum { FZ_KEEP = 0, FZ_UNCHANGED, FZ_CHANGED } fz_seen_t;

static inline fz_seen_t fz_check(uint8_t st, int target, uint8_t orig_st, int orig_target, int set_c)
{
    if (fz_plain_heating(st) && target == set_c) {
        return FZ_KEEP;
    }
    if ((st & FZ_MODES) == (orig_st & FZ_MODES) && (target == orig_target || target == set_c)) {
        return FZ_UNCHANGED;
    }
    return FZ_CHANGED;
}

/* ';' 로 이은 명령 하나 덧붙이기 */
static inline void fz_add(char *out, size_t cap, const char *fmt, const char *mac, int a0, int v)
{
    size_t l = strlen(out);
    if (l && l + 1 < cap) {
        out[l++] = ';';
        out[l] = 0;
    }
    if (l < cap) {
        snprintf(out + l, cap - l, fmt, mac, a0, v);
    }
}

/* 보호 시작: 그 방을 '난방 set_c°C' 로. 외출·예약·시간을 풀고 켜고 온도를 맞춘다(드라이버의 방 켜기와 같은 순서).
 * 보일러 깨우기(f06 80=1·b1=1)는 부르는 쪽이 앞에 붙인다. mac = 조절기 MAC 끝3 6자리. */
static inline void fz_protect_cmds(char *out, size_t cap, const char *mac, int a0, uint8_t st, int target, int set_c)
{
    if (st & FZ_OUT) fz_add(out, cap, "f09@%s a0=%d,b3=%d", mac, a0, 0);
    if (st & FZ_RESV) fz_add(out, cap, "f09@%s a0=%d,96=%d", mac, a0, 0);
    if (!(st & FZ_ON)) fz_add(out, cap, "f09@%s a0=%d,b1=%d", mac, a0, 1);
    if (st & FZ_TIME) fz_add(out, cap, "f09@%s a0=%d,b4=%d", mac, a0, 0);
    if (target != set_c) fz_add(out, cap, "f09@%s a0=%d,d4=%02X", mac, a0, set_c);
}

/* 되돌리기: 보호 상태('난방 set_c°C')에서 원래 상태로. 온도를 먼저 되돌리고 모드를 건다. resv = 원래 예약 시간(1~24). */
static inline void fz_restore_cmds(char *out, size_t cap, const char *mac, int a0, uint8_t orig_st, int orig_target, int resv,
                                   int set_c)
{
    if (orig_target != set_c && orig_target >= 5 && orig_target <= 40) {
        fz_add(out, cap, "f09@%s a0=%d,d4=%02X", mac, a0, orig_target);
    }
    if (!(orig_st & FZ_ON)) {
        if (orig_st & FZ_OUT) fz_add(out, cap, "f09@%s a0=%d,b3=%d", mac, a0, 1);
        fz_add(out, cap, "f09@%s a0=%d,b1=%d", mac, a0, 0);
        return;
    }
    if (orig_st & FZ_TIME) fz_add(out, cap, "f09@%s a0=%d,b4=%d", mac, a0, 1);
    if (orig_st & FZ_RESV) {
        char one[48];
        snprintf(one, sizeof(one), "f09@%%s a0=%%d,96=1,97=%02x", resv >= 1 && resv <= 24 ? resv : 1);
        fz_add(out, cap, one, mac, a0, 0);
    }
    if (orig_st & FZ_OUT) fz_add(out, cap, "f09@%s a0=%d,b3=%d", mac, a0, 1);
}

/* Open-Meteo 응답에서 지금 기온("current":{…"temperature_2m":x})과 1시간 뒤 기온(15분 단위 예보
 * "minutely_15":{…"temperature_2m":[지금 칸, +15, +30, +45, +60]} 의 마지막 숫자)을 꺼낸다.
 * "current_units"·"minutely_15_units" 의 같은 이름("°C")은 건너뛴다. 둘 다 읽혀야 true. */
static inline bool fz_parse_weather(const char *body, float *now, float *next)
{
    const char *c = strstr(body, "\"current\":{");
    const char *h = strstr(body, "\"minutely_15\":{");
    if (!c || !h) {
        return false;
    }
    const char *t = strstr(c, "\"temperature_2m\":");
    if (!t) {
        return false;
    }
    char *end;
    double v = strtod(t + 17, &end);
    if (end == t + 17) {
        return false;
    }
    *now = (float)v;
    const char *a = strstr(h, "\"temperature_2m\":[");
    if (!a) {
        return false;
    }
    a += 18;
    int n = 0;
    double last = 0;
    while (*a && *a != ']') {
        double x = strtod(a, &end);
        if (end == a) {                 /* null 등 숫자가 아닌 칸은 건너뛴다 */
            while (*a && *a != ',' && *a != ']') a++;
        } else {
            last = x;
            n++;
            a = end;
        }
        if (*a == ',') a++;
    }
    if (!n) {
        return false;
    }
    *next = (float)last;
    return true;
}

/* 판단에 쓰는 바깥 온도 = 지금과 1시간 뒤 중 낮은 쪽 */
static inline float fz_outdoor_low(float now, float next) { return now < next ? now : next; }
