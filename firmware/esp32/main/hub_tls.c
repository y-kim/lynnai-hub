/*
 * hub_tls.c -- 프록시의 TLS 두 쪽(설명은 hub_tls.h).
 *
 * 예전에는 두 쪽 다 wolfSSL 이었다. wolfSSL 은 GPL-3 이라, 소스 없이 바이너리로만 오는 Zigbee 라이브러리와 한 펌웨어에
 * 넣어 배포하기가 곤란해 바꿨다(2026-11-28). 기기 쪽 = BearSSL(MIT), 클라우드 쪽 = mbedTLS(Apache-2.0, ESP-IDF 내장).
 *
 * HUB_TLS_HOST 를 정의하면 PC(리눅스)에서 돈다 — 시험용(tools 쪽 시험 코드가 같은 파일을 빌드한다).
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <time.h>

#include "bearssl.h"
#include "mbedtls/pk.h"
#include "mbedtls/rsa.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/oid.h"
#include "mbedtls/error.h"
#include "mbedtls/net_sockets.h"
#include "hub_tls.h"

#ifdef HUB_TLS_HOST
#include <pthread.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <unistd.h>
#define LOGI(...) (printf("I hub_tls: " __VA_ARGS__), printf("\n"))
#define LOGW(...) (printf("W hub_tls: " __VA_ARGS__), printf("\n"))
static pthread_mutex_t s_mx = PTHREAD_MUTEX_INITIALIZER;
#define LOCK()   pthread_mutex_lock(&s_mx)
#define UNLOCK() pthread_mutex_unlock(&s_mx)
static void fill_random(void *p, size_t n)
{
    uint8_t *b = p;
    while (n) {
        ssize_t r = getrandom(b, n, 0);
        if (r > 0) {
            b += r;
            n -= (size_t)r;
        }
    }
}
#else
#include "esp_log.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "lwip/sockets.h"
static const char *TAG = "HUB_TLS";
#define LOGI(...) ESP_LOGI(TAG, __VA_ARGS__)
#define LOGW(...) ESP_LOGW(TAG, __VA_ARGS__)
static SemaphoreHandle_t s_mx;
static portMUX_TYPE s_init_mux = portMUX_INITIALIZER_UNLOCKED;
static void lock_init(void)
{
    if (!s_mx) {
        SemaphoreHandle_t m = xSemaphoreCreateMutex();
        taskENTER_CRITICAL(&s_init_mux);
        if (!s_mx) {
            s_mx = m;
            m = NULL;
        }
        taskEXIT_CRITICAL(&s_init_mux);
        if (m) {
            vSemaphoreDelete(m);
        }
    }
}
#define LOCK()   (lock_init(), xSemaphoreTake(s_mx, portMAX_DELAY))
#define UNLOCK() xSemaphoreGive(s_mx)
static void fill_random(void *p, size_t n) { esp_fill_random(p, n); }
#endif

/* mbedTLS 가 부르는 난수: 하드웨어 RNG 를 바로(여러 태스크가 같이 불러도 된다 — 공유 DRBG 를 두지 않는다) */
static int rng_cb(void *ctx, unsigned char *out, size_t n)
{
    (void)ctx;
    fill_random(out, n);
    return 0;
}

/* 기기 쪽 버퍼. 기기가 보내는 기록은 작다(MQTT 가장 큰 것 258바이트, 핸드셰이크 262바이트 — 실측) — 최대 16KB 기록을
 * 다 받을 버퍼(16.7KB)를 연결마다 잡지 않고 2KB 까지만 받는다(허브 힙이 빠듯하다). 더 큰 기록이 오면 BearSSL 이
 * 오류(BR_ERR_TOO_LARGE)로 끊고 "기기 쪽 TLS 오류로 닫힘" 이 기록에 남는다. 보내는 쪽은 BearSSL 이 버퍼 크기로
 * 나눠 보내므로 1KB 면 된다(기기는 TLS 흐름으로 받으니 기록이 나뉘어도 상관없다). */
#define DEV_IBUF (2048 + 325)
#define DEV_OBUF (1024 + 85)

/* ---------------------------------------------------------------- 기기 쪽 서버 키 */
typedef struct srv_key {
    int refs;                         /* 이 키를 잡고 있는 세션 수 + 현재 키면 1 (s_mx 로 보호) */
    br_x509_certificate chain[1];
    uint8_t *der;
    br_rsa_private_key sk;            /* BearSSL 이 보는 키(n_bitlen 과 CRT 값). RSA 연산은 아래 rsa 로 한다 */
    uint8_t *kbuf;
    mbedtls_rsa_context rsa;          /* 하드웨어 가속 RSA(복호). 블라인딩 값이 바뀌므로 s_mx 로 한 번에 하나씩 */
} srv_key_t;

static srv_key_t *s_key;              /* 지금 키(새 세션이 잡는다) */
static int s_dev_ok, s_dev_fail;      /* 이번 부팅의 기기 쪽 핸드셰이크 결과 */

static void key_put(srv_key_t *k)
{
    if (!k) {
        return;
    }
    LOCK();
    bool last = --k->refs == 0;
    UNLOCK();
    if (last) {
        mbedtls_rsa_free(&k->rsa);
        free(k->der);
        free(k->kbuf);
        free(k);
    }
}

/* BearSSL 의 RSA 복호 자리(br_rsa_private). x 는 제자리에서 바뀐다. 1 = 성공 */
static uint32_t rsa_core(unsigned char *x, const br_rsa_private_key *sk)
{
    srv_key_t *k = (srv_key_t *)((char *)sk - offsetof(srv_key_t, sk));
    size_t n = (sk->n_bitlen + 7) >> 3;
    unsigned char out[512];
    if (n > sizeof(out)) {
        return 0;
    }
    LOCK();
    int r = mbedtls_rsa_private(&k->rsa, rng_cb, NULL, x, out);
    UNLOCK();
    if (r) {
        return 0;
    }
    memcpy(x, out, n);
    return 1;
}

static int mpi_put(uint8_t **p, const mbedtls_mpi *m, const unsigned char **dst, size_t *dlen)
{
    size_t n = mbedtls_mpi_size(m);
    if (mbedtls_mpi_write_binary(m, *p, n)) {
        return -1;
    }
    *dst = *p;
    *dlen = n;
    *p += n;
    return 0;
}

bool hub_tls_srv_set_pem(const uint8_t *pem, size_t len)
{
    char *z = malloc(len + 1);                   /* mbedTLS 의 PEM 읽기는 끝 NUL 을 요구한다 */
    srv_key_t *k = calloc(1, sizeof(*k));
    mbedtls_x509_crt crt;
    mbedtls_pk_context pk;
    mbedtls_mpi N, P, Q, D, E, DP, DQ, QP;
    mbedtls_x509_crt_init(&crt);
    mbedtls_pk_init(&pk);
    mbedtls_mpi_init(&N); mbedtls_mpi_init(&P); mbedtls_mpi_init(&Q); mbedtls_mpi_init(&D);
    mbedtls_mpi_init(&E); mbedtls_mpi_init(&DP); mbedtls_mpi_init(&DQ); mbedtls_mpi_init(&QP);
    bool ok = false;
    int r = -1;
    if (!z || !k) {
        goto out;
    }
    memcpy(z, pem, len);
    z[len] = 0;
    mbedtls_rsa_init(&k->rsa);
    if ((r = mbedtls_x509_crt_parse(&crt, (const unsigned char *)z, len + 1)) != 0) {
        goto out;
    }
    if ((r = mbedtls_pk_parse_key(&pk, (const unsigned char *)z, len + 1, NULL, 0, rng_cb, NULL)) != 0) {
        goto out;
    }
    if (mbedtls_pk_get_type(&pk) != MBEDTLS_PK_RSA) {
        r = -2;
        goto out;
    }
    mbedtls_rsa_context *rsa = mbedtls_pk_rsa(pk);
    if ((r = mbedtls_rsa_copy(&k->rsa, rsa)) != 0 ||
        (r = mbedtls_rsa_export(rsa, &N, &P, &Q, &D, &E)) != 0 ||
        (r = mbedtls_rsa_export_crt(rsa, &DP, &DQ, &QP)) != 0) {
        goto out;
    }
    k->der = malloc(crt.raw.len);
    k->kbuf = malloc(mbedtls_mpi_size(&P) + mbedtls_mpi_size(&Q) + mbedtls_mpi_size(&DP) + mbedtls_mpi_size(&DQ) +
                     mbedtls_mpi_size(&QP));
    if (!k->der || !k->kbuf) {
        r = -3;
        goto out;
    }
    memcpy(k->der, crt.raw.p, crt.raw.len);
    k->chain[0].data = k->der;
    k->chain[0].data_len = crt.raw.len;
    uint8_t *w = k->kbuf;
    k->sk.n_bitlen = (uint32_t)mbedtls_mpi_bitlen(&N);
    if (mpi_put(&w, &P, (const unsigned char **)&k->sk.p, &k->sk.plen) ||
        mpi_put(&w, &Q, (const unsigned char **)&k->sk.q, &k->sk.qlen) ||
        mpi_put(&w, &DP, (const unsigned char **)&k->sk.dp, &k->sk.dplen) ||
        mpi_put(&w, &DQ, (const unsigned char **)&k->sk.dq, &k->sk.dqlen) ||
        mpi_put(&w, &QP, (const unsigned char **)&k->sk.iq, &k->sk.iqlen)) {
        r = -4;
        goto out;
    }
    if (k->sk.n_bitlen < 1024 || k->sk.n_bitlen > 4096) {
        r = -5;
        goto out;
    }
    k->refs = 1;
    LOCK();
    srv_key_t *old = s_key;
    s_key = k;
    UNLOCK();
    k = NULL;
    key_put(old);
    ok = true;
out:
    if (!ok) {
        LOGW("기기용 인증서·키를 읽지 못함 (%d)", r);
        if (k) {
            mbedtls_rsa_free(&k->rsa);
            free(k->der);
            free(k->kbuf);
            free(k);
        }
    }
    mbedtls_mpi_free(&N); mbedtls_mpi_free(&P); mbedtls_mpi_free(&Q); mbedtls_mpi_free(&D);
    mbedtls_mpi_free(&E); mbedtls_mpi_free(&DP); mbedtls_mpi_free(&DQ); mbedtls_mpi_free(&QP);
    mbedtls_pk_free(&pk);
    mbedtls_x509_crt_free(&crt);
    if (z) {
        memset(z, 0, len);                      /* 개인키가 든 사본 */
        free(z);
    }
    return ok;
}

/* ---------------------------------------------------------------- 클라우드 쪽 설정 */
static uint8_t *s_ca;                 /* CA PEM 사본(끝 NUL 포함) — 세션마다 읽는다(아래 설명) */
static size_t s_ca_len;
static char s_cn[64], s_sni[64];

bool hub_tls_cli_init(const uint8_t *ca_pem, size_t len, const char *cert_cn, const char *sni)
{
    while (len && !ca_pem[len - 1]) {         /* EMBED_TXTFILES 가 붙인 끝 NUL 은 빼고 다시 하나만 */
        len--;
    }
    s_ca = malloc(len + 1);
    if (!s_ca) {
        return false;
    }
    memcpy(s_ca, ca_pem, len);
    s_ca[len] = 0;
    s_ca_len = len + 1;
    snprintf(s_cn, sizeof(s_cn), "%s", cert_cn);
    snprintf(s_sni, sizeof(s_sni), "%s", sni);
    mbedtls_x509_crt t;                       /* 지금 읽히는지 한 번 확인 */
    mbedtls_x509_crt_init(&t);
    int r = mbedtls_x509_crt_parse(&t, s_ca, s_ca_len);
    mbedtls_x509_crt_free(&t);
    if (r) {
        LOGW("클라우드 CA 를 읽지 못함 (-0x%04x)", (unsigned)-r);
        free(s_ca);
        s_ca = NULL;
        return false;
    }
    return true;
}

/* ---------------------------------------------------------------- 세션 */
struct hub_tls {
    int fd;
    bool dev;                         /* true = 기기 쪽(BearSSL), false = 클라우드 쪽(mbedTLS) */
    bool io_err;                      /* 기기 쪽 소켓이 끊김·시간 초과 */
    /* 기기 쪽 */
    br_ssl_server_context *sc;
    uint8_t *ibuf, *obuf;
    srv_key_t *key;
    /* 클라우드 쪽 — 설정·CA 를 세션마다 둔다: ESP-IDF 의 동적 버퍼(CONFIG_MBEDTLS_DYNAMIC_FREE_CA_CERT)가 핸드셰이크
     * 도중 설정의 CA 를 지워 버려서, 여러 세션이 한 설정을 같이 쓰면 두 번째부터 검증이 안 된다. */
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    mbedtls_x509_crt ca;
    char cipher[48];
};

static const uint16_t DEV_SUITES[] = {      /* 순서 = 허브가 고르는 순서(예전 wolfSSL 과 같은 0035 먼저) */
    BR_TLS_RSA_WITH_AES_256_CBC_SHA,         /* 0035 — 기기가 제안함 */
    BR_TLS_RSA_WITH_AES_128_CBC_SHA,         /* 002f — 기기가 제안함 */
    BR_TLS_RSA_WITH_AES_256_CBC_SHA256,      /* 003d — 기기 펌웨어가 TLS 1.2 로 올라올 때를 위해 */
    BR_TLS_RSA_WITH_AES_128_CBC_SHA256,      /* 003c */
};

hub_tls_t *hub_tls_dev_new(int fd)
{
    hub_tls_t *t = calloc(1, sizeof(*t));
    if (!t) {
        return NULL;
    }
    t->fd = fd;
    t->dev = true;
    LOCK();
    t->key = s_key;
    if (t->key) {
        t->key->refs++;
    }
    UNLOCK();
    t->sc = malloc(sizeof(*t->sc));
    t->ibuf = malloc(DEV_IBUF);
    t->obuf = malloc(DEV_OBUF);
    if (!t->key || !t->sc || !t->ibuf || !t->obuf) {
        hub_tls_free(t);
        return NULL;
    }
    br_ssl_server_context *sc = t->sc;
    br_ssl_server_zero(sc);
    br_ssl_engine_set_versions(&sc->eng, BR_TLS10, BR_TLS12);
    br_ssl_engine_set_suites(&sc->eng, DEV_SUITES, sizeof(DEV_SUITES) / sizeof(DEV_SUITES[0]));
    br_ssl_engine_add_flags(&sc->eng, BR_OPT_ENFORCE_SERVER_PREFERENCES | BR_OPT_NO_RENEGOTIATION);
    br_ssl_server_set_single_rsa(sc, t->key->chain, 1, &t->key->sk, BR_KEYTYPE_KEYX, rsa_core, NULL);
    br_ssl_engine_set_hash(&sc->eng, br_md5_ID, &br_md5_vtable);
    br_ssl_engine_set_hash(&sc->eng, br_sha1_ID, &br_sha1_vtable);
    br_ssl_engine_set_hash(&sc->eng, br_sha256_ID, &br_sha256_vtable);
    br_ssl_engine_set_prf10(&sc->eng, &br_tls10_prf);
    br_ssl_engine_set_prf_sha256(&sc->eng, &br_tls12_sha256_prf);
    br_ssl_engine_set_default_aes_cbc(&sc->eng);
    br_ssl_engine_set_buffers_bidi(&sc->eng, t->ibuf, DEV_IBUF, t->obuf, DEV_OBUF);
    uint8_t seed[32];
    fill_random(seed, sizeof(seed));
    br_ssl_engine_inject_entropy(&sc->eng, seed, sizeof(seed));
    memset(seed, 0, sizeof(seed));
    if (!br_ssl_server_reset(sc)) {
        LOGW("기기 쪽 TLS 준비 실패 (BearSSL %d)", br_ssl_engine_last_error(&sc->eng));
        hub_tls_free(t);
        return NULL;
    }
    return t;
}

hub_tls_t *hub_tls_cloud_new(int fd)
{
    if (!s_ca) {
        return NULL;
    }
    hub_tls_t *t = calloc(1, sizeof(*t));
    if (!t) {
        return NULL;
    }
    t->fd = fd;
    mbedtls_ssl_init(&t->ssl);
    mbedtls_ssl_config_init(&t->conf);
    mbedtls_x509_crt_init(&t->ca);
    return t;
}

/* ---- BearSSL 엔진 ↔ 소켓 ---- */

/* 보낼 기록을 다 보낸다. 0 = 됨, -1 = 소켓 오류 */
static int br_flush(hub_tls_t *t)
{
    br_ssl_engine_context *e = &t->sc->eng;
    while (br_ssl_engine_current_state(e) & BR_SSL_SENDREC) {
        size_t len;
        unsigned char *b = br_ssl_engine_sendrec_buf(e, &len);
        int n = send(t->fd, b, len, 0);
        if (n <= 0) {
            t->io_err = true;
            return -1;
        }
        br_ssl_engine_sendrec_ack(e, (size_t)n);
    }
    return 0;
}

/* 소켓에서 기록 바이트를 한 번 받는다. wait = 기다려도 되나(SO_RCVTIMEO 까지). >0 받음, 0 = 지금 받을 것 없음, -1 = 끊김 */
static int br_fill(hub_tls_t *t, bool wait)
{
    br_ssl_engine_context *e = &t->sc->eng;
    size_t len;
    unsigned char *b = br_ssl_engine_recvrec_buf(e, &len);
    int n = recv(t->fd, b, len, wait ? 0 : MSG_DONTWAIT);
    if (n > 0) {
        br_ssl_engine_recvrec_ack(e, (size_t)n);
        return n;
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        return 0;
    }
    t->io_err = true;
    return -1;
}

static int br_err(hub_tls_t *t)
{
    int e = br_ssl_engine_last_error(&t->sc->eng);
    return e > 0 && e != BR_ERR_IO ? -e : -1;
}

/* ---- 클라우드 쪽 소켓 콜백 ---- */
static int m_send(void *ctx, const unsigned char *b, size_t n)
{
    int r = send(((hub_tls_t *)ctx)->fd, b, n, 0);
    if (r < 0) {
        return (errno == EAGAIN || errno == EWOULDBLOCK) ? MBEDTLS_ERR_SSL_WANT_WRITE : MBEDTLS_ERR_NET_SEND_FAILED;
    }
    return r;
}

static int m_recv(void *ctx, unsigned char *b, size_t n)
{
    hub_tls_t *t = ctx;
    int r = recv(t->fd, b, n, 0);
    if (r < 0) {
        return (errno == EAGAIN || errno == EWOULDBLOCK) ? MBEDTLS_ERR_SSL_WANT_READ : MBEDTLS_ERR_NET_RECV_FAILED;
    }
    return r == 0 ? MBEDTLS_ERR_NET_CONN_RESET : r;
}

/* 인증서 확인: 체인은 사설 CA 로 mbedTLS 가 본다. 이름은 접속 이름(SNI)과 달라서(인증서는 CN 만, SAN 없음)
 * mbedTLS 의 이름 불일치를 지우고 실제 이름(s_cn)을 직접 맞춰 본다. 시계가 아직 안 맞았으면(부팅 직후 1970년)
 * 날짜 오류는 넘긴다 — CA 는 2123년까지라 시계가 맞으면 날짜로 걸릴 일이 없다. */
static int m_verify(void *ctx, mbedtls_x509_crt *crt, int depth, uint32_t *flags)
{
    (void)ctx;
    if (depth == 0) {
        bool cn_ok = false;
        for (const mbedtls_x509_name *n = &crt->subject; n; n = n->next) {
            if (!MBEDTLS_OID_CMP(MBEDTLS_OID_AT_CN, &n->oid) && n->val.len == strlen(s_cn) &&
                !memcmp(n->val.p, s_cn, n->val.len)) {
                cn_ok = true;
            }
        }
        if (cn_ok) {
            *flags &= ~(uint32_t)MBEDTLS_X509_BADCERT_CN_MISMATCH;
        } else {
            *flags |= MBEDTLS_X509_BADCERT_CN_MISMATCH;
        }
    }
    if (time(NULL) < 1704067200) {             /* 2024-01-01 */
        *flags &= ~(uint32_t)(MBEDTLS_X509_BADCERT_EXPIRED | MBEDTLS_X509_BADCERT_FUTURE);
    }
    if (*flags) {
        LOGW("클라우드 인증서 검증 실패 (깊이 %d, 0x%lx) — 연결 안 함", depth, (unsigned long)*flags);
    }
    return 0;
}

#ifdef HUB_TLS_HOST
static size_t heap_free(void) { return 0; }
#else
static size_t heap_free(void) { return esp_get_free_heap_size(); }
#endif

static int handshake_inner(hub_tls_t *t);

/* 핸드셰이크 + 힙을 얼마나 썼는지 기록(TLS 를 바꾼 뒤 메모리를 재려고: 시작 전 → 끝난 뒤 남은 힙) */
int hub_tls_handshake(hub_tls_t *t)
{
    size_t before = heap_free();
    int r = handshake_inner(t);
    size_t after = heap_free();
    LOGI("%s 쪽 핸드셰이크 %s: 남은 힙 %u → %u B (세션 %+d B)", t->dev ? "기기" : "클라우드", r ? "실패" : "끝",
         (unsigned)before, (unsigned)after, (int)before - (int)after);
    return r;
}

static int handshake_inner(hub_tls_t *t)
{
    if (t->dev) {
        br_ssl_engine_context *e = &t->sc->eng;
        for (;;) {
            unsigned st = br_ssl_engine_current_state(e);
            if (st & BR_SSL_CLOSED) {
                break;
            }
            if (st & BR_SSL_SENDREC) {
                if (br_flush(t) < 0) {
                    break;
                }
                continue;
            }
            if (st & (BR_SSL_SENDAPP | BR_SSL_RECVAPP)) {
                LOCK();
                s_dev_ok++;
                UNLOCK();
                return 0;
            }
            if (st & BR_SSL_RECVREC) {
                if (br_fill(t, true) <= 0) {       /* 시간 초과(SO_RCVTIMEO)도 실패 */
                    t->io_err = true;
                    break;
                }
                continue;
            }
            break;
        }
        LOCK();
        s_dev_fail++;
        UNLOCK();
        return br_err(t);
    }

    int r;
    if ((r = mbedtls_x509_crt_parse(&t->ca, s_ca, s_ca_len)) != 0 ||
        (r = mbedtls_ssl_config_defaults(&t->conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                         MBEDTLS_SSL_PRESET_DEFAULT)) != 0) {
        return r ? r : -1;
    }
    mbedtls_ssl_conf_min_tls_version(&t->conf, MBEDTLS_SSL_VERSION_TLS1_2);
    mbedtls_ssl_conf_max_tls_version(&t->conf, MBEDTLS_SSL_VERSION_TLS1_2);
    mbedtls_ssl_conf_authmode(&t->conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(&t->conf, &t->ca, NULL);
    mbedtls_ssl_conf_verify(&t->conf, m_verify, NULL);
    mbedtls_ssl_conf_rng(&t->conf, rng_cb, NULL);
    /* 메모리를 덜 쓰게: 세션 티켓(다시 붙을 때 쓰지 않는다)·재협상 끔, 키 교환 곡선은 X25519 먼저(P-256 보다 가볍다) */
    static const uint16_t groups[] = { MBEDTLS_SSL_IANA_TLS_GROUP_X25519, MBEDTLS_SSL_IANA_TLS_GROUP_SECP256R1,
                                       MBEDTLS_SSL_IANA_TLS_GROUP_NONE };
    mbedtls_ssl_conf_groups(&t->conf, groups);
#if defined(MBEDTLS_SSL_SESSION_TICKETS)
    mbedtls_ssl_conf_session_tickets(&t->conf, MBEDTLS_SSL_SESSION_TICKETS_DISABLED);
#endif
#if defined(MBEDTLS_SSL_RENEGOTIATION)
    mbedtls_ssl_conf_renegotiation(&t->conf, MBEDTLS_SSL_RENEGOTIATION_DISABLED);
#endif
    if ((r = mbedtls_ssl_setup(&t->ssl, &t->conf)) != 0 || (r = mbedtls_ssl_set_hostname(&t->ssl, s_sni)) != 0) {
        return r;
    }
    mbedtls_ssl_set_bio(&t->ssl, t, m_send, m_recv, NULL);
    do {
        r = mbedtls_ssl_handshake(&t->ssl);
    } while (r == MBEDTLS_ERR_SSL_WANT_WRITE);    /* WANT_READ = 시간 초과(SO_RCVTIMEO) → 실패 */
    if (r) {
        return r == MBEDTLS_ERR_SSL_WANT_READ ? -1 : r;
    }
    snprintf(t->cipher, sizeof(t->cipher), "%s", mbedtls_ssl_get_ciphersuite(&t->ssl));
    return 0;
}

int hub_tls_read(hub_tls_t *t, void *buf, int cap)
{
    if (t->dev) {
        br_ssl_engine_context *e = &t->sc->eng;
        bool first = true;
        for (;;) {
            unsigned st = br_ssl_engine_current_state(e);
            if (st & BR_SSL_CLOSED) {
                int er = br_ssl_engine_last_error(e);
                if (er && !t->io_err) {          /* 상대가 정상으로 닫은 것(0)이 아니면 까닭을 남긴다(예: 4KB 넘는 기록) */
                    LOGW("기기 쪽 TLS 오류로 닫힘 (BearSSL %d)", er);
                }
                return -1;
            }
            if (st & BR_SSL_SENDREC) {           /* 경고 등 보낼 것이 생김 */
                if (br_flush(t) < 0) {
                    return -1;
                }
                continue;
            }
            if (st & BR_SSL_RECVAPP) {
                size_t len;
                unsigned char *b = br_ssl_engine_recvapp_buf(e, &len);
                if (len > (size_t)cap) {
                    len = (size_t)cap;
                }
                memcpy(buf, b, len);
                br_ssl_engine_recvapp_ack(e, len);
                return (int)len;
            }
            if (st & BR_SSL_RECVREC) {
                /* select 가 읽을 거리가 있다고 한 뒤라 첫 번째는 바로 온다. 그 뒤로는 기다리지 않는다:
                 * 기록이 반만 왔으면 0 을 돌려주고 나머지가 오면 select 가 다시 깨운다 */
                int n = br_fill(t, first);
                first = false;
                if (n < 0) {
                    return -1;
                }
                if (n == 0) {
                    return 0;
                }
                continue;
            }
            return -1;
        }
    }
    int r = mbedtls_ssl_read(&t->ssl, buf, (size_t)cap);
    if (r > 0) {
        return r;
    }
    if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) {
        return 0;
    }
    return -1;                                  /* 0(상대가 닫음)·close_notify·오류 */
}

int hub_tls_write(hub_tls_t *t, const void *buf, int n)
{
    const uint8_t *p = buf;
    int left = n;
    if (t->dev) {
        br_ssl_engine_context *e = &t->sc->eng;
        while (left > 0) {
            unsigned st = br_ssl_engine_current_state(e);
            if (st & BR_SSL_CLOSED) {
                return -1;
            }
            if (st & BR_SSL_SENDAPP) {
                size_t len;
                unsigned char *b = br_ssl_engine_sendapp_buf(e, &len);
                if (len > (size_t)left) {
                    len = (size_t)left;
                }
                memcpy(b, p, len);
                br_ssl_engine_sendapp_ack(e, len);
                p += len;
                left -= (int)len;
                continue;
            }
            if (st & BR_SSL_SENDREC) {           /* 버퍼가 찼다: 기록부터 내보낸다 */
                if (br_flush(t) < 0) {
                    return -1;
                }
                continue;
            }
            return -1;                           /* 보낼 수 없는 상태(재협상 등 — 끈 기능) */
        }
        br_ssl_engine_flush(e, 0);
        return br_flush(t) < 0 ? -1 : n;
    }
    while (left > 0) {
        int r = mbedtls_ssl_write(&t->ssl, p, (size_t)left);
        if (r > 0) {
            p += r;
            left -= r;
        } else if (r != MBEDTLS_ERR_SSL_WANT_WRITE && r != MBEDTLS_ERR_SSL_WANT_READ) {
            return -1;
        }
    }
    return n;
}

bool hub_tls_pending(hub_tls_t *t)
{
    if (t->dev) {
        return (br_ssl_engine_current_state(&t->sc->eng) & BR_SSL_RECVAPP) != 0;
    }
    return mbedtls_ssl_get_bytes_avail(&t->ssl) > 0 || mbedtls_ssl_check_pending(&t->ssl);
}

const char *hub_tls_version(hub_tls_t *t)
{
    if (!t->dev) {
        return mbedtls_ssl_get_version(&t->ssl);
    }
    switch (br_ssl_engine_get_version(&t->sc->eng)) {
    case BR_TLS10: return "TLSv1.0";
    case BR_TLS11: return "TLSv1.1";
    case BR_TLS12: return "TLSv1.2";
    default:       return "?";
    }
}

const char *hub_tls_cipher(hub_tls_t *t)
{
    if (!t->dev) {
        return t->cipher;
    }
    switch (t->sc->eng.session.cipher_suite) {
    case BR_TLS_RSA_WITH_AES_256_CBC_SHA:    return "TLS_RSA_WITH_AES_256_CBC_SHA";
    case BR_TLS_RSA_WITH_AES_128_CBC_SHA:    return "TLS_RSA_WITH_AES_128_CBC_SHA";
    case BR_TLS_RSA_WITH_AES_256_CBC_SHA256: return "TLS_RSA_WITH_AES_256_CBC_SHA256";
    case BR_TLS_RSA_WITH_AES_128_CBC_SHA256: return "TLS_RSA_WITH_AES_128_CBC_SHA256";
    default:                                 return "?";
    }
}

void hub_tls_free(hub_tls_t *t)
{
    if (!t) {
        return;
    }
    if (t->dev) {
        free(t->sc);
        free(t->ibuf);
        free(t->obuf);
        key_put(t->key);
    } else {
        mbedtls_ssl_free(&t->ssl);
        mbedtls_ssl_config_free(&t->conf);
        mbedtls_x509_crt_free(&t->ca);
    }
    free(t);
}

void hub_tls_dev_stats(int *ok, int *fail)
{
    LOCK();
    if (ok) *ok = s_dev_ok;
    if (fail) *fail = s_dev_fail;
    UNLOCK();
}
