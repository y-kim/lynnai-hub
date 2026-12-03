/* 동파 방지 판단·명령 조합 시험(PC): cc -I../../main test_freeze.c -o t && ./t */
#include <assert.h>
#include <math.h>
#include "hub_freeze_calc.h"

static int fails;
#define CHECK(c, what) do { if (c) printf("  OK   %s\n", what); else { printf("  FAIL %s\n", what); fails++; } } while (0)

int main(void)
{
    /* 날씨 */
    /* 실제 응답 모양(2026-12-03 서울 시내 좌표로 받은 것) + 끝에 null */
    const char *w = "{\"latitude\":37.6,\"current_units\":{\"time\":\"iso8601\",\"interval\":\"seconds\",\"temperature_2m\":\"°C\"},"
                    "\"current\":{\"time\":\"2026-12-03T01:00\",\"interval\":900,\"temperature_2m\":1.4},"
                    "\"minutely_15_units\":{\"time\":\"iso8601\",\"temperature_2m\":\"°C\"},"
                    "\"minutely_15\":{\"time\":[\"a\",\"b\",\"c\",\"d\",\"e\"],\"temperature_2m\":[1.4,0.9,-3.5,0.2,-0.5,null]}}";
    float now = 99, nx = 99;
    CHECK(fz_parse_weather(w, &now, &nx) && fabsf(now - 1.4f) < 1e-4 && fabsf(nx + 0.5f) < 1e-4, "날씨: 지금 1.4, 1시간 뒤 -0.5 (마지막 숫자, null 건너뜀, 단위 칸 무시)");
    CHECK(fabsf(fz_outdoor_low(now, nx) + 0.5f) < 1e-4 && fz_outdoor_low(-6.0f, 2.0f) == -6.0f, "판단 = 지금과 1시간 뒤 중 낮은 쪽");
    CHECK(!fz_parse_weather("{\"error\":true}", &now, &nx), "날씨: 오류 응답 → false");
    CHECK(!fz_parse_weather("{\"current\":{\"temperature_2m\":1},\"minutely_15\":{\"temperature_2m\":[]}}", &now, &nx), "날씨: 빈 배열 → false");
    CHECK(!fz_parse_weather("{\"current\":{\"temperature_2m\":1},\"hourly\":{\"temperature_2m\":[1]}}", &now, &nx), "날씨: 15분 예보 없음 → false");

    /* 개입 여부 */
    CHECK(fz_should_protect(0x01, 5, 5, true, false), "꺼진 방 5°C ≤ 5 → 보호");
    CHECK(!fz_should_protect(0x01, 6, 5, true, false), "꺼진 방 6°C → 아님");
    CHECK(!fz_should_protect(0x01, 3, 5, false, false), "영상인 날 → 아님");
    CHECK(!fz_should_protect(0x01, 3, 5, true, true), "제외한 방 → 아님");
    CHECK(fz_should_protect(0x13, 4, 5, true, false), "외출 방 4°C → 보호(외출로 모자람)");
    CHECK(fz_should_protect(0x07, 4, 5, true, false), "시간 난방 방 → 보호");
    CHECK(fz_should_protect(0x0b, 4, 5, true, false), "예약 방 → 보호");
    CHECK(!fz_should_protect(0x43, 2, 5, true, false), "그냥 난방 중인 방 → 손대지 않음(보일러 문제)");
    CHECK(!fz_should_protect(0x00, 2, 5, true, false), "응답 없는 자리 → 아님");

    /* 명령 */
    char o[256] = "";
    fz_protect_cmds(o, sizeof(o), "a1b2c3", 2, 0x01, 22, 10);
    CHECK(!strcmp(o, "f09@a1b2c3 a0=2,b1=1;f09@a1b2c3 a0=2,d4=0A"), "꺼진 방 보호: 켜고 10°C");
    o[0] = 0;
    fz_protect_cmds(o, sizeof(o), "aabbcc", 7, 0x13, 10, 10);
    CHECK(!strcmp(o, "f09@aabbcc a0=7,b3=0"), "외출 방(설정 이미 10): 외출만 풀기");
    o[0] = 0;
    fz_protect_cmds(o, sizeof(o), "aabbcc", 1, 0x0b, 23, 10);
    CHECK(!strcmp(o, "f09@aabbcc a0=1,96=0;f09@aabbcc a0=1,d4=0A"), "예약 방: 예약 풀고 10°C");
    o[0] = 0;
    fz_protect_cmds(o, sizeof(o), "aabbcc", 1, 0x07, 23, 10);
    CHECK(!strcmp(o, "f09@aabbcc a0=1,b4=0;f09@aabbcc a0=1,d4=0A"), "시간 난방 방: 시간 풀고 10°C");

    o[0] = 0;
    fz_restore_cmds(o, sizeof(o), "a1b2c3", 2, 0x01, 22, 0, 10);
    CHECK(!strcmp(o, "f09@a1b2c3 a0=2,d4=16;f09@a1b2c3 a0=2,b1=0"), "되돌림: 22°C 로, 끄기");
    o[0] = 0;
    fz_restore_cmds(o, sizeof(o), "aabbcc", 7, 0x13, 10, 0, 10);
    CHECK(!strcmp(o, "f09@aabbcc a0=7,b3=1"), "되돌림: 외출 다시");
    o[0] = 0;
    fz_restore_cmds(o, sizeof(o), "aabbcc", 1, 0x0b, 23, 5, 10);
    CHECK(!strcmp(o, "f09@aabbcc a0=1,d4=17;f09@aabbcc a0=1,96=1,97=05"), "되돌림: 예약 5시간 다시");
    o[0] = 0;
    fz_restore_cmds(o, sizeof(o), "aabbcc", 1, 0x07, 23, 0, 10);
    CHECK(!strcmp(o, "f09@aabbcc a0=1,d4=17;f09@aabbcc a0=1,b4=1"), "되돌림: 시간 난방 다시");
    o[0] = 0;
    fz_restore_cmds(o, sizeof(o), "aabbcc", 1, 0x11, 0, 0, 10);
    CHECK(!strcmp(o, "f09@aabbcc a0=1,b3=1;f09@aabbcc a0=1,b1=0"), "되돌림: 꺼진 외출 방(설정 0 은 안 보냄)");

    /* 상태 판별 */
    CHECK(fz_check(0x43, 10, 0x01, 22, 10) == FZ_KEEP, "난방 10°C → 보호 그대로");
    CHECK(fz_check(0x01, 22, 0x01, 22, 10) == FZ_UNCHANGED, "아직 원래 상태 → 명령 안 먹음");
    CHECK(fz_check(0x43, 24, 0x01, 22, 10) == FZ_CHANGED, "누가 24°C 로 → 손 뗌");
    CHECK(fz_check(0x01, 10, 0x13, 10, 10) == FZ_CHANGED, "누가 끔 → 손 뗌");
    CHECK(fz_check(0x01, 10, 0x01, 16, 10) == FZ_UNCHANGED, "켜기가 되돌아가고 설정만 10°C → 안 먹음(다시 보냄)");
    CHECK(fz_stat_at(7) == 42 && fz_stat_at(1) == 0, "슬롯 위치(거실 42)");

    printf("\n== %s (%d 실패) ==\n", fails ? "실패" : "통과", fails);
    return fails != 0;
}
