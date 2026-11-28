#pragma once
/*
 * hub_tls -- 프록시의 TLS 두 쪽(hub_proxy.c 가 쓴다).
 *   기기 쪽  : 허브가 서버. 린나이 기기는 TLS 1.1 + TLS_RSA_WITH_AES_{128,256}_CBC_SHA 만 쓴다(확장 없음, 2026-11-28 실측).
 *              BearSSL(MIT) 로 받고, 핸드셰이크의 RSA 복호만 mbedTLS(C6 하드웨어 RSA 가속)에 맡긴다.
 *   클라우드 쪽: 허브가 클라이언트. mbedTLS 3(ESP-IDF 내장) TLS 1.2, 사설 CA 로 고정 + 인증서 이름 확인.
 * 둘 다 이미 연결된 블로킹 TCP 소켓 위에서 돈다. 읽기는 select 로 읽을 거리가 있다고 본 뒤에 부른다.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct hub_tls hub_tls_t;

/* 기기 쪽 서버 인증서+개인키(PEM 하나, 허브가 만든 자체 서명 RSA). 읽히면 새 연결부터 이 키를 쓴다. */
bool hub_tls_srv_set_pem(const uint8_t *pem, size_t len);

/* 클라우드 쪽 설정: CA(PEM), 서버 인증서의 실제 이름(CN), 접속 이름(SNI). 한 번만 부른다. */
bool hub_tls_cli_init(const uint8_t *ca_pem, size_t len, const char *cert_cn, const char *sni);

hub_tls_t *hub_tls_dev_new(int fd);       /* 기기 쪽 세션(메모리 부족·키 없음이면 NULL) */
hub_tls_t *hub_tls_cloud_new(int fd);     /* 클라우드 쪽 세션 */

/* 핸드셰이크. 0 = 성공, 음수 = 실패(BearSSL 오류는 -(오류 번호), I/O(끊김·시간 초과)는 -1, mbedTLS 는 그 값) */
int hub_tls_handshake(hub_tls_t *t);

/* 앱 데이터 읽기: >0 읽은 바이트, 0 = 아직 넘길 앱 데이터 없음(끊지 않는다), <0 = 끊김·오류 */
int hub_tls_read(hub_tls_t *t, void *buf, int cap);
/* 쓰기: n = 다 보냄, <0 = 실패 */
int hub_tls_write(hub_tls_t *t, const void *buf, int n);
/* 소켓에는 안 보이지만 TLS 가 이미 풀어 둔 앱 데이터가 있나(select 전에 확인) */
bool hub_tls_pending(hub_tls_t *t);

const char *hub_tls_version(hub_tls_t *t);   /* "TLSv1.1" 등 */
const char *hub_tls_cipher(hub_tls_t *t);    /* 암호 방식 이름 */
void hub_tls_free(hub_tls_t *t);             /* 세션만 지운다(소켓은 부른 쪽이 닫는다) */

/* 이번 부팅의 기기 쪽 핸드셰이크 성공·실패 수(OTA 시험 부팅의 자가 되돌리기가 본다) */
void hub_tls_dev_stats(int *ok, int *fail);
