#pragma once
#include <math.h>
#include <stdbool.h>
#include <stdint.h>

/*
 * hub_room_calc -- 온습도 센서 값 계산(하드웨어 없이 PC 에서 시험할 수 있게 계산만 떼어 둔 것). 쓰는 곳은 hub_sensors.c.
 */

/* BME280/BMP280 보정값(칩마다 다름, 칩에서 읽는다). hum = 습도가 있는 칩(BME280) */
typedef struct {
    uint16_t T1;
    int16_t T2, T3;
    uint16_t P1;
    int16_t P2, P3, P4, P5, P6, P7, P8, P9;
    uint8_t H1, H3;
    int16_t H2, H4, H5;
    int8_t H6;
    bool hum;
} bme_cal_t;

/* 보정값 묶음 풀기: c = 0x88 부터 24바이트(온도 T1~T3 + 기압 P1~P9), h1 = 0xA1, h = 0xE1 부터 7바이트 */
static inline void bme280_unpack(bme_cal_t *k, const uint8_t *c, uint8_t h1, const uint8_t *h)
{
    k->T1 = (uint16_t)(c[0] | (c[1] << 8));
    k->T2 = (int16_t)(c[2] | (c[3] << 8));
    k->T3 = (int16_t)(c[4] | (c[5] << 8));
    k->P1 = (uint16_t)(c[6] | (c[7] << 8));
    int16_t *pp[8] = { &k->P2, &k->P3, &k->P4, &k->P5, &k->P6, &k->P7, &k->P8, &k->P9 };
    for (int i = 0; i < 8; i++) {
        *pp[i] = (int16_t)(c[8 + 2 * i] | (c[9 + 2 * i] << 8));
    }
    k->H1 = h1;
    k->H2 = (int16_t)(h[0] | (h[1] << 8));
    k->H3 = h[2];
    k->H4 = (int16_t)((int8_t)h[3] * 16 + (h[4] & 0x0f));       /* 12비트, 부호 있음 */
    k->H5 = (int16_t)((int8_t)h[5] * 16 + (h[4] >> 4));
    k->H6 = (int8_t)h[6];
}

/* 원시값 → 섭씨·기압(Pa)·상대습도(%). 데이터시트(BST-BME280-DS002 8.1)의 부동소수점 식 그대로.
 * adc_p = 0x80000(재지 않음)이면 *p = NAN */
static inline void bme280_comp(const bme_cal_t *k, int32_t adc_t, int32_t adc_p, int32_t adc_h, float *t, float *p, float *h)
{
    double v1 = (adc_t / 16384.0 - k->T1 / 1024.0) * k->T2;
    double v2 = (adc_t / 131072.0 - k->T1 / 8192.0) * (adc_t / 131072.0 - k->T1 / 8192.0) * k->T3;
    double t_fine = v1 + v2;
    *t = (float)(t_fine / 5120.0);
    double a = t_fine / 2.0 - 64000.0;
    double b = a * a * k->P6 / 32768.0;
    b = b + a * k->P5 * 2.0;
    b = b / 4.0 + k->P4 * 65536.0;
    a = (k->P3 * a * a / 524288.0 + k->P2 * a) / 524288.0;
    a = (1.0 + a / 32768.0) * k->P1;
    if (a == 0.0 || adc_p == 0x80000) {
        *p = NAN;
    } else {
        double pa = 1048576.0 - adc_p;
        pa = (pa - b / 4096.0) * 6250.0 / a;
        a = k->P9 * pa * pa / 2147483648.0;
        b = pa * k->P8 / 32768.0;
        *p = (float)(pa + (a + b + k->P7) / 16.0);
    }
    double x = t_fine - 76800.0;
    x = (adc_h - (k->H4 * 64.0 + k->H5 / 16384.0 * x)) *
        (k->H2 / 65536.0 * (1.0 + k->H6 / 67108864.0 * x * (1.0 + k->H3 / 67108864.0 * x)));
    x = x * (1.0 - k->H1 * x / 524288.0);
    *h = (float)(x > 100.0 ? 100.0 : x < 0.0 ? 0.0 : x);
}

/* MPL3115A2 온도: 위 바이트는 부호 있는 정수 도, 아래 바이트의 위 4비트가 1/16 도 */
static inline float mpl3115_temp(uint8_t msb, uint8_t lsb) { return (int8_t)msb + (lsb >> 4) / 16.0f; }

/* MPL3115A2 기압(기압계 모드, Pa): 20비트 부호 없는 Q18.2 — 세 바이트의 위 20비트 */
static inline float mpl3115_pressure(uint8_t msb, uint8_t csb, uint8_t lsb)
{
    return (float)((((uint32_t)msb << 16) | ((uint32_t)csb << 8) | lsb) >> 4) / 4.0f;
}

