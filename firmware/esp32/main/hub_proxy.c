/*
 * hub_proxy.c -- 내 보일러(와 각방 모듈)를 허브가 받는다. 동작 모드(hub_proxy.h)에 따라
 *   프록시 모드: 제조사 클라우드로 그대로 이어준다(Pi 판 rkprobe/bridge.py). 공식 앱은 그대로 동작한다.
 *   단독 모드  : 클라우드에 안 붙고 허브가 MQTT 상대가 된다(최소 응답).
 * /key/server 는 Pi 판 fakesrv.py 처럼 클라우드에 다시 묻는다(못 하면 저장해 둔 마지막 답).
 *
 *   보일러 --TLS1.1(우리 인증서)--> 허브:8883 --TLS1.2/1.3--> 클라우드:8883
 *   보일러 --HTTP GET /key/server--> 허브:80  --HTTP-->        클라우드:80   (접속 정보 XML)
 *
 * 보일러 모듈은 TLS 1.1 만 쓴다(ESP-IDF 의 mbedTLS 3 은 TLS 1.1 이 없다) — TLS 는 hub_tls.c(기기 쪽 BearSSL,
 * 클라우드 쪽 mbedTLS). 예전엔 둘 다 wolfSSL(GPL-3)이었다.
 * 클라우드 주소·인증서는 지금은 펌웨어에 고정(나중에 포털 설정으로 옮긴다).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "esp_http_server.h"
#include <fcntl.h>
#include <errno.h>
#include "esp_netif.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "hub_events.h"
#include "lwip/sockets.h"

#include "hub_tls.h"
#include <time.h>
#include <stdatomic.h>

#include "nvs.h"
#include "hub_store.h"
#include "esp_random.h"
#include "mbedtls/pk.h"
#include "mbedtls/rsa.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/entropy.h"
#include "mbedtls/ctr_drbg.h"
#include "hub_proxy.h"
#include "hub_rinnai.h"
#include "hub_wifi.h"
#include "hub_uplink.h"

static const char *TAG = "HUB_PROXY";

/* 린나이 클라우드의 사설 CA "ckstack"(Ckstack Inc, 2024-01-24 ~ 2123-12-31, SHA-256 C7:0B:E6:E2:…:1E:57).
 * 서버 인증서(CN=dev2.ckpush.com)가 이 CA 로 서명돼 있어, 이걸로 허브 → 클라우드 구간의 가짜 서버를 막는다.
 * 이름(CN)이 접속 이름 www.rkiot.net 과 달라, 체인과 함께 그 실제 이름(CLOUD_CN)을 검사한다. */
#define CLOUD_CN "dev2.ckpush.com"           /* 클라우드 인증서의 실제 이름(SAN 없음, CN 만). 접속 이름 www.rkiot.net 과 다르다 */
extern const uint8_t cloud_ca_start[] asm("_binary_cloud_ca_crt_start");
extern const uint8_t cloud_ca_end[]   asm("_binary_cloud_ca_crt_end");

/* 린나이 클라우드. 이름·포트는 기기 펌웨어가 정한 값이라 고정, IP 만 집 Wi-Fi 쪽 DNS 로 조회(resolve_up) */
/* 서버 주소는 DNS 답만 따른다(resolve_up): 답에 든 주소들을 그 TTL 동안만 쓰고, TTL 이 지나면 다시 묻는다. 저장해 둔
 * 주소나 내장 기본 주소는 없다 — DNS 가 답하지 않으면 서버 주소도 없는 것이다(자동 단독 동작의 까닭 "주소 조회 실패"). */
#define UP_IPS_MAX     4                  /* 한 답에서 받아 두는 주소 수 */
#define DNS_TTL_MIN_S  30                 /* TTL 이 이보다 짧아도 이만큼은 쓴다(연결마다 묻지 않게) */
#define DNS_TTL_MAX_S  3600               /* TTL 이 아주 길어도 한 시간에 한 번은 다시 묻는다 */
#define UP_HOST        "www.rkiot.net"
#define MQTT_PORT      8883               /* 기기 → 허브, 허브 → 클라우드 모두 같은 포트(기기는 허브를 클라우드로 안다) */
#define BOOT_PORT      80                 /* /key/server 도 마찬가지 */
#define PEM_MAX        6144               /* 인증서+키 PEM 최대(RSA-2048 은 약 3KB) */
#define MAX_LINKS      3                  /* 보일러 + 각방 모듈 + 재접속 여유 1 */
#define IDLE_SEC       200                /* 이만큼 아무것도 안 오가면 죽은 연결로 보고 닫음 */

static volatile bool s_srv_ready;             /* 기기용 인증서·키가 hub_tls 에 들어감 */
static struct {
    char host[64];
    char ips[UP_IPS_MAX][16];                 /* DNS 가 준 주소들. 연결에 실패한 주소는 맨 뒤로 돌린다 */
    int nip;                                  /* 0 = 주소 없음(아직 못 물었거나 TTL 이 지났는데 답이 없음) */
} s_up = { .host = UP_HOST };
static size_t s_pem_len;                      /* 0 = 펌웨어 내장 인증서 사용 */
static SemaphoreHandle_t s_dns_mx;
static int64_t s_dns_exp;                     /* 지금 주소들을 쓸 수 있는 마지막 시각(esp_timer us). 0 = 주소 없음 */
static char s_dns_from[16];                   /* 그때 물어본 DNS 서버 */
static atomic_int s_links;

/* TLS 핸드셰이크는 한 번에 한 연결씩. 연결 하나가 핸드셰이크하는 동안 스택만 37KB(link 20KB + up 16KB)에 TLS
 * 세션 둘이 더 든다. 부팅 직후 보일러·각방 모듈이 1~2초 간격으로 같이 붙으면 힙이 바닥나(최저 400~900바이트 실측)
 * 한쪽 TLS 가 -125(메모리)로 실패하고, 그 순간 다른 할당(Wi-Fi·웹·Zigbee)도 위험해진다.
 * 뒤에 온 연결은 앞 연결이 끝나길 최대 HS_WAIT_MS 만 기다린다 — 기기는 TLS 가 4.5초쯤 넘으면 포기하므로(실측)
 * 더 오래 붙잡지 않고, 그때는 예전처럼 같이 진행한다. */
#define HS_WAIT_MS 2500
/* 태스크 스택. 예전 20KB/16KB 는 실측(/api/v1/state 의 stk_link_free·stk_up_free)으로 2.2KB/1.7KB 만 쓰였다
 * (TLS 라이브러리가 큰 수 연산을 힙에서 한다). 3~4배 여유로 줄여 연결당 22KB 를 돌려받는다. */
#define LINK_STACK 8192
#define UP_STACK   6144                   /* mbedTLS 핸드셰이크(ECDHE·인증서 검증): 실측 2.6KB 사용(stk_up_free) */
static SemaphoreHandle_t s_hs_mx;
/* 같은 기기(IP)의 새 연결이 오면 옛 연결부터 닫는다. 기기가 허브 AP 에서 끊겼다 다시 붙으면 옛 TCP 는 죽은 채로
 * 남아(유휴 200초가 지나야 닫힘) 옛 연결의 TLS 세션 둘 + 새 연결의 핸드셰이크가 겹친다 — 2026-11-28 실측으로
 * 이때 남은 힙이 2192·1072 B 까지 내려갔고, 새 핸드셰이크가 -312 로 실패해 기기가 1분 뒤에야 다시 붙었다.
 * 받는 쪽(listen_task)이 옛 연결에 kick 을 걸고 LT_WAIT_MS 까지 사라지길 기다린 뒤 새 연결을 시작한다.
 * 연결 루프는 select 틱(300ms)마다 kick 을 본다. 핸드셰이크 중인 옛 연결은 끊지 못한다(그때는 기다리다 그냥 진행). */
#define LT_MAX     (MAX_LINKS + 1)
#define LT_WAIT_MS 1000                       /* 기기는 TLS 가 4.5초쯤 넘으면 포기 — HS_WAIT_MS 와 합쳐도 그 안에 */
static portMUX_TYPE s_lt_mux = portMUX_INITIALIZER_UNLOCKED;
static struct {
    uint32_t ip;
    bool used;
    volatile bool kick;
} s_lt[LT_MAX];
static atomic_int s_hs_busy;                  /* 핸드셰이크 중인 연결 수(가스 요금 조회가 이때를 피한다) */
static atomic_int s_stk_link, s_stk_up;       /* 태스크 스택이 가장 적게 남았던 바이트(0 = 아직 모름) — 스택 크기 조정용 */

static void note_stack(atomic_int *slot)
{
    int v = (int)uxTaskGetStackHighWaterMark(NULL), cur = atomic_load(slot);
    if (cur == 0 || v < cur) {
        atomic_store(slot, v);
    }
}

static void hs_end(bool *open, bool *held)
{
    if (!*open) {
        return;
    }
    *open = false;
    atomic_fetch_sub(&s_hs_busy, 1);
    if (*held) {
        *held = false;
        xSemaphoreGive(s_hs_mx);
    }
}

bool hub_proxy_handshaking(void) { return atomic_load(&s_hs_busy) > 0; }

/* ---------------------------------------------------------------- 기기 TLS 기록(진단)
 * 기기가 보낸 ClientHello 를 엿봐(MSG_PEEK — TLS 가 읽을 바이트는 그대로 둔다) 제안한 판·암호 방식·확장을 적어 두고,
 * 허브가 고른 판·암호 방식과 걸린 시간을 붙인다. 기기(IP 끝자리)마다 마지막 한 번. GET /api/v1/bootlog?part=tls.
 * TLS 라이브러리를 바꿀 때(2026-11-28 wolfSSL → BearSSL) 기기가 실제로 무엇을 쓰는지 보려고. */
#define TLS_SEEN_N  4
#define TLS_SUITES  40
#define TLS_EXTS    20
#define TLS_GROUPS  12
typedef struct {
    uint8_t dev;                              /* IP 끝자리, 0 = 빈 칸 */
    uint8_t nsuite, next, ngrp, ncomp, sidlen;
    uint16_t rec_ver, hello_ver;
    uint16_t suites[TLS_SUITES], exts[TLS_EXTS], grps[TLS_GROUPS];
    uint16_t peek;                            /* 엿본 바이트 수(0 = 못 봄) */
    int32_t result;                           /* >0 핸드셰이크 ms, <0 TLS 오류(hub_tls_handshake 값) */
    char ver[12], cipher[40];
    uint32_t up_s, count;
} tls_seen_t;
static tls_seen_t s_tls[TLS_SEEN_N];
static portMUX_TYPE s_tls_mux = portMUX_INITIALIZER_UNLOCKED;

static tls_seen_t *tls_slot(uint8_t dev)
{
    tls_seen_t *free_t = NULL, *old = &s_tls[0];
    for (int i = 0; i < TLS_SEEN_N; i++) {
        if (s_tls[i].dev == dev) {
            return &s_tls[i];
        }
        if (!s_tls[i].dev && !free_t) {
            free_t = &s_tls[i];
        }
        if (s_tls[i].up_s < old->up_s) {
            old = &s_tls[i];
        }
    }
    return free_t ? free_t : old;
}

static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }

/* ClientHello 를 엿봐 t 에 채운다. 기다림은 짧게(기기 TLS 시간 예산을 쓰지 않게): 최대 약 1초 */
static void tls_peek_hello(int fd, uint8_t *b, int cap, tls_seen_t *t)
{
    int n = 0;
    for (int i = 0; i < 20; i++) {
        n = recv(fd, b, cap, MSG_PEEK | MSG_DONTWAIT);
        if (n >= 5 && n >= 5 + be16(b + 3)) {
            break;                            /* 레코드 한 개가 다 왔다 */
        }
        if (n >= cap) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (n < 0) {
        n = 0;
    }
    t->peek = (uint16_t)n;
    if (n < 5 + 4 + 2 + 32 + 1 || b[0] != 0x16 || b[5] != 0x01) {
        return;                               /* 핸드셰이크·ClientHello 가 아님 */
    }
    int end = 5 + be16(b + 3);
    if (end > n) {
        end = n;                              /* 잘린 만큼만 읽는다 */
    }
    t->rec_ver = be16(b + 1);
    int p = 9;
    t->hello_ver = be16(b + p);
    p += 2 + 32;
    t->sidlen = b[p];
    p += 1 + b[p];
    if (p + 2 > end) {
        return;
    }
    int cl = be16(b + p);
    p += 2;
    for (int i = 0; i + 1 < cl && p + i + 1 < end; i += 2) {
        if (t->nsuite < TLS_SUITES) {
            t->suites[t->nsuite++] = be16(b + p + i);
        }
    }
    p += cl;
    if (p >= end) {
        return;
    }
    t->ncomp = b[p];
    p += 1 + b[p];
    if (p + 2 > end) {
        return;
    }
    int el = be16(b + p), ee;
    p += 2;
    ee = p + el < end ? p + el : end;
    while (p + 4 <= ee) {
        uint16_t ty = be16(b + p), len = be16(b + p + 2);
        if (t->next < TLS_EXTS) {
            t->exts[t->next++] = ty;
        }
        if (ty == 10 && p + 6 <= ee) {        /* supported_groups (elliptic_curves) */
            int gl = be16(b + p + 4);
            for (int i = 0; i + 1 < gl && p + 6 + i + 1 < ee && t->ngrp < TLS_GROUPS; i += 2) {
                t->grps[t->ngrp++] = be16(b + p + 6 + i);
            }
        }
        p += 4 + len;
    }
}

static void tls_note(int fd, uint8_t dev, uint8_t *buf, int cap)
{
    tls_seen_t t = { .dev = dev };
    tls_peek_hello(fd, buf, cap, &t);
    taskENTER_CRITICAL(&s_tls_mux);
    tls_seen_t *slot = tls_slot(dev);
    uint32_t count = slot->dev == dev ? slot->count : 0;
    *slot = t;
    slot->count = count + 1;
    slot->up_s = (uint32_t)(esp_timer_get_time() / 1000000);
    taskEXIT_CRITICAL(&s_tls_mux);
}

static void tls_result(uint8_t dev, int32_t result, const char *ver, const char *cipher)
{
    taskENTER_CRITICAL(&s_tls_mux);
    for (int i = 0; i < TLS_SEEN_N; i++) {
        if (s_tls[i].dev == dev) {
            s_tls[i].result = result;
            snprintf(s_tls[i].ver, sizeof(s_tls[i].ver), "%s", ver ? ver : "");
            snprintf(s_tls[i].cipher, sizeof(s_tls[i].cipher), "%s", cipher ? cipher : "");
            break;
        }
    }
    taskEXIT_CRITICAL(&s_tls_mux);
}

void hub_proxy_tls_text(httpd_req_t *req)
{
    tls_seen_t c[TLS_SEEN_N];
    taskENTER_CRITICAL(&s_tls_mux);
    memcpy(c, s_tls, sizeof(c));
    taskEXIT_CRITICAL(&s_tls_mux);
    char line[200];
    httpd_resp_sendstr_chunk(req, "== device TLS (last ClientHello per device) ==\n");
    for (int i = 0; i < TLS_SEEN_N; i++) {
        tls_seen_t *t = &c[i];
        if (!t->dev) {
            continue;
        }
        snprintf(line, sizeof(line), "dev .%u  count=%lu  at up_s=%lu  peek=%uB  record=0x%04x  hello=0x%04x  sid=%u  comp=%u\n",
                 t->dev, (unsigned long)t->count, (unsigned long)t->up_s, t->peek, t->rec_ver, t->hello_ver, t->sidlen, t->ncomp);
        httpd_resp_sendstr_chunk(req, line);
        snprintf(line, sizeof(line), "  chosen: %s %s  result=%ld%s\n", t->ver[0] ? t->ver : "-", t->cipher[0] ? t->cipher : "-",
                 (long)t->result, t->result > 0 ? "ms" : t->result < 0 ? " (TLS error)" : "");
        httpd_resp_sendstr_chunk(req, line);
        int k = snprintf(line, sizeof(line), "  suites(%u):", t->nsuite);
        for (int j = 0; j < t->nsuite; j++) {
            if (k > (int)sizeof(line) - 8) {
                httpd_resp_sendstr_chunk(req, line);
                k = snprintf(line, sizeof(line), "\n   ");
            }
            k += snprintf(line + k, sizeof(line) - (size_t)k, " %04x", t->suites[j]);
        }
        snprintf(line + k, sizeof(line) - (size_t)k, "\n");
        httpd_resp_sendstr_chunk(req, line);
        k = snprintf(line, sizeof(line), "  exts(%u):", t->next);
        for (int j = 0; j < t->next; j++) {
            k += snprintf(line + k, sizeof(line) - (size_t)k, " %u", t->exts[j]);
        }
        k += snprintf(line + k, sizeof(line) - (size_t)k, "\n  groups(%u):", t->ngrp);
        for (int j = 0; j < t->ngrp && k < (int)sizeof(line) - 8; j++) {
            k += snprintf(line + k, sizeof(line) - (size_t)k, " %04x", t->grps[j]);
        }
        snprintf(line + k, sizeof(line) - (size_t)k, "\n");
        httpd_resp_sendstr_chunk(req, line);
    }
}

static int lt_add(uint32_t ip)
{
    int i, got = -1;
    taskENTER_CRITICAL(&s_lt_mux);
    for (i = 0; i < LT_MAX; i++) {
        if (!s_lt[i].used) {
            s_lt[i].used = true;
            s_lt[i].ip = ip;
            s_lt[i].kick = false;
            got = i;
            break;
        }
    }
    taskEXIT_CRITICAL(&s_lt_mux);
    return got;
}

static void lt_del(int i)
{
    if (i < 0) {
        return;
    }
    taskENTER_CRITICAL(&s_lt_mux);
    s_lt[i].used = false;
    s_lt[i].kick = false;
    taskEXIT_CRITICAL(&s_lt_mux);
}

static bool lt_kicked(int i) { return i >= 0 && s_lt[i].kick; }

/* ip 의 연결 수. kick=true 면 그 연결들에 닫으라고 표시한다 */
static int lt_ip(uint32_t ip, bool kick)
{
    int n = 0;
    taskENTER_CRITICAL(&s_lt_mux);
    for (int i = 0; i < LT_MAX; i++) {
        if (s_lt[i].used && s_lt[i].ip == ip) {
            if (kick) {
                s_lt[i].kick = true;
            }
            n++;
        }
    }
    taskEXIT_CRITICAL(&s_lt_mux);
    return n;
}

void hub_proxy_stack_free(int *link, int *up)
{
    if (link) *link = atomic_load(&s_stk_link);
    if (up) *up = atomic_load(&s_stk_up);
}
#define RELAY_READ_SEC 10                    /* 중계 중 한 번 읽기의 최대 대기(레코드 일부만 오고 멈추면 끊음) */
static volatile uint8_t s_mode = HUB_MODE_PROXY;
static volatile uint32_t s_mode_gen;          /* 모드가 바뀔 때마다 +1 → 지금 연결들이 알아채고 닫음 */

uint8_t hub_proxy_mode(void) { return s_mode; }

/* ---- 자동 폴백: 프록시 모드인데 린나이 클라우드에 닿지 않으면 그동안만 단독처럼 기기를 직접 받는다 ----
 * 들어가기: 클라우드 쪽 연결이 FB_FAILS 번 연달아 실패하면(기기는 실패할 때마다 몇 초 뒤 다시 붙으므로 20~40초).
 *           그 실패한 연결부터 바로 허브가 받아 준다(기기가 한 번 더 붙기를 기다리지 않는다).
 * 나오기  : 폴백 중에는 주기적으로 클라우드의 포트를 두드려 보고, 두 번 연달아 열리면 연결을 끊어 기기가 프록시로
 *           다시 붙게 한다. 돌아갔다가 또 실패하면 두드리는 간격을 두 배씩(최대 FB_PROBE_MAX_S) 늘려 들락거림을 줄인다.
 * 폴백 중에는 린나이 앱에서 기기가 보이지 않는다(단독 모드와 같다). 스마트홈 쪽 제어는 그대로 된다. */
#define FB_FAILS        2
#define FB_PROBE_S      60
#define FB_PROBE_MAX_S  600
static volatile uint8_t s_fb_on = 1;          /* 자동 폴백 켬(NVS "proxy"/"fb", 기본 켬) */
static volatile bool s_fb_active;             /* 지금 폴백 중 */
static volatile uint8_t s_up_fails;           /* 클라우드 쪽 연결 연속 실패 횟수 */
/* 실패한 까닭(상태 글에 그대로 보인다). 0 = 모름 */
enum { FB_WHY_WIFI = 1,      /* 집 Wi-Fi 가 안 붙어 있음 */
       FB_WHY_CONNECT,       /* 서버에 TCP 연결이 안 됨(인터넷 끊김·서버 죽음·막힘) */
       FB_WHY_TLS,           /* 연결은 되는데 보안 연결(TLS·인증서) 실패 */
       FB_WHY_REFUSED,       /* 서버가 기기의 로그인(MQTT CONNECT)을 거절 — s_fb_rc 에 거절 코드 */
       FB_WHY_NOREPLY,       /* 로그인에 답이 없음 */
       FB_WHY_CLOSED,        /* 로그인을 받아 주기 전에 서버가 끊음 */
       FB_WHY_DNS };         /* 서버 주소를 못 알아냄(DNS 가 답하지 않음) */
static volatile uint8_t s_fb_why, s_fb_rc;
static atomic_int s_up_ok_links;              /* 서버가 로그인을 받아 준 채 이어져 있는 연결 수 */
#define ACCEPT_WAIT_S   15                    /* 기기의 로그인을 넘긴 뒤 이만큼 답이 없으면 실패로 본다 */
#define PROBE_MIN_FREE  40000                 /* 폴백 중 서버 확인(TLS 한 번)을 시작해도 되는 남은 힙 */
static volatile uint16_t s_fb_probe_s = FB_PROBE_S;
static int64_t s_fb_since_us;
static volatile uint32_t s_fb_since_t;        /* 폴백이 시작된 시각(유닉스 초, 시계가 안 맞았으면 0) */
static volatile uint32_t s_fb_epoch;         /* 폴백에 들어갈 때마다 +1 — 옛 두드리기 태스크가 알아채고 끝남 */
static SemaphoreHandle_t s_fb_mx;
static volatile uint8_t s_test_block;         /* 시험(재부팅하면 풀림): 1 = 클라우드에 닿지 않는 것처럼, 2 = 서버가 로그인을 거절하는 것처럼 */

/* 폴백을 실제로 시험하려는 것(GET /api/v1/bootlog?cloudblock=1|0). 켜면 지금 연결도 끊어 기기가 다시 붙게 한다. */
void hub_proxy_test_block(int on)
{
    on = on == 1 || on == 2 ? on : 0;
    if (on != s_test_block) {
        s_test_block = (uint8_t)on;
        ESP_LOGW(TAG, "시험: 클라우드 막기 %s", on ? "켬" : "끔");
        if (on) {
            s_mode_gen++;
        }
    }
}
bool hub_proxy_test_blocked(void) { return s_test_block != 0; }

bool hub_proxy_local(void) { return s_mode == HUB_MODE_STANDALONE || s_fb_active; }
bool hub_proxy_fallback(void) { return s_fb_active; }
bool hub_proxy_fallback_on(void) { return s_fb_on != 0; }

uint32_t hub_proxy_fallback_since(void) { return s_fb_active ? s_fb_since_t : 0; }

void hub_proxy_send_mode(void)
{
    uint32_t since = hub_proxy_fallback_since();
    bool fb = s_fb_active;
    uint8_t p[9] = { s_mode, fb ? 1 : 0, s_fb_on ? 1 : 0 };
    memcpy(p + 3, &since, 4);
    p[7] = fb ? s_fb_why : 0;                    /* 까닭(FB_WHY_*) */
    p[8] = fb ? s_fb_rc : 0;                     /* 로그인 거절 코드(까닭이 거절일 때) */
    hub_uplink_send(HUB_RK_CMD_MODE, p, sizeof(p));
}

/* 까닭을 사람 말로: 상태 글 "단독 모드 (18:25부터 <이 글>)" 에 들어간다. 드라이버·HA 통합도 같은 말을 쓴다 */
static void fb_why_text(char *out, size_t cap)
{
    switch (s_fb_why) {
    case FB_WHY_WIFI:    strlcpy(out, "집 Wi-Fi 끊김", cap); break;
    case FB_WHY_CONNECT: strlcpy(out, "린나이 서버 연결 안 됨", cap); break;
    case FB_WHY_TLS:     strlcpy(out, "린나이 서버 보안 연결 실패", cap); break;
    case FB_WHY_REFUSED: snprintf(out, cap, "린나이 서버 로그인 거절(코드 %d)", s_fb_rc); break;
    case FB_WHY_NOREPLY: strlcpy(out, "린나이 서버 로그인 응답 없음", cap); break;
    case FB_WHY_CLOSED:  strlcpy(out, "린나이 서버가 연결을 끊음", cap); break;
    case FB_WHY_DNS:     strlcpy(out, "린나이 서버 주소 조회 실패", cap); break;
    default:             strlcpy(out, "린나이 서버 접속 불가", cap); break;
    }
}

const char *hub_proxy_fallback_why(void)
{
    static const char *const n[] = { "", "wifi", "connect", "tls", "refused", "noreply", "closed", "dns" };
    uint8_t w = s_fb_active ? s_fb_why : 0;
    return w < sizeof(n) / sizeof(n[0]) ? n[w] : "";
}

/* "18:25" (오늘) 또는 "11/22 18:25" (다른 날). 시각을 모르면 빈 글 */
static void fb_since_text(char *out, size_t cap)
{
    out[0] = 0;
    time_t t = (time_t)s_fb_since_t, now = time(NULL);
    if (!t) {
        return;
    }
    struct tm a, b;
    localtime_r(&t, &a);
    localtime_r(&now, &b);
    if (a.tm_year == b.tm_year && a.tm_yday == b.tm_yday) {
        snprintf(out, cap, "%02d:%02d", a.tm_hour, a.tm_min);
    } else {
        snprintf(out, cap, "%d/%d %02d:%02d", a.tm_mon + 1, a.tm_mday, a.tm_hour, a.tm_min);
    }
}

/* ---------------------------------------------------------------- 클라우드 주소 조회
 * 허브 자신의 리졸버를 쓰지 않는다: lwIP 의 DNS 서버는 전역이고 허브 AP 가 자기 자신을 DNS 로 내놓아서,
 * 이름으로 찾으면 허브 DNS(rkiot.net → 허브)가 답할 수 있다. 그래서 집 Wi-Fi(STA) 쪽 DNS 에 직접 UDP 로 묻는다. */

/* server(네트워크 바이트 순서)에 host 의 A 레코드를 묻는다. 돌려주는 값 = 받은 주소 수(out 에 답의 순서대로 "a.b.c.d",
 * 최대 max 개). *ttl = 그 주소들의 TTL 중 가장 짧은 것(초). 답이 없거나 오류면 0. */
static int dns_query_a(uint32_t server, const char *host, char out[][16], int max, uint32_t *ttl)
{
    uint8_t q[300], r[512];
    uint16_t id = (uint16_t)esp_random();
    int n = 0;
    q[n++] = id >> 8; q[n++] = id & 0xff;
    q[n++] = 0x01; q[n++] = 0x00;                    /* 재귀 요청 */
    q[n++] = 0; q[n++] = 1;                          /* 질문 1개 */
    memset(q + n, 0, 6);
    n += 6;
    for (const char *p = host; *p;) {                /* www.rkiot.net → 3www5rkiot3net0 */
        const char *dot = strchr(p, '.');
        int l = dot ? (int)(dot - p) : (int)strlen(p);
        if (l <= 0 || l > 63 || n + l + 6 > (int)sizeof(q)) {
            return 0;
        }
        q[n++] = (uint8_t)l;
        memcpy(q + n, p, l);
        n += l;
        p += l + (dot ? 1 : 0);
    }
    q[n++] = 0;
    q[n++] = 0; q[n++] = 1;                          /* A */
    q[n++] = 0; q[n++] = 1;                          /* IN */

    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) {
        return 0;
    }
    struct timeval tv = { .tv_sec = 2 };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(53), .sin_addr.s_addr = server };
    int got = -1;
    if (sendto(s, q, n, 0, (struct sockaddr *)&a, sizeof(a)) == n) {
        got = recv(s, r, sizeof(r), 0);
    }
    close(s);
    if (got < 12 || ((r[0] << 8) | r[1]) != id || (r[3] & 0x0F) != 0) {
        return 0;                                    /* 응답 없음 / 다른 응답 / 오류 코드 */
    }
    int an = (r[6] << 8) | r[7];
    int pos = n;                                     /* 질문 부분은 우리가 보낸 것과 같다 */
    int found = 0;
    *ttl = 0xFFFFFFFFu;
    for (int i = 0; i < an && pos < got && found < max; i++) {
        if ((r[pos] & 0xC0) == 0xC0) {               /* 이름: 압축 포인터 */
            pos += 2;
        } else {
            while (pos < got && r[pos]) {
                pos += r[pos] + 1;
            }
            pos++;
        }
        if (pos + 10 > got) {
            break;
        }
        int type = (r[pos] << 8) | r[pos + 1], rdlen = (r[pos + 8] << 8) | r[pos + 9];
        uint32_t t = ((uint32_t)r[pos + 4] << 24) | ((uint32_t)r[pos + 5] << 16) | ((uint32_t)r[pos + 6] << 8) | r[pos + 7];
        pos += 10;
        if (type == 1 && rdlen == 4 && pos + 4 <= got) {
            snprintf(out[found++], 16, "%u.%u.%u.%u", r[pos], r[pos + 1], r[pos + 2], r[pos + 3]);
            if (t < *ttl) {
                *ttl = t;
            }
        }
        pos += rdlen;                                /* CNAME 등은 건너뜀 */
    }
    return found;
}

/* 클라우드 서버 이름을 집 Wi-Fi 쪽 DNS(DHCP 로 받은 DNS → 보조 → 공유기)로 조회해 주소 목록을 채운다.
 * 받아 둔 주소의 TTL 이 남아 있으면 그대로. TTL 이 지났는데 DNS 가 답하지 않으면 주소를 비운다(옛 주소를 계속 쓰지 않는다). */
static void resolve_up(void)
{
    if (!s_dns_mx) {
        return;
    }
    xSemaphoreTake(s_dns_mx, portMAX_DELAY);
    if (s_up.nip && esp_timer_get_time() < s_dns_exp) {
        xSemaphoreGive(s_dns_mx);
        return;
    }
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    uint32_t ap = hub_wifi_ap_ip(), cand[3] = { 0 };
    int nc = 0;
    esp_netif_dns_info_t d;
    for (int k = 0; sta && k < 2; k++) {
        if (esp_netif_get_dns_info(sta, k == 0 ? ESP_NETIF_DNS_MAIN : ESP_NETIF_DNS_BACKUP, &d) == ESP_OK &&
            d.ip.type == ESP_IPADDR_TYPE_V4 && d.ip.u_addr.ip4.addr && d.ip.u_addr.ip4.addr != ap) {
            cand[nc++] = d.ip.u_addr.ip4.addr;       /* 허브 자기 AP 주소면 빼고 */
        }
    }
    esp_netif_ip_info_t ip;
    if (sta && esp_netif_get_ip_info(sta, &ip) == ESP_OK && ip.gw.addr) {
        cand[nc++] = ip.gw.addr;                     /* 공유기(대개 DNS 중계도 함) */
    }
    char got[UP_IPS_MAX][16];
    uint32_t ttl = 0;
    int n = 0;
    for (int k = 0; k < nc && !n; k++) {
        n = dns_query_a(cand[k], s_up.host, got, UP_IPS_MAX, &ttl);
        if (n) {
            struct in_addr ia = { .s_addr = cand[k] };
            inet_ntoa_r(ia, s_dns_from, sizeof(s_dns_from));
        }
    }
    if (n) {
        uint32_t use = ttl < DNS_TTL_MIN_S ? DNS_TTL_MIN_S : ttl > DNS_TTL_MAX_S ? DNS_TTL_MAX_S : ttl;
        memcpy(s_up.ips, got, sizeof(got));
        s_up.nip = n;
        s_dns_exp = esp_timer_get_time() + (int64_t)use * 1000000;
        ESP_LOGI(TAG, "클라우드 주소 조회: %s = %s%s (주소 %d개, TTL %lu초 → %lu초 동안 씀, 집 DNS %s)", s_up.host, got[0],
                 n > 1 ? " 외" : "", n, (unsigned long)ttl, (unsigned long)use, s_dns_from);
    } else {
        if (s_up.nip) {
            ESP_LOGW(TAG, "클라우드 %s 조회 실패(DNS 후보 %d개) — 받아 둔 주소의 TTL 이 지나 주소를 비움", s_up.host, nc);
        }
        s_up.nip = 0;
        s_dns_exp = 0;
    }
    xSemaphoreGive(s_dns_mx);
}

/* 상태 API 용: 지금 쓰는 서버 주소들과 남은 TTL — {"host":"…","ips":["a.b.c.d",…],"ttl_left":초,"dns":"물어본 DNS"} */
void hub_proxy_up_json(char *out, size_t cap)
{
    int o = snprintf(out, cap, "{\"host\":\"%s\",\"ips\":[", s_up.host);
    int64_t left = 0;
    if (s_dns_mx) {
        xSemaphoreTake(s_dns_mx, portMAX_DELAY);
        for (int i = 0; i < s_up.nip && o < (int)cap; i++) {
            o += snprintf(out + o, cap - o, "%s\"%s\"", i ? "," : "", s_up.ips[i]);
        }
        left = s_up.nip ? (s_dns_exp - esp_timer_get_time()) / 1000000 : 0;
        xSemaphoreGive(s_dns_mx);
    }
    if (o < (int)cap) {
        snprintf(out + o, cap - o, "],\"ttl_left\":%ld,\"dns\":\"%s\"}", (long)(left > 0 ? left : 0), s_dns_from);
    }
}

static int tcp_connect(const char *ip, uint16_t port, int timeout_s);

/* 클라우드 서버에 TCP 로 붙는다: DNS 가 준 주소를 앞에서부터 차례로. 실패한 주소는 맨 뒤로 돌려 다음 연결이 되는
 * 주소부터 시작하게 한다(기기는 몇 초 넘게 기다려 주지 않는다). *no_addr = 주소가 없어서(DNS) 못 붙음. 실패 -1. */
static int up_connect(uint16_t port, int timeout_s, bool *no_addr)
{
    resolve_up();
    char ips[UP_IPS_MAX][16];
    xSemaphoreTake(s_dns_mx, portMAX_DELAY);
    int n = s_up.nip;
    memcpy(ips, s_up.ips, sizeof(ips));
    xSemaphoreGive(s_dns_mx);
    if (no_addr) {
        *no_addr = n == 0;
    }
    for (int i = 0; i < n; i++) {
        int fd = tcp_connect(ips[i], port, timeout_s);
        if (fd >= 0) {
            return fd;
        }
        ESP_LOGW(TAG, "클라우드 %s:%d 연결 안 됨%s", ips[i], port, i + 1 < n ? " — 다음 주소로" : "");
        xSemaphoreTake(s_dns_mx, portMAX_DELAY);
        if (s_up.nip > 1 && !strcmp(s_up.ips[0], ips[i])) {      /* 아직 맨 앞이면(그새 다시 조회되지 않았으면) 뒤로 */
            char t[16];
            memcpy(t, s_up.ips[0], 16);
            memmove(s_up.ips[0], s_up.ips[1], 16 * (s_up.nip - 1));
            memcpy(s_up.ips[s_up.nip - 1], t, 16);
        }
        xSemaphoreGive(s_dns_mx);
    }
    return -1;
}

static void mode_load(void)
{
    nvs_handle_t h;
    uint8_t m = HUB_MODE_PROXY;
    if (nvs_open("proxy", NVS_READWRITE, &h) == ESP_OK) {
        hs_get_u8(h, "proxy", "mode", &m);
        uint8_t fb = 1;
        hs_get_u8(h, "proxy", "fb", &fb);
        s_fb_on = fb ? 1 : 0;
        hs_erase(h, "boot");                         /* 예전 공용 부트스트랩 캐시(이제 기기별 bt########) */
        hs_erase(h, "up_ip");                        /* 예전에 저장해 두던 서버 주소(이제 DNS 답만 따른다) */
        nvs_close(h);
    }
    s_mode = m == HUB_MODE_STANDALONE ? HUB_MODE_STANDALONE : HUB_MODE_PROXY;
}

/* 허브가 만들어 저장해 둔 인증서를 hub_tls 에 넣는다. 없거나 못 읽으면 false(→ listen_task 가 먼저 만든다) */
static bool load_srv_key(void)
{
    nvs_handle_t h;
    bool ok = false;
    uint8_t *pem = malloc(PEM_MAX);
    size_t n = PEM_MAX;
    if (pem && nvs_open("proxy", NVS_READWRITE, &h) == ESP_OK) {
        if (hs_get_blob(h, "proxy", "pem", pem, &n) == ESP_OK && n > 0) {
            ok = hub_tls_srv_set_pem(pem, n);
            if (ok) {
                s_pem_len = n;
                ESP_LOGI(TAG, "기기용 인증서: 허브 자체 인증서 (%u바이트)", (unsigned)n);
            } else {
                ESP_LOGW(TAG, "저장된 인증서를 읽지 못함 — 새로 만듦");
            }
        }
        nvs_close(h);
    }
    if (pem) {
        memset(pem, 0, PEM_MAX);                     /* 개인키 사본 */
    }
    free(pem);
    return ok;
}

/* ---------------------------------------------------------------- 허브 자체 인증서
 * 기기는 서버 인증서를 검증하지 않는다(핀닝 없음, MITM 실험으로 확인) → 아무 자체 서명 인증서면 된다.
 * 펌웨어에 인증서·개인키를 넣지 않고, 허브가 처음(또는 초기화 뒤) 한 번 RSA-2048 키와 인증서를 만들어 저장한다.
 * 보일러 모듈이 TLS 1.1 이라 RSA 로(ECDSA 지원 불확실). 실측 3초 — listen_task 가 기기를 받기 전에 끝날 때까지 기다린다.
 * arg = 끝나면 알릴 세마포어. 큰 스택(8KB)이 잠깐만 필요해서 따로 태스크로 돌리고 끝나면 지운다. */
static void certgen_task(void *arg)
{
    int64_t t0 = esp_timer_get_time();
    mbedtls_pk_context key;
    mbedtls_x509write_cert crt;
    mbedtls_entropy_context ent;
    mbedtls_ctr_drbg_context rng;
    mbedtls_pk_init(&key);
    mbedtls_x509write_crt_init(&crt);
    mbedtls_entropy_init(&ent);
    mbedtls_ctr_drbg_init(&rng);
    char *pem = malloc(PEM_MAX);
    int r = pem ? 0 : -1;
    const char *pers = "lynnai-hub-cert";
    if (!r) r = mbedtls_ctr_drbg_seed(&rng, mbedtls_entropy_func, &ent, (const uint8_t *)pers, strlen(pers));
    if (!r) r = mbedtls_pk_setup(&key, mbedtls_pk_info_from_type(MBEDTLS_PK_RSA));
    if (!r) r = mbedtls_rsa_gen_key(mbedtls_pk_rsa(key), mbedtls_ctr_drbg_random, &rng, 2048, 65537);
    if (!r) {
        uint8_t serial[16];
        esp_fill_random(serial, sizeof(serial));
        serial[0] &= 0x7F;                           /* 양수 */
        mbedtls_x509write_crt_set_version(&crt, MBEDTLS_X509_CRT_VERSION_3);
        mbedtls_x509write_crt_set_md_alg(&crt, MBEDTLS_MD_SHA256);
        mbedtls_x509write_crt_set_subject_key(&crt, &key);
        mbedtls_x509write_crt_set_issuer_key(&crt, &key);
        r = mbedtls_x509write_crt_set_subject_name(&crt, "C=KR,O=rkiot,CN=rkiot.net");
        if (!r) r = mbedtls_x509write_crt_set_issuer_name(&crt, "C=KR,O=rkiot,CN=rkiot.net");
        if (!r) r = mbedtls_x509write_crt_set_serial_raw(&crt, serial, sizeof(serial));
        if (!r) r = mbedtls_x509write_crt_set_validity(&crt, "20240101000000", "20491231235959");
        if (!r) {
            mbedtls_x509_san_list n3 = { .node = { .type = MBEDTLS_X509_SAN_DNS_NAME,
                                                   .san.unstructured_name = { .p = (uint8_t *)"www.rkiot.net", .len = 13 } } };
            mbedtls_x509_san_list n2 = { .node = { .type = MBEDTLS_X509_SAN_DNS_NAME,
                                                   .san.unstructured_name = { .p = (uint8_t *)"*.rkiot.net", .len = 11 } },
                                         .next = &n3 };
            mbedtls_x509_san_list n1 = { .node = { .type = MBEDTLS_X509_SAN_DNS_NAME,
                                                   .san.unstructured_name = { .p = (uint8_t *)"rkiot.net", .len = 9 } },
                                         .next = &n2 };
            r = mbedtls_x509write_crt_set_subject_alternative_name(&crt, &n1);
        }
        if (!r) r = mbedtls_x509write_crt_pem(&crt, (uint8_t *)pem, PEM_MAX, mbedtls_ctr_drbg_random, &rng);
        if (!r) {
            size_t cl = strlen(pem);
            r = mbedtls_pk_write_key_pem(&key, (uint8_t *)pem + cl, PEM_MAX - cl);
        }
    }
    bool ok = false;
    size_t pl = 0;
    if (!r) {
        pl = strlen(pem);
        ok = hub_tls_srv_set_pem((const uint8_t *)pem, pl);   /* 읽혀 본 뒤에만 저장(새 연결부터 이 키, 연결 중인 세션은 옛 키) */
    }
    if (ok) {
        nvs_handle_t h;
        if (nvs_open("proxy", NVS_READWRITE, &h) == ESP_OK) {
            hs_set_blob(h, "pem", pem, pl);
            nvs_commit(h);
            nvs_close(h);
        }
        s_pem_len = pl;
        s_srv_ready = true;
        ESP_LOGW(TAG, "허브 자체 인증서 만듦 (RSA-2048, %u바이트, %lld초)", (unsigned)pl,
                 (long long)((esp_timer_get_time() - t0) / 1000000));
    } else {
        ESP_LOGE(TAG, "자체 인증서 만들기 실패(mbedtls -0x%04x)", (unsigned)-r);
    }
    mbedtls_x509write_crt_free(&crt);
    mbedtls_pk_free(&key);
    mbedtls_ctr_drbg_free(&rng);
    mbedtls_entropy_free(&ent);
    if (pem) {
        memset(pem, 0, PEM_MAX);
    }
    free(pem);
    xSemaphoreGive((SemaphoreHandle_t)arg);
    vTaskDelete(NULL);
}

/* '현재 상태' 한 줄 = 지금 실제로 어떻게 돌고 있나(스마트홈에 보내는 상태 글과 같은 말). 아래 선택(프록시/단독)은
 * 설정이라 자동 폴백으로 실제 동작이 바뀌어도 그대로다. 관리 화면 카드와 /admin/mode-now(값만 갱신)가 같이 쓴다.
 * data-m = 설정값(0 프록시 1 단독): 스마트홈에서 설정을 바꿨을 때 화면의 선택이 따라가게 */
void hub_proxy_now_html(char *o, size_t cap)
{
    char w[300];
    if (s_fb_active && s_mode == HUB_MODE_PROXY) {
        char since[24], why[72];
        fb_since_text(since, sizeof(since));
        fb_why_text(why, sizeof(why));
        snprintf(w, sizeof(w), "<div data-m=0>현재 상태: <b class=warn>단독 모드 (%s%s%s)</b></div>",
                 since, since[0] ? "부터 " : "", why);
    } else {
        snprintf(w, sizeof(w), "<div data-m=%d>현재 상태: <b>%s</b></div>",
                 s_mode == HUB_MODE_STANDALONE, s_mode == HUB_MODE_STANDALONE ? "단독 모드" : "프록시 모드");
    }
    strlcat(o, w, cap);
}

void hub_proxy_render(char *o, size_t cap)
{
    bool sa = s_mode == HUB_MODE_STANDALONE;
    strlcat(o, "<h2>동작 모드</h2><div class=card><form method=post action=/admin/mode id=modef><div id=mnow "
               "style='margin-bottom:10px'>", cap);
    hub_proxy_now_html(o, cap);
    strlcat(o, "</div>", cap);
    strlcat(o, sa ? "<label class=chk><input type=radio name=mode value=proxy> <b>프록시 모드</b></label>"
                  : "<label class=chk><input type=radio name=mode value=proxy checked> <b>프록시 모드</b></label>", cap);
    strlcat(o, "<p class=muted style='margin:2px 0 10px 26px'>린나이 클라우드로 중계합니다. 린나이 앱을 그대로 쓰면서 "
               "SmartThings 로도 제어합니다. 인터넷이 필요합니다.</p>", cap);
    strlcat(o, s_fb_on ? "<label class=chk style='margin:0 0 2px 26px'><input type=checkbox name=fb value=1 checked> "
                         "린나이 서버에 닿지 않으면 자동으로 단독 동작</label>"
                       : "<label class=chk style='margin:0 0 2px 26px'><input type=checkbox name=fb value=1> "
                         "린나이 서버에 닿지 않으면 자동으로 단독 동작</label>", cap);
    strlcat(o, "<p class=muted style='margin:2px 0 10px 50px'>인터넷이나 린나이 서버가 끊긴 동안에도 스마트홈에서 제어됩니다. "
               "다시 닿으면 스스로 프록시로 돌아갑니다(그동안 린나이 앱에서는 기기가 안 보입니다).</p>", cap);
    strlcat(o, sa ? "<label class=chk><input type=radio name=mode value=standalone checked> <b>단독 모드</b></label>"
                  : "<label class=chk><input type=radio name=mode value=standalone> <b>단독 모드</b></label>", cap);
    strlcat(o, "<p class=muted style='margin:2px 0 10px 26px'>클라우드 없이 허브가 직접 기기를 받습니다. 인터넷이 끊겨도 "
               "SmartThings 로 제어되지만, 린나이 앱으로는 보이지도 제어되지도 않습니다.</p>", cap);
    strlcat(o, "<button class=sv>저장</button></form>"
               /* 10초마다 현재 상태만 다시 받아 온다(스마트홈에서 바꾼 것·자동 폴백이 화면에 보이게). 폼을 건드리지
                * 않았으면 선택도 따라간다. 화면이 가려져 있으면 쉰다 */
               /* 저장하면 본문이 갈리고 이 스크립트가 다시 돈다 — 타이머는 하나만(_mnt) */
               "<script>(function(){var f=document.getElementById('modef'),t=0;"
               "f.addEventListener('change',function(){t=1});"
               "clearInterval(window._mnt);window._mnt=setInterval(function(){if(document.hidden)return;"
               "fetch('/admin/mode-now').then(function(r){return r.ok?r.text():''}).then(function(h){"
               "if(!h)return;var n=document.getElementById('mnow');if(!n)return;n.innerHTML=h;"
               "var d=n.firstChild,m=d&&d.getAttribute&&d.getAttribute('data-m');"
               "if(m!==null&&!t){var r=f.querySelector('input[name=mode][value='+(m==='1'?'standalone':'proxy')+']');"
               "if(r)r.checked=true}}).catch(function(){})},10000)})();</script></div>", cap);
}

/* 모드·자동 폴백 설정을 저장하고 적용한다. 바뀐 것이 없으면 아무것도 하지 않는다. 저장이 안 되면 바꾸지 않는다
 * (재부팅 후 되돌아가지 않게). */
static esp_err_t mode_set(uint8_t m, uint8_t fb)
{
    m = m == HUB_MODE_STANDALONE ? HUB_MODE_STANDALONE : HUB_MODE_PROXY;
    fb = fb ? 1 : 0;
    if (m == s_mode && fb == s_fb_on) {
        return ESP_OK;
    }
    nvs_handle_t h;
    esp_err_t e = nvs_open("proxy", NVS_READWRITE, &h);
    if (e != ESP_OK) {
        return e;
    }
    e = hs_set_u8(h, "mode", m);
    if (e == ESP_OK) {
        e = hs_set_u8(h, "fb", fb);
    }
    if (e == ESP_OK) {
        e = nvs_commit(h);
    }
    nvs_close(h);
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "동작 모드 저장 실패: %s", esp_err_to_name(e));
        return e;
    }
    bool relink = m != s_mode || (s_fb_active && (!fb || m == HUB_MODE_STANDALONE));
    if (m != s_mode) {
        ESP_LOGW(TAG, "동작 모드 → %s (연결 다시 맺음)", m ? "단독" : "프록시");
    }
    s_mode = m;
    s_fb_on = fb;
    s_up_fails = 0;
    s_fb_probe_s = FB_PROBE_S;
    if (s_fb_active && (!fb || m == HUB_MODE_STANDALONE)) {
        s_fb_active = false;                         /* 폴백을 껐거나 아예 단독으로 정함: 폴백 상태는 끝 */
    }
    if (relink) {
        s_mode_gen++;                                /* 지금 연결 끊기 → 기기가 다시 붙을 때 새 설정 */
    }
    hub_proxy_send_mode();
    return ESP_OK;
}

bool hub_proxy_apply(const char *form, char *msg, size_t msglen)
{
    char v[16], f[4];
    if (httpd_query_key_value(form, "mode", v, sizeof(v)) != ESP_OK ||
        (strcmp(v, "proxy") && strcmp(v, "standalone"))) {
        snprintf(msg, msglen, "잘못된 요청");
        return false;
    }
    uint8_t m = !strcmp(v, "standalone") ? HUB_MODE_STANDALONE : HUB_MODE_PROXY;
    uint8_t fb = httpd_query_key_value(form, "fb", f, sizeof(f)) == ESP_OK ? 1 : 0;   /* 체크 안 하면 항목이 안 온다 */
    if (m == s_mode && fb == s_fb_on) {
        snprintf(msg, msglen, "바뀐 것이 없습니다");
        return true;
    }
    bool mode_changed = m != s_mode;
    esp_err_t e = mode_set(m, fb);
    if (e != ESP_OK) {
        snprintf(msg, msglen, "저장하지 못했습니다(%s). 설정은 그대로입니다", esp_err_to_name(e));
        return false;
    }
    if (mode_changed) {
        snprintf(msg, msglen, "%s로 바꿨습니다. 기기가 다시 접속하면(수십 초) 적용됩니다", m ? "단독 모드" : "프록시 모드");
    } else {
        snprintf(msg, msglen, "자동 단독 동작을 %s", fb ? "켰습니다" : "껐습니다");
    }
    return true;
}

/* 스마트홈 쪽 요청("hub mode=proxy" · "hub mode=standalone" · "hub fallback=0|1", 앞의 "hub " 는 뗀 것) */
void hub_proxy_request(const char *text, int len)
{
    char t[32];
    if (len <= 0 || len >= (int)sizeof(t)) {
        return;
    }
    memcpy(t, text, len);
    t[len] = 0;
    uint8_t m = s_mode, fb = s_fb_on;
    if (!strcmp(t, "mode=proxy")) {
        m = HUB_MODE_PROXY;
    } else if (!strcmp(t, "mode=standalone")) {
        m = HUB_MODE_STANDALONE;
    } else if (!strcmp(t, "fallback=1")) {
        fb = 1;
    } else if (!strcmp(t, "fallback=0")) {
        fb = 0;
    } else {
        ESP_LOGW(TAG, "모르는 허브 요청: %s", t);
        return;
    }
    bool same = m == s_mode && fb == s_fb_on;
    if (mode_set(m, fb) != ESP_OK || same) {
        hub_proxy_send_mode();                       /* 안 바뀌었거나 저장 실패: 지금 값을 다시 알려 화면을 맞춘다 */
    }
}

/* 집 Wi-Fi IP 가 생길 때까지 최대 wait_s 초 기다린다(부팅 직후 기기가 먼저 붙는 경우). */
static bool sta_ready(int wait_s)
{
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    for (int i = 0; i < wait_s * 10; i++) {
        esp_netif_ip_info_t ip;
        if (sta && esp_netif_get_ip_info(sta, &ip) == ESP_OK && ip.ip.addr) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    return false;
}

/* 제한시간 있는 연결. lwIP 의 blocking connect 는 경로가 없으면 ~60초 매달려(실측) 웹서버까지 멈췄다. */
static int tcp_connect(const char *ip, uint16_t port, int timeout_s)
{
    if (!sta_ready(15)) {
        return -1;
    }
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) {
        return -1;
    }
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) };
    inet_aton(ip, &a.sin_addr);
    int fl = fcntl(s, F_GETFL, 0);
    fcntl(s, F_SETFL, fl | O_NONBLOCK);
    int r = connect(s, (struct sockaddr *)&a, sizeof(a));
    if (r < 0 && errno == EINPROGRESS) {
        fd_set w;
        FD_ZERO(&w);
        FD_SET(s, &w);
        struct timeval ct = { .tv_sec = 5 };
        int err = 0;
        socklen_t el = sizeof(err);
        if (select(s + 1, NULL, &w, NULL, &ct) == 1 && getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &el) == 0 && err == 0) {
            r = 0;
        }
    }
    if (r < 0) {
        close(s);
        return -1;
    }
    fcntl(s, F_SETFL, fl);
    struct timeval tv = { .tv_sec = timeout_s };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    return s;
}

static int peer_octet(int fd)
{
    struct sockaddr_storage a;
    socklen_t l = sizeof(a);
    if (getpeername(fd, (struct sockaddr *)&a, &l) < 0) {
        return -1;
    }
    if (a.ss_family == AF_INET) {
        return (int)(ntohl(((struct sockaddr_in *)&a)->sin_addr.s_addr) & 0xff);
    }
#if LWIP_IPV6
    if (a.ss_family == AF_INET6) {               /* 웹서버는 IPv6 겸용 소켓: IPv4-mapped 주소의 마지막 바이트 */
        return ((struct sockaddr_in6 *)&a)->sin6_addr.s6_addr[15];
    }
#endif
    return -1;
}

/* 상대 주소(IPv4, 네트워크 순서). IPv4-mapped IPv6 도 */
static uint32_t peer_ip(int fd)
{
    struct sockaddr_storage a;
    socklen_t l = sizeof(a);
    if (getpeername(fd, (struct sockaddr *)&a, &l) < 0) {
        return 0;
    }
    if (a.ss_family == AF_INET) {
        return ((struct sockaddr_in *)&a)->sin_addr.s_addr;
    }
#if LWIP_IPV6
    if (a.ss_family == AF_INET6) {              /* ::ffff:a.b.c.d (IPv4-mapped) 만 IPv4 로 본다 — 진짜 IPv6 는 0(모름) */
        static const uint8_t MAPPED[12] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff };
        const uint8_t *b = ((struct sockaddr_in6 *)&a)->sin6_addr.s6_addr;
        uint32_t v;
        if (memcmp(b, MAPPED, 12)) {
            return 0;
        }
        memcpy(&v, b + 12, 4);
        return v;
    }
#endif
    return 0;
}

void hub_proxy_relink(void)
{
    s_mode_gen++;                                    /* 연결 태스크들이 알아채고 닫는다 → 기기가 수 초 안에 다시 붙음 */
}

static const char *mqtt_name(uint8_t b0)
{
    static const char *const n[16] = { "?", "CONNECT", "CONNACK", "PUBLISH", "PUBACK", "?", "?", "?", "SUBSCRIBE",
                                       "SUBACK", "UNSUB", "UNSUBACK", "PINGREQ", "PINGRESP", "DISCONNECT", "?" };
    return n[b0 >> 4];
}

/* 한쪽에서 읽어 다른 쪽으로 쓴다. 음수면 연결 종료, 0 = 아직 넘길 데이터 없음(끊지 않는다).
 * 0 인 경우: 앱 데이터가 없는 TLS 기록(세션 티켓·키 갱신)만 왔거나, 기록이 반만 오고 RELAY_READ_SEC 가 지남 —
 * 읽은 조각은 TLS 쪽(hub_tls)이 갖고 있다가 나머지가 오면 잇는다. 지나가는 바이트는 hub_rinnai 가 엿본다(상태·패킷 경계). */
static int pump(hub_tls_t *from, hub_tls_t *to, const char *arrow, char *buf, int cap, hub_link_tap_t *tap, bool down)
{
    int n = hub_tls_read(from, buf, cap);
    if (n <= 0) {
        return n;                                   /* 0 = 아직 없음, 음수 = 끊김 */
    }
    if ((buf[0] >> 4) != 12 && (buf[0] >> 4) != 13) {          /* 핑은 로그 생략 */
        ESP_LOGI(TAG, "%s %s %d바이트", arrow, mqtt_name((uint8_t)buf[0]), n);
    }
    if (down) {
        hub_rinnai_tap_down(tap, (const uint8_t *)buf, n);
    } else {
        hub_rinnai_tap_up(tap, (const uint8_t *)buf, n);
    }
    return hub_tls_write(to, buf, n) == n ? n : -1;
}

/* ---------------------------------------------------------------- 단독 모드: 허브가 MQTT 상대 */

/* 기기 → 허브 패킷 하나에 답한다. 0 = 계속, -1 = 닫기 */
static int broker_reply(hub_tls_t *down, uint8_t b0, const uint8_t *p, int len)
{
    uint8_t r[2 + 2 + 16];
    int n = 0;
    switch (b0 >> 4) {
    case 1:                                         /* CONNECT → CONNACK(수락) */
        ESP_LOGI(TAG, "단독: CONNECT → CONNACK");
        r[n++] = 0x20; r[n++] = 2; r[n++] = 0; r[n++] = 0;
        break;
    case 3: {                                       /* PUBLISH: QoS1 이면 PUBACK, QoS2 면 PUBREC */
        int qos = (b0 >> 1) & 3;
        if (len >= 2) {                                 /* 기기가 올린 것(토픽 끝: inf/res/stg) — 프록시 로그와 같은 모양 */
            int tl0 = (p[0] << 8) | p[1];
            const uint8_t *tp = p + 2, *sl = NULL;
            for (int i = 0; i < tl0 && 2 + i < len; i++) {
                if (tp[i] == '/') {
                    sl = tp + i;
                }
            }
            int sn = sl ? (int)(tp + tl0 - sl) : 0;
            ESP_LOGI(TAG, "단독: 기기→허브 PUBLISH %.*s %d바이트", sn > 0 && sn < 8 ? sn : 0, sl ? (const char *)sl : "", len);
        }
        if (qos && len >= 2) {
            int tl = (p[0] << 8) | p[1];
            if (2 + tl + 2 <= len) {
                r[n++] = qos == 1 ? 0x40 : 0x50; r[n++] = 2; r[n++] = p[2 + tl]; r[n++] = p[3 + tl];
            }
        }
        break;
    }
    case 6:                                         /* PUBREL → PUBCOMP */
        if (len >= 2) {
            r[n++] = 0x70; r[n++] = 2; r[n++] = p[0]; r[n++] = p[1];
        }
        break;
    case 8: {                                       /* SUBSCRIBE → SUBACK(QoS1 까지 허용) */
        if (len < 2) {
            break;
        }
        uint8_t g[16];
        int ng = 0;
        for (int pos = 2; pos + 2 <= len && ng < 16;) {
            int tl = (p[pos] << 8) | p[pos + 1];
            pos += 2 + tl;
            if (pos >= len) {
                break;
            }
            uint8_t q = p[pos++];
            g[ng++] = q > 1 ? 1 : q;
        }
        ESP_LOGI(TAG, "단독: SUBSCRIBE %d개 → SUBACK", ng);
        r[n++] = 0x90; r[n++] = (uint8_t)(2 + ng); r[n++] = p[0]; r[n++] = p[1];
        memcpy(r + n, g, ng);
        n += ng;
        break;
    }
    case 10:                                        /* UNSUBSCRIBE → UNSUBACK */
        if (len >= 2) {
            r[n++] = 0xB0; r[n++] = 2; r[n++] = p[0]; r[n++] = p[1];
        }
        break;
    case 12:                                        /* PINGREQ → PINGRESP */
        r[n++] = 0xD0; r[n++] = 0;
        break;
    case 14:                                        /* DISCONNECT */
        return -1;
    default:                                        /* PUBACK 등(우리 명령에 대한 답): 받기만 */
        break;
    }
    return n && hub_tls_write(down, r, n) != n ? -1 : 0;
}

/* 단독 모드 연결 유지: 기기 바이트를 엿보고(hub_rinnai) 패킷마다 답하며, SmartThings 명령은 바로 써 넣는다.
 * 돌려주는 값 = closer(1 기기가 닫음, 3 유휴, 4 모드 바뀜, 6 같은 기기가 다시 붙음, 0 오류) */
static int broker_loop(hub_tls_t *down, int fd, char *buf, hub_link_tap_t *tap, uint32_t gen, int lt)
{
    uint8_t *acc = malloc(2048);
    int an = 0, closer = 0;
    int64_t last_io = esp_timer_get_time();
    if (!acc) {
        return 0;
    }
    for (;;) {
        if (s_mode_gen != gen) {
            closer = 4;
            break;
        }
        if (lt_kicked(lt)) {
            closer = 6;
            break;
        }
        int cn;
        while ((cn = hub_rinnai_take_cmd(tap, (uint8_t *)buf, 2048)) > 0) {
            if (hub_tls_write(down, buf, cn) != cn) {
                closer = 1;
                goto out;
            }
            ESP_LOGI(TAG, "기기로 보냄 %d바이트 (단독: 상태 요청·시간·SmartThings 명령)", cn);
        }
        if (!hub_tls_pending(down)) {
            fd_set rd;
            FD_ZERO(&rd);
            FD_SET(fd, &rd);
            struct timeval tick = { .tv_sec = 0, .tv_usec = 300000 };
            int r = select(fd + 1, &rd, NULL, NULL, &tick);
            if (r < 0) {
                break;
            }
            if (r == 0) {
                if (esp_timer_get_time() - last_io > (int64_t)IDLE_SEC * 1000000) {
                    closer = 3;
                    break;
                }
                continue;
            }
        }
        int n = hub_tls_read(down, acc + an, 2048 - an);
        if (n <= 0) {
            if (n == 0) {
                continue;                            /* 기록이 반만 왔거나 앱 데이터 없는 기록 — 끊지 않고 다음 바퀴(유휴 감시는 그대로) */
            }
            closer = 1;
            break;
        }
        last_io = esp_timer_get_time();
        hub_rinnai_tap_down(tap, acc + an, n);       /* 상태 엿보기(프록시 모드와 같은 길) */
        an += n;
        int off = 0;
        for (;;) {                                   /* 다 모인 패킷마다 답 */
            if (an - off < 2) {
                break;
            }
            int rl = 0, mul = 1, i = 1;
            bool done = false;
            while (i <= 4 && off + i < an) {
                uint8_t b = acc[off + i++];
                rl += (b & 0x7F) * mul;
                mul *= 128;
                if (!(b & 0x80)) {
                    done = true;
                    break;
                }
            }
            if (!done) {
                if (i > 4) {
                    goto out;                        /* 길이 필드가 깨짐 */
                }
                break;                               /* 더 받아야 함 */
            }
            if (off + i + rl > an) {
                break;
            }
            if (broker_reply(down, acc[off], acc + off + i, rl) < 0) {
                closer = 1;
                goto out;
            }
            off += i + rl;
        }
        memmove(acc, acc + off, an - off);
        an -= off;
        if (an >= 2048) {
            ESP_LOGW(TAG, "단독: 너무 큰 패킷 — 닫음");
            break;
        }
    }
out:
    free(acc);
    return closer;
}

/* 폴백 중: 클라우드가 다시 열렸는지 두드려 본다(TCP 만 — 메모리를 거의 안 쓴다). 두 번 연달아 열리면 프록시로 돌아간다. */
/* 클라우드 쪽 연결(TCP+TLS)을 보일러 쪽 TLS 와 '동시에' 진행한다.
 * 순서대로 하면 보일러 TLS(~4초) 뒤 클라우드 TLS(~4.5초)가 이어져, 보일러가 CONNECT 후
 * CONNACK 을 못 받고 끊는다(실측: CONNECT 0.1초 뒤 Wi-Fi 해제). */
typedef struct {
    int fd;
    hub_tls_t *ssl;
    bool ok;
    bool quiet;                 /* 폴백 중 서버 확인용: 이벤트·경고를 남기지 않는다 */
    uint8_t why;                /* 실패한 까닭(FB_WHY_WIFI/CONNECT/TLS) */
    int dev;                    /* 기기 IP 끝자리(이벤트용) */
    SemaphoreHandle_t done;
} up_job_t;

static void up_task(void *arg);

/* 폴백 중: 린나이 서버에 보안 연결(TLS)까지 되는지 한 번 해 본다. 1 = 됨, 0 = 안 됨(*why 에 까닭), -1 = 지금은 못 해 봄.
 * 포트만 두드리면 "포트는 열리는데 보안 연결이 안 되는" 서버 때문에 프록시로 돌아갔다 다시 폴백하기를 되풀이한다.
 * 기기 연결의 핸드셰이크와 겹치지 않게 같은 차례표(s_hs_mx)를 쓰고, 힙이 빠듯하면 미룬다. */
static int probe_cloud(uint8_t *why)
{
    if (atomic_load(&s_hs_busy) > 0 || esp_get_free_heap_size() < PROBE_MIN_FREE) {
        return -1;
    }
    if (s_hs_mx && xSemaphoreTake(s_hs_mx, pdMS_TO_TICKS(HS_WAIT_MS)) != pdTRUE) {
        return -1;
    }
    atomic_fetch_add(&s_hs_busy, 1);
    int r = -1;
    up_job_t *j = calloc(1, sizeof(*j));
    if (j) {
        j->fd = -1;
        j->quiet = true;
        j->done = xSemaphoreCreateBinary();
        if (j->done && xTaskCreate(up_task, "hub_up", UP_STACK, j, 4, NULL) == pdPASS) {
            xSemaphoreTake(j->done, portMAX_DELAY);
            r = j->ok ? 1 : 0;
            *why = j->why;
            if (j->ssl) {
                hub_tls_free(j->ssl);
            }
            if (j->fd >= 0) {
                close(j->fd);
            }
        }
        if (j->done) {
            vSemaphoreDelete(j->done);
        }
        free(j);
    }
    atomic_fetch_sub(&s_hs_busy, 1);
    if (s_hs_mx) {
        xSemaphoreGive(s_hs_mx);
    }
    return r;
}

static void fb_probe_task(void *arg)
{
    uint32_t epoch = (uint32_t)(uintptr_t)arg;
    int ok = 0;
    for (;;) {
        int wait = ok ? 10 : s_fb_probe_s;
        for (int i = 0; i < wait && s_fb_active && s_fb_epoch == epoch; i++) {
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
        if (!s_fb_active || s_fb_epoch != epoch) {   /* 설정이 바뀌어 폴백이 끝났거나, 새로 시작된 폴백의 태스크가 따로 있다 */
            break;
        }
        uint8_t why = 0;
        int r = probe_cloud(&why);
        if (r < 0) {                                 /* 지금은 확인할 형편이 아님(기기가 붙는 중·메모리) — 조금 뒤에 */
            for (int i = 0; i < 10 && s_fb_active && s_fb_epoch == epoch; i++) {
                vTaskDelay(pdMS_TO_TICKS(1000));
            }
            continue;
        }
        if (r == 0) {
            ok = 0;
            /* 까닭이 달라졌으면(예: Wi-Fi 는 돌아왔는데 서버가 안 됨) 상태 글도 바꾼다. 로그인 단계의 까닭은
             * 여기서 확인할 수 없으므로(기기의 로그인 정보가 필요) 연결·보안 연결 단계가 실패할 때만 덮는다 */
            if (why && why != s_fb_why && s_fb_active && s_fb_epoch == epoch) {
                s_fb_why = why;
                s_fb_rc = 0;
                hub_proxy_send_mode();
            }
            continue;
        }
        if (++ok < 2) {
            continue;
        }
        xSemaphoreTake(s_fb_mx, portMAX_DELAY);
        bool left = s_fb_active && s_fb_epoch == epoch;
        if (left) {
            s_fb_active = false;
            s_up_fails = 0;
            s_fb_probe_s = s_fb_probe_s * 2 > FB_PROBE_MAX_S ? FB_PROBE_MAX_S : s_fb_probe_s * 2;   /* 또 실패하면 더 천천히 */
            s_mode_gen++;                            /* 허브가 직접 받던 연결을 끊는다 → 기기가 프록시로 다시 붙음 */
        }
        xSemaphoreGive(s_fb_mx);
        if (left) {
            ESP_LOGW(TAG, "폴백 끝: 린나이 서버가 다시 열림(%d분 만에) — 프록시로 돌아감",
                     (int)((esp_timer_get_time() - s_fb_since_us) / 60000000));
            hub_proxy_send_mode();
        }
        break;
    }
    vTaskDelete(NULL);
}

/* 모드·폴백이 바뀌어 연결들을 끊을 때 한꺼번에 끊지 않는다: 기기들이 동시에 다시 붙으면 TLS 핸드셰이크 네 개
 * (기기 쪽 둘 + 클라우드 쪽 둘)가 겹쳐 남은 힙이 몇 KB 까지 내려간다(실측 2.7KB). 먼저 온 연결은 바로, 다음부터는
 * REGEN_GAP_S 초씩 늦춰 닫는다. 기다리는 동안 그 기기는 아직 붙어 있다고 여기므로 손해가 없다. */
#define REGEN_GAP_S 6
static int64_t s_regen_next_us;

static void regen_wait(void)
{
    int64_t wait = 0;
    if (s_fb_mx) {
        xSemaphoreTake(s_fb_mx, portMAX_DELAY);
        int64_t now = esp_timer_get_time();
        if (s_regen_next_us > now) {
            wait = s_regen_next_us - now;
        }
        s_regen_next_us = (s_regen_next_us > now ? s_regen_next_us : now) + (int64_t)REGEN_GAP_S * 1000000;
        xSemaphoreGive(s_fb_mx);
    }
    if (wait > 0) {
        vTaskDelay(pdMS_TO_TICKS(wait / 1000));
    }
}

/* 클라우드 쪽이 실패했을 때 부른다(연결·보안 연결 실패, 또는 로그인을 받아 주지 않음). why = FB_WHY_*, rc = 거절 코드.
 * 이 연결을 허브가 직접 받아야 하면(폴백 시작 또는 이미 폴백 중) true. */
static bool fb_on_up_fail(uint8_t why, uint8_t rc)
{
    if (s_mode != HUB_MODE_PROXY || !s_fb_on || !s_fb_mx) {
        return false;
    }
    bool local = false, entered = false;
    xSemaphoreTake(s_fb_mx, portMAX_DELAY);
    if (s_fb_active) {
        local = true;                                /* 다른 연결이 먼저 폴백을 시작함 */
    } else if (++s_up_fails >= FB_FAILS) {
        s_fb_why = why;
        s_fb_rc = rc;
        s_fb_active = true;
        s_fb_since_us = esp_timer_get_time();
        s_fb_since_t = time(NULL) > 1704067200 ? (uint32_t)time(NULL) : 0;   /* 2024-01-01 이전이면 시계가 아직 안 맞은 것 */
        uint32_t epoch = ++s_fb_epoch;
        s_mode_gen++;                                /* 아직 중계 중인 다른 연결이 있으면 끊어 같은 방식으로 다시 받는다 */
        if (xTaskCreate(fb_probe_task, "hub_fb", 4096, (void *)(uintptr_t)epoch, 3, NULL) != pdPASS) {
            ESP_LOGE(TAG, "폴백 확인 작업 생성 실패 — 프록시로 스스로 돌아가지 못한다(동작 모드를 다시 저장하면 됨)");
        }
        local = entered = true;
    }
    xSemaphoreGive(s_fb_mx);
    if (entered) {
        char why_t[72];
        fb_why_text(why_t, sizeof(why_t));
        ESP_LOGW(TAG, "폴백 시작: %d번 연달아 실패(%s) — 허브가 기기를 직접 받는다(%d초마다 다시 확인)",
                 FB_FAILS, why_t, (int)s_fb_probe_s);
        hub_proxy_send_mode();
    }
    return local;
}


/* 우선순위는 link_task(5)보다 낮게(4): 각방 모듈은 TLS 가 ~4.5초를 넘으면 포기하므로(실측 4.87초 실패,
 * 4.15초 성공) 기기 쪽 핸드셰이크가 CPU 를 먼저 쓰고, 클라우드 쪽은 그 틈에 진행한다. */
static void up_task(void *arg)
{
    up_job_t *j = arg;
    bool sta = sta_ready(j->quiet ? 1 : 15), no_addr = false;
    j->fd = s_test_block == 1 || !sta ? -1 : up_connect(MQTT_PORT, j->quiet ? 5 : 10, &no_addr);
    j->ssl = j->fd >= 0 ? hub_tls_cloud_new(j->fd) : NULL;
    if (!j->ssl) {
        j->why = !sta ? FB_WHY_WIFI : no_addr ? FB_WHY_DNS : FB_WHY_CONNECT;
        if (!j->quiet) {
            ESP_LOGW(TAG, "클라우드 연결 실패 (%s)", !sta ? "집 Wi-Fi 가 안 붙어 있음"
                                                   : no_addr ? "서버 주소 조회(DNS) 실패" : "인터넷·린나이 서버 확인");
            hub_event(EV_LINK_CLOUD_TLS, NULL, j->dev, -2);
        }
    } else {
        /* 체인(사설 CA)에 더해 서버 이름(CLOUD_CN)까지 고정, SNI = 접속 이름 — hub_tls_cli_init 에서 정함 */
        int64_t t0 = esp_log_timestamp();
        int hr = hub_tls_handshake(j->ssl);
        if (hr == 0) {
            j->ok = true;
            if (!j->quiet) {
                ESP_LOGI(TAG, "클라우드 쪽 TLS 성공: %s / %s (%lld ms)", hub_tls_version(j->ssl), hub_tls_cipher(j->ssl),
                         (long long)(esp_log_timestamp() - t0));
                hub_event(EV_LINK_CLOUD_TLS, NULL, j->dev, (int32_t)(esp_log_timestamp() - t0));
            }
        } else {
            j->why = FB_WHY_TLS;
            ESP_LOGW(TAG, "클라우드 쪽 TLS 실패: %s0x%04x", hr < 0 ? "-" : "", (unsigned)(hr < 0 ? -hr : hr));
            if (!j->quiet) {
                hub_event(EV_LINK_CLOUD_TLS, NULL, j->dev, hr < 0 ? hr : -1);
            }
        }
    }
    note_stack(&s_stk_up);
    xSemaphoreGive(j->done);
    vTaskDelete(NULL);
}

static void link_task(void *arg)
{
    int down_fd = (int)(intptr_t)arg, up_fd = -1;
    hub_tls_t *down = NULL, *up = NULL;
    char *buf = malloc(2048);
    up_job_t *job = calloc(1, sizeof(*job));
    bool up_waited = false, accepted = false;       /* accepted = 서버가 이 기기의 로그인을 받아 줌 */
    int64_t t_login = 0;                            /* 기기의 로그인(CONNECT)을 서버로 넘긴 때 */
    uint8_t up_why = 0, up_rc = 0;
    int pn;
    int dev = peer_octet(down_fd), closer = 0;
    int lt = lt_add(peer_ip(down_fd));              /* 같은 기기의 다음 연결이 이 연결을 닫을 수 있게 */
    int64_t t_up = 0;
    hub_link_tap_t *tap = NULL;
    uint32_t gen = s_mode_gen;
    bool standalone = hub_proxy_local();             /* 단독 모드이거나 폴백 중: 허브가 직접 받는다 */
    /* 핸드셰이크 차례를 기다린다(위 HS_WAIT_MS 설명). 못 잡아도 진행한다 */
    bool hs_held = s_hs_mx && xSemaphoreTake(s_hs_mx, pdMS_TO_TICKS(HS_WAIT_MS)) == pdTRUE;
    bool hs_open = true;
    atomic_fetch_add(&s_hs_busy, 1);
    if (standalone) {
        free(job);                                  /* 단독: 클라우드 쪽 연결 없음 */
        job = NULL;
    }
    if (job) {
        job->fd = -1;
        job->dev = dev;
        job->done = xSemaphoreCreateBinary();
    }
    if (!standalone && (!job || !job->done || xTaskCreate(up_task, "hub_up", UP_STACK, job, 4, NULL) != pdPASS)) {
        ESP_LOGE(TAG, "클라우드 연결 작업 생성 실패");
        if (job && job->done) {
            vSemaphoreDelete(job->done);
        }
        free(job);
        job = NULL;
        goto done;
    }

    struct timeval tv = { .tv_sec = 30 };
    setsockopt(down_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    down = buf ? hub_tls_dev_new(down_fd) : NULL;
    if (!down) {
        ESP_LOGE(TAG, "메모리 부족으로 세션 생성 실패");
        goto done;
    }
    tls_note(down_fd, (uint8_t)dev, (uint8_t *)buf, 2048);   /* 기기가 제안한 판·암호 방식(진단) */
    int64_t t0 = esp_log_timestamp();
    int hr = hub_tls_handshake(down);
    if (hr != 0) {
        ESP_LOGW(TAG, "보일러 쪽 TLS 실패: %d", hr);
        hub_event(EV_LINK_DEV_TLS, NULL, dev, hr);
        tls_result((uint8_t)dev, hr, NULL, NULL);
        goto done;
    }
    ESP_LOGI(TAG, "보일러 쪽 TLS 성공: %s / %s (%lld ms)", hub_tls_version(down), hub_tls_cipher(down),
             (long long)(esp_log_timestamp() - t0));
    hub_event(EV_LINK_DEV_TLS, NULL, dev, (int32_t)(esp_log_timestamp() - t0));
    tls_result((uint8_t)dev, (int32_t)(esp_log_timestamp() - t0) > 0 ? (int32_t)(esp_log_timestamp() - t0) : 1,
               hub_tls_version(down), hub_tls_cipher(down));

    if (standalone) {
local:
        ESP_LOGI(TAG, "연결됨: 보일러(%s) <-> 허브(%s)", hub_tls_version(down), s_fb_active ? "폴백" : "단독 모드");
        hub_event(EV_LINK_UP, NULL, dev, 1);         /* b=1: 단독 */
        t_up = esp_timer_get_time();
        tv.tv_sec = RELAY_READ_SEC;
        setsockopt(down_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        note_stack(&s_stk_link);
        hs_end(&hs_open, &hs_held);
        tap = hub_rinnai_link_open(peer_ip(down_fd));
        closer = broker_loop(down, down_fd, buf, tap, gen, lt);
        goto out;
    }

    xSemaphoreTake(job->done, portMAX_DELAY);       /* 클라우드 쪽은 이미 같이 진행 중 */
    up_waited = true;
    note_stack(&s_stk_link);
    hs_end(&hs_open, &hs_held);                     /* 양쪽 핸드셰이크 끝 — 다음 연결 차례 */
    up_fd = job->fd;
    up = job->ssl;
    job->fd = -1;
    job->ssl = NULL;
    if (!job->ok) {
        if (!fb_on_up_fail(job->why, 0)) {
            goto done;
        }
        if (up) {                                    /* 실패한 클라우드 쪽 세션은 지금 치운다(직접 받는 동안 메모리를 잡고 있지 않게) */
            hub_tls_free(up);
            up = NULL;
        }
        if (up_fd >= 0) {
            close(up_fd);
            up_fd = -1;
        }
        gen = s_mode_gen;
        goto local;
    }
    /* 여기서는 아직 '성공'이 아니다: 서버가 기기의 로그인(CONNECT)을 받아 줘야(CONNACK 코드 0) 실패 횟수를 지운다.
     * 보안 연결까지는 되는데 로그인을 거절하거나 답이 없거나 바로 끊는 서버도 '닿지 않는 것'으로 센다. */
    ESP_LOGI(TAG, "연결됨: 보일러(%s) <-> 클라우드(%s)", hub_tls_version(down), hub_tls_version(up));
    hub_event(EV_LINK_UP, NULL, dev, 0);
    t_up = esp_timer_get_time();

    tv.tv_sec = RELAY_READ_SEC;                      /* select 뒤 읽기: TLS 레코드를 반만 보내고 멈추는 상대에 매달리지 않게 */
    setsockopt(down_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(up_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    tap = hub_rinnai_link_open(peer_ip(down_fd));
    int64_t last_io = esp_timer_get_time();
    for (;;) {
        if (s_mode_gen != gen) {                     /* 단독 모드로 바뀜 → 끊고 다시 받기 */
            closer = 4;
            break;
        }
        if (lt_kicked(lt)) {                         /* 같은 기기가 새로 붙음: 이 연결은 버려진 것 */
            closer = 6;
            break;
        }
        if (t_login && !accepted && esp_timer_get_time() - t_login > (int64_t)ACCEPT_WAIT_S * 1000000) {
            ESP_LOGW(TAG, "서버가 로그인에 %d초째 답이 없음 — 닫음", ACCEPT_WAIT_S);
            up_why = FB_WHY_NOREPLY;
            closer = 5;
            break;
        }
        /* SmartThings 명령: 클라우드→기기 패킷 사이에만 끼워 넣는다 */
        int cn;
        while ((cn = hub_rinnai_take_cmd(tap, (uint8_t *)buf, 2048)) > 0) {
            if (hub_tls_write(down, buf, cn) != cn) {
                closer = 1;
                goto out;
            }
            ESP_LOGI(TAG, "기기로 보냄 %d바이트 (상태 요청·SmartThings 명령)", cn);
        }
        if (!hub_tls_pending(down) && !hub_tls_pending(up)) {
            fd_set rd;
            FD_ZERO(&rd);
            FD_SET(down_fd, &rd);
            FD_SET(up_fd, &rd);
            struct timeval tick = { .tv_sec = 0, .tv_usec = 300000 };   /* 명령 확인 주기 */
            int r = select((down_fd > up_fd ? down_fd : up_fd) + 1, &rd, NULL, NULL, &tick);
            if (r < 0) {
                break;
            }
            if (r == 0) {
                if (esp_timer_get_time() - last_io > (int64_t)IDLE_SEC * 1000000) {
                    ESP_LOGW(TAG, "%d초간 오간 데이터 없음 — 죽은 연결로 보고 닫음", IDLE_SEC);
                    closer = 3;
                    break;
                }
                continue;
            }
            last_io = esp_timer_get_time();
            pn = 0;
            if (FD_ISSET(down_fd, &rd) && (pn = pump(down, up, "보일러→클라우드", buf, 2048, tap, true)) < 0) {
                closer = 1;
                break;
            }
            if (pn > 0 && !t_login && ((uint8_t)buf[0] >> 4) == 1) {   /* 기기가 로그인(CONNECT)을 보냄 */
                t_login = esp_timer_get_time();
            }
            pn = 0;
            if (FD_ISSET(up_fd, &rd) && (pn = pump(up, down, "클라우드→보일러", buf, 2048, tap, false)) < 0) {
                closer = 2;
                break;
            }
            if (pn >= 4 && !accepted && ((uint8_t)buf[0] >> 4) == 2) {   /* 서버의 답(CONNACK): 넷째 바이트가 코드 */
                if (buf[3] == 0 && s_test_block != 2) {
                    accepted = true;
                    atomic_fetch_add(&s_up_ok_links, 1);
                    s_up_fails = 0;
                    s_fb_probe_s = FB_PROBE_S;
                } else {
                    up_why = FB_WHY_REFUSED;
                    up_rc = buf[3] ? (uint8_t)buf[3] : 5;       /* 0 인데 여기 왔으면 시험(거절 흉내) */
                    ESP_LOGW(TAG, "서버가 로그인을 거절함 (코드 %d)", up_rc);
                    closer = 5;
                    break;
                }
            }
        } else {
            last_io = esp_timer_get_time();
            pn = 0;
            if (hub_tls_pending(down) && (pn = pump(down, up, "보일러→클라우드", buf, 2048, tap, true)) < 0) {
                closer = 1;
                break;
            }
            if (pn > 0 && !t_login && ((uint8_t)buf[0] >> 4) == 1) {   /* 기기가 로그인(CONNECT)을 보냄 */
                t_login = esp_timer_get_time();
            }
            pn = 0;
            if (hub_tls_pending(up) && (pn = pump(up, down, "클라우드→보일러", buf, 2048, tap, false)) < 0) {
                closer = 2;
                break;
            }
            if (pn >= 4 && !accepted && ((uint8_t)buf[0] >> 4) == 2) {   /* 서버의 답(CONNACK): 넷째 바이트가 코드 */
                if (buf[3] == 0 && s_test_block != 2) {
                    accepted = true;
                    atomic_fetch_add(&s_up_ok_links, 1);
                    s_up_fails = 0;
                    s_fb_probe_s = FB_PROBE_S;
                } else {
                    up_why = FB_WHY_REFUSED;
                    up_rc = buf[3] ? (uint8_t)buf[3] : 5;       /* 0 인데 여기 왔으면 시험(거절 흉내) */
                    ESP_LOGW(TAG, "서버가 로그인을 거절함 (코드 %d)", up_rc);
                    closer = 5;
                    break;
                }
            }
        }
    }
out:
    if (closer == 4) {
        regen_wait();
    }
    ESP_LOGI(TAG, "연결 종료 (%s)", closer == 1 ? "기기가 닫음" : closer == 2 ? "클라우드가 닫음" : closer == 3 ? "유휴"
                                   : closer == 4 ? "동작 모드 바뀜" : closer == 5 ? "서버가 로그인을 받아 주지 않음"
                                   : closer == 6 ? "같은 기기가 다시 붙음" : "오류");
    if (accepted) {
        atomic_fetch_sub(&s_up_ok_links, 1);
    } else if (closer != 4 && closer != 6) {
        /* 로그인을 받아 주기 전에 끝났다. 서버가 끊었으면 그대로 실패, 기기가 먼저 포기했으면 로그인을 보내고
         * 3초 넘게 기다린 경우만 '답이 없음'으로 센다(기기 쪽 Wi-Fi 가 잠깐 끊긴 것까지 서버 탓으로 세지 않게). */
        if (!up_why && closer == 2) {
            up_why = FB_WHY_CLOSED;
        } else if (!up_why && closer == 1 && t_login && esp_timer_get_time() - t_login > 3000000) {
            up_why = FB_WHY_NOREPLY;
        }
        if (up_why && atomic_load(&s_up_ok_links) > 0) {
            /* 다른 기기는 지금 서버에 로그인돼 있다 = 서버는 멀쩡하고 이 기기만의 문제(예: 계정에서 지워짐).
             * 이걸로 폴백하면 멀쩡한 기기까지 끊겼다 붙었다를 되풀이한다 */
            ESP_LOGW(TAG, "이 기기만 서버 로그인이 안 됨(다른 기기는 연결 중) — 폴백으로 세지 않음");
        } else if (up_why) {
            fb_on_up_fail(up_why, up_rc);           /* 이 연결은 이미 로그인을 넘겼으므로 닫는다. 기기가 다시 붙을 때 직접 받는다 */
        }
    }

done:
    hub_rinnai_link_close(tap);
    if (job) {
        if (!up_waited) {                           /* 보일러 쪽이 먼저 실패: 클라우드 작업 끝날 때까지 */
            xSemaphoreTake(job->done, portMAX_DELAY);
            up = job->ssl;
            up_fd = job->fd;
        }
        vSemaphoreDelete(job->done);
        free(job);
    }
    note_stack(&s_stk_link);
    hs_end(&hs_open, &hs_held);                     /* 실패로 빠져나온 경우(클라우드 작업까지 끝난 뒤) */
    hub_tls_free(up);
    hub_tls_free(down);
    if (up_fd >= 0) {
        close(up_fd);
    }
    close(down_fd);
    free(buf);
    {
        uint8_t who[6] = { (uint8_t)closer };
        hub_event(EV_LINK_CLOSE, who, dev, t_up ? (int32_t)((esp_timer_get_time() - t_up) / 1000) : 0);
    }
    lt_del(lt);
    atomic_fetch_sub(&s_links, 1);
    vTaskDelete(NULL);
}

/* 클라우드 인증서 검증 콜백: 서명·체인 실패는 그대로 거절. 날짜 오류는 허브 시계가 아직 안 맞았을 때(SNTP 전,
 * 2024년 이전으로 보일 때)만 넘긴다 — 부팅 직후 첫 연결이 시계 때문에 실패하지 않게. */
static void listen_task(void *arg)
{
    s_srv_ready = load_srv_key();
    while (!s_srv_ready) {                           /* 첫 부팅·초기화 뒤: 기기를 받기 전에 인증서부터 */
        ESP_LOGW(TAG, "기기용 인증서 없음 — 지금 만든다(몇 초, 그동안 기기 접속은 실패 후 재시도)");
        SemaphoreHandle_t done = xSemaphoreCreateBinary();
        if (done && xTaskCreate(certgen_task, "certgen", 8192, done, 4, NULL) == pdPASS) {
            xSemaphoreTake(done, portMAX_DELAY);
        }
        if (done) {
            vSemaphoreDelete(done);
        }
        if (!s_srv_ready) {
            vTaskDelay(pdMS_TO_TICKS(30000));        /* 실패(메모리 부족 등): 잠시 뒤 다시 */
        }
    }
    /* 클라우드 쪽: 사설 CA 로 고정, 인증서 이름 = CLOUD_CN, SNI = 접속 이름. 부팅 직후 시계가 1970년인 동안의 날짜 오류는
     * hub_tls 가 넘긴다. CA 를 못 읽으면 검증을 끄지 않고 클라우드 연결이 모두 실패하게 둔다(프록시 중단, 단독은 영향 없음) */
    if (hub_tls_cli_init(cloud_ca_start, (size_t)(cloud_ca_end - cloud_ca_start), CLOUD_CN, s_up.host)) {
        ESP_LOGI(TAG, "클라우드 CA 고정(ckstack) — 클라우드 인증서를 검증함");
    } else {
        ESP_LOGE(TAG, "클라우드 CA 읽기 실패 — 클라우드에 붙지 않음(펌웨어 확인 필요)");
    }

    int ls = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(MQTT_PORT), .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (bind(ls, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(ls, 2) < 0) {
        ESP_LOGE(TAG, "%d 포트 열기 실패", MQTT_PORT);
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "기기 대기 :%d (%s 모드, 클라우드 %s)", MQTT_PORT, s_mode ? "단독" : "프록시", s_up.host);
    for (;;) {
        struct sockaddr_in from;
        socklen_t fl = sizeof(from);
        int c = accept(ls, (struct sockaddr *)&from, &fl);
        if (c < 0) {
            vTaskDelay(pdMS_TO_TICKS(100));          /* 소켓 고갈 등 — 헛돌지 않게 */
            continue;
        }
        char ip[16];
        inet_ntoa_r(from.sin_addr, ip, sizeof(ip));
        if (!hub_wifi_is_ap_peer(from.sin_addr.s_addr)) {   /* 기기는 허브 AP 에만 있다 — 집 LAN 쪽 접속은 받지 않음 */
            ESP_LOGW(TAG, "%s 접속 거절(허브 AP 대역 아님)", ip);
            close(c);
            continue;
        }
        if (lt_ip(from.sin_addr.s_addr, true) > 0) {
            /* 같은 기기의 옛 연결: 닫으라고 표시하고 메모리를 돌려받을 때까지 잠깐 기다린다(위 LT_WAIT_MS 설명) */
            int64_t t_k = esp_timer_get_time();
            while (lt_ip(from.sin_addr.s_addr, false) > 0 && esp_timer_get_time() - t_k < (int64_t)LT_WAIT_MS * 1000) {
                vTaskDelay(pdMS_TO_TICKS(50));
            }
            int left = lt_ip(from.sin_addr.s_addr, false);
            ESP_LOGW(TAG, "%s 다시 접속 — 옛 연결 닫음(%lld ms%s)", ip, (long long)((esp_timer_get_time() - t_k) / 1000),
                     left ? ", 아직 남음" : "");
        }
        if (atomic_load(&s_links) >= MAX_LINKS) {
            ESP_LOGW(TAG, "%s 접속 거절(동시 연결 %d개 초과)", ip, MAX_LINKS);
            hub_event(EV_LINK_REJECT, NULL, (int)(ntohl(from.sin_addr.s_addr) & 0xff), 0);
            close(c);
            continue;
        }
        ESP_LOGI(TAG, "%s 접속", ip);
        hub_event(EV_LINK_OPEN, NULL, (int)(ntohl(from.sin_addr.s_addr) & 0xff), 0);
        atomic_fetch_add(&s_links, 1);
        if (xTaskCreate(link_task, "hub_link", LINK_STACK, (void *)(intptr_t)c, 5, NULL) != pdPASS) {
            atomic_fetch_sub(&s_links, 1);
            close(c);
        }
    }
}

void hub_proxy_start(void)
{
    s_hs_mx = xSemaphoreCreateMutex();
    s_dns_mx = xSemaphoreCreateMutex();
    s_fb_mx = xSemaphoreCreateMutex();
    mode_load();
    ESP_LOGI(TAG, "동작 모드: %s%s", s_mode == HUB_MODE_STANDALONE ? "단독" : "프록시",
             s_mode == HUB_MODE_PROXY && s_fb_on ? " (클라우드에 닿지 않으면 자동으로 단독 동작)" : "");
    xTaskCreate(listen_task, "hub_proxy", 6144, NULL, 5, NULL);
}

/* ---------------------------------------------------------------- /key/server (부트스트랩)
 * 응답(XML): <result><error>S000001</error><message>success</message><ip>www.rkiot.net</ip>
 *            <port><mqtt>8883</mqtt>…</port><uid>…</uid><pass>…</pass></result>
 * uid/pass 는 기기마다 다를 수 있으므로 캐시는 (서비스, 기기 MAC)별로, 완전하고 성공인 응답만 저장한다. */
#define BOOT_CAP 2048

/* 캐시 키: "bt" + (서비스|MAC) 의 FNV-1a 32비트(NVS 키는 15자 제한) */
static void boot_key(const char *svc, const char *mac, char key[16])
{
    uint32_t h = 2166136261u;
    for (const char *p = svc; *p; p++) {
        h = (h ^ (uint8_t)*p) * 16777619u;
    }
    h = (h ^ '|') * 16777619u;
    for (const char *p = mac; *p; p++) {
        h = (h ^ (uint8_t)*p) * 16777619u;
    }
    snprintf(key, 16, "bt%08lx", (unsigned long)h);
}

/* 정상 응답인가: 결과 XML 이 끝까지 있고 성공 코드와 접속 정보가 들어 있음 */
static bool boot_valid(const char *body)
{
    return strstr(body, "<result>") && strstr(body, "</result>") && strstr(body, "<error>S000001</error>") &&
           strstr(body, "<uid>") && strstr(body, "<pass>") && strstr(body, "<ip>");
}

static void boot_cache_put(const char *key, const char *body)
{
    nvs_handle_t h;
    size_t n = BOOT_CAP;
    char *old = malloc(n);
    if (old && nvs_open("proxy", NVS_READWRITE, &h) == ESP_OK) {
        if (hs_get_str(h, "proxy", key, old, &n) != ESP_OK || strcmp(old, body)) {   /* 바뀌었을 때만 씀 */
            if (hs_set_str(h, key, body) == ESP_OK) {
                nvs_commit(h);
            }
        }
        nvs_close(h);
    }
    free(old);
}

static bool boot_cache_get(const char *key, char *out, size_t cap)
{
    nvs_handle_t h;
    size_t n = cap;
    bool ok = false;
    if (nvs_open("proxy", NVS_READWRITE, &h) == ESP_OK) {
        ok = hs_get_str(h, "proxy", key, out, &n) == ESP_OK && boot_valid(out);
        nvs_close(h);
    }
    return ok;
}

/* 클라우드에 /key/server 를 다시 묻는다. 돌려주는 값 = HTTP 상태 코드(완전한 응답일 때), -1 = 응답 없음/잘림.
 * *body 는 buf 안의 본문 시작. */
static int boot_fetch(const char *svc, const char *mac, char *buf, int cap, char **body)
{
    *body = NULL;
    int s = sta_ready(15) ? up_connect(BOOT_PORT, 8, NULL) : -1;
    if (s < 0) {
        return -1;
    }
    int n = snprintf(buf, cap, "GET /key/server HTTP/1.0\r\nHost: %s\r\nCk-Service: %s\r\nCk-Mac: %s\r\n\r\n",
                     s_up.host, svc, mac);
    send(s, buf, n, 0);
    int got = 0, r = 0;
    while (got < cap - 1 && (r = recv(s, buf + got, cap - 1 - got, 0)) > 0) {
        got += r;
    }
    close(s);
    buf[got] = '\0';
    if (r < 0 || got >= cap - 1) {
        return -1;                                   /* 시간 초과·오류, 또는 버퍼가 차서 잘렸을 수 있음 */
    }
    int code = 0;
    char *b = strstr(buf, "\r\n\r\n");
    if (!b || sscanf(buf, "HTTP/%*d.%*d %d", &code) != 1) {
        return -1;
    }
    *body = b + 4;
    return code;
}

/* 단독 모드에서 이 기기의 저장된 답이 없을 때: 허브가 답을 만든다. 허브(단독)는 어떤 아이디/암호든 받으므로
 * uid/pass 는 자리 표시. 이 값으로 등록된 기기를 나중에 프록시로 바꾸면 클라우드가 거절할 수 있다
 * (그 기기가 다시 /key/server 를 물으면 진짜 값을 받는다 — 안 되면 버튼 길게로 다시 등록). */
static const char BOOT_LOCAL[] =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?><result><tid></tid><error>S000001</error><message>success</message>"
    "<ip>" UP_HOST "</ip><port><mqtt>8883</mqtt><ws>6002</ws><ssl>true</ssl></port>"
    "<uid>lynnai</uid><pass>standalone</pass></result>";

static esp_err_t boot_send(httpd_req_t *req, int code, const char *body)
{
    /* Pi fakesrv 처럼 헤더+본문을 '한 번에' 보낸다. httpd_resp_send 는 헤더와 본문을 따로 보내서
     * (TCP 조각 2개) GainSpan 이 첫 조각만 읽고 실패 처리하는 것으로 의심됨. */
    int bl = (int)strlen(body);
    char *out = malloc(bl + 160);
    esp_err_t e = ESP_FAIL;
    if (out) {
        int ol = snprintf(out, bl + 160,
                          "HTTP/1.1 %d %s\r\nContent-Type: application/xml; charset=utf-8\r\n"
                          "Content-Length: %d\r\n\r\n%s", code, code == 200 ? "OK" : "Error", bl, body);
        e = httpd_send(req, out, ol) == ol ? ESP_OK : ESP_FAIL;
        free(out);
    }
    /* 다 보낸 뒤 연결을 닫아 응답 끝을 알린다(Pi fakesrv 와 동일). */
    httpd_sess_trigger_close(req->handle, httpd_req_to_sockfd(req));
    return e;
}

/* 보일러의 GET /key/server
 *   프록시: 클라우드에 다시 묻는다 → 정상(200 + 성공 XML)이면 이 기기 몫으로 저장하고 그대로,
 *           클라우드가 오류로 답하면 그 상태·본문 그대로(저장 안 함),
 *           클라우드가 답을 못 하면(끊김·잘림) 이 기기의 저장된 답, 그것도 없으면 502.
 *   단독  : 허브가 만든 답(BOOT_LOCAL)만 — 저장한 클라우드 계정·암호는 단독에서 내주지 않는다.
 *   허브 AP 대역에서 온 요청만 받는다(집 LAN 쪽은 403). */
/* Ck-Mac 머리("34:5F:45:…" 또는 "345f45…")가 이 요청을 보낸 AP 단말의 MAC 인가. 다른 단말이 남의 MAC 을 적어
 * 그 기기의 저장된 계정 답을 받아 가지 못하게(폴백 중 저장된 답을 줄 때만 본다 — 처음 붙는 기기를 막지 않게) */
static bool ckmac_is_peer(const char *ck, uint32_t ip)
{
    uint8_t m[6];
    int n = 0;
    for (const char *p = ck; *p && n < 12; p++) {
        if (!isxdigit((unsigned char)*p)) continue;
        int v = isdigit((unsigned char)*p) ? *p - '0' : (tolower((unsigned char)*p) - 'a' + 10);
        if (n % 2 == 0) m[n / 2] = (uint8_t)(v << 4); else m[n / 2] |= (uint8_t)v;
        n++;
    }
    return n == 12 && hub_wifi_ap_peer_is(ip, m);
}

esp_err_t hub_proxy_bootstrap_handler(httpd_req_t *req)
{
    char svc[32] = "", mac[32] = "", key[16];
    httpd_req_get_hdr_value_str(req, "Ck-Service", svc, sizeof(svc));
    httpd_req_get_hdr_value_str(req, "Ck-Mac", mac, sizeof(mac));
    boot_key(svc, mac, key);
    bool sa = s_mode == HUB_MODE_STANDALONE;
    /* 기기 전용 망(허브 AP 대역)에서 온 요청만 받는다 — 집 LAN 의 다른 기기가 기기 계정·암호를 받아 가지 못하게 */
    if (!hub_wifi_is_ap_peer(peer_ip(httpd_req_to_sockfd(req)))) {
        ESP_LOGW(TAG, "부트스트랩 거절: 허브 AP 가 아닌 곳에서 온 요청");
        httpd_resp_set_status(req, "403 Forbidden");
        return httpd_resp_send(req, "forbidden", HTTPD_RESP_USE_STRLEN);
    }
    ESP_LOGI(TAG, "부트스트랩 요청 (Ck-Mac %s, %s 모드)", mac, sa ? "단독" : "프록시");
    int dev = peer_octet(httpd_req_to_sockfd(req));
    char *buf = malloc(BOOT_CAP);
    if (!buf) {
        return httpd_resp_send_500(req);
    }
    esp_err_t e;
    if (!sa && s_fb_active) {
        /* 폴백 중: 닿지 않는 클라우드에 다시 묻느라 기기를 기다리게 하지 않는다 — 이 기기의 저장된 답(없으면 허브가 만든 답) */
        bool mine = ckmac_is_peer(mac, peer_ip(httpd_req_to_sockfd(req)));
        bool have = mine && boot_cache_get(key, buf, BOOT_CAP);
        if (!mine) {
            ESP_LOGW(TAG, "부트스트랩(폴백): Ck-Mac 이 보낸 단말과 다름 — 저장된 답 대신 허브가 만든 답");
        }
        ESP_LOGI(TAG, "부트스트랩(폴백): %s", have ? "이 기기의 저장된 답" : "허브가 만든 답");
        hub_event(EV_BOOTSTRAP, NULL, dev, 1);
        e = boot_send(req, 200, have ? buf : BOOT_LOCAL);
    } else if (!sa) {
        char *body;
        int code = boot_fetch(svc, mac, buf, BOOT_CAP, &body);
        if (code == 200 && boot_valid(body)) {
            boot_cache_put(key, body);
            ESP_LOGI(TAG, "부트스트랩 중계 (%d바이트, 저장)", (int)strlen(body));
            hub_event(EV_BOOTSTRAP, NULL, dev, 1);
            e = boot_send(req, 200, body);
        } else if (code > 0) {
            ESP_LOGW(TAG, "부트스트랩: 클라우드가 %d / 성공 아님 — 그대로 전달(저장 안 함)", code);
            hub_event(EV_BOOTSTRAP, NULL, dev, 0);
            e = boot_send(req, code, body);
        } else if (ckmac_is_peer(mac, peer_ip(httpd_req_to_sockfd(req))) && boot_cache_get(key, buf, BOOT_CAP)) {
            ESP_LOGW(TAG, "부트스트랩: 클라우드 응답 없음 — 이 기기의 저장된 답 사용");
            hub_event(EV_BOOTSTRAP, NULL, dev, 1);
            e = boot_send(req, 200, buf);
        } else {
            ESP_LOGW(TAG, "부트스트랩: 클라우드 응답 없음 + 저장된 답 없음 → 502");
            hub_event(EV_BOOTSTRAP, NULL, dev, 0);
            free(buf);
            httpd_resp_set_status(req, "502 Bad Gateway");
            return httpd_resp_send(req, "upstream", HTTPD_RESP_USE_STRLEN);
        }
    } else {
        /* 단독: 클라우드 계정·암호(프록시 때 저장한 것)는 내주지 않고 허브용 로컬 값만 — 단독 브로커는 무엇이든 받는다 */
        ESP_LOGI(TAG, "부트스트랩(단독): 허브가 만든 답");
        hub_event(EV_BOOTSTRAP, NULL, dev, 1);
        e = boot_send(req, 200, BOOT_LOCAL);
    }
    free(buf);
    return e;
}
