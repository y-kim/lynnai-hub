/* hub_room_calc.h 시험(PC): cc -I../../main test_room.c -lm && ./a.out */
#include <stdio.h>
#include <math.h>
#include "hub_room_calc.h"

static int fails;
#define NEAR(a, b, e, what) do { double _a = (a), _b = (b); if (!(fabs(_a - _b) <= (e))) { printf("FAIL %s: %.4f != %.4f\n", what, _a, _b); fails++; } else printf("ok   %s: %.4f\n", what, _a); } while (0)

int main(void)
{
    /* Bosch 데이터시트·드라이버 예제의 보정값과 원시값 → 25.08 °C, 100653.27 Pa (부동소수점 식) */
    uint8_t c[24];
    const int v[12] = { 27504, 26435, -1000, 36477, -10685, 3024, 2855, 140, -7, 15500, -14600, 6000 };
    for (int i = 0; i < 12; i++) {
        c[2 * i] = (uint8_t)(v[i] & 0xff);
        c[2 * i + 1] = (uint8_t)((v[i] >> 8) & 0xff);
    }
    uint8_t hb[7] = { 0 };
    bme_cal_t k;
    bme280_unpack(&k, c, 0, hb);
    NEAR(k.P1, 36477, 0, "P1");
    NEAR(k.P9, 6000, 0, "P9");
    float t, p, h;
    bme280_comp(&k, 519888, 415148, 0, &t, &p, &h);
    NEAR(t, 25.08, 0.01, "bme t");
    NEAR(p, 100653.27, 0.5, "bme p");
    bme280_comp(&k, 519888, 0x80000, 0, &t, &p, &h);
    if (!isnan(p)) { printf("FAIL skipped p not NAN\n"); fails++; } else printf("ok   skipped p NAN\n");
    /* MPL3115A2: 101325 Pa = 405300 (Q18.2) << 4 */
    uint32_t raw = 405300u << 4;
    NEAR(mpl3115_pressure((uint8_t)(raw >> 16), (uint8_t)(raw >> 8), (uint8_t)raw), 101325.0, 0.01, "mpl p");
    NEAR(mpl3115_temp(0x16, 0x80), 22.5, 0.001, "mpl t");
    NEAR(mpl3115_temp(0xFE, 0x40), -1.75, 0.001, "mpl t neg");
    printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return fails != 0;
}
