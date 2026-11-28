/* hub_tls.c 를 PC 에서: ./tls_host server <port> <pem>  |  ./tls_host cloud <host> <port> <ca.pem> <cn> */
#include <arpa/inet.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include "hub_tls.h"

static uint8_t *slurp(const char *p, size_t *n)
{
    FILE *f = fopen(p, "rb");
    if (!f) return NULL;
    static uint8_t b[16384];
    *n = fread(b, 1, sizeof b, f);
    fclose(f);
    return b;
}
static double now(void) { struct timeval tv; gettimeofday(&tv, NULL); return tv.tv_sec + tv.tv_usec / 1e6; }

int main(int argc, char **argv)
{
    if (argc >= 4 && !strcmp(argv[1], "server")) {
        size_t n;
        uint8_t *pem = slurp(argv[3], &n);
        if (!pem || !hub_tls_srv_set_pem(pem, n)) { printf("KEY FAIL\n"); return 1; }
        int ls = socket(AF_INET, SOCK_STREAM, 0), one = 1;
        setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(atoi(argv[2])), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
        if (bind(ls, (void *)&a, sizeof a) || listen(ls, 4)) { perror("bind"); return 1; }
        printf("READY\n"); fflush(stdout);
        for (int conn = 0; conn < 20; conn++) {
            int fd = accept(ls, NULL, NULL);
            struct timeval tv = { .tv_sec = 5 };
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
            hub_tls_t *t = hub_tls_dev_new(fd);
            double t0 = now();
            int r = t ? hub_tls_handshake(t) : -999;
            if (r) { printf("HS FAIL %d\n", r); fflush(stdout); hub_tls_free(t); close(fd); continue; }
            printf("HS OK %s %s %.1fms\n", hub_tls_version(t), hub_tls_cipher(t), (now() - t0) * 1000); fflush(stdout);
            tv.tv_sec = 2; setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
            char buf[2048];
            long total = 0;
            for (;;) {   /* 메아리: select + pending (hub_proxy 와 같은 모양) */
                if (!hub_tls_pending(t)) {
                    fd_set rd; FD_ZERO(&rd); FD_SET(fd, &rd);
                    struct timeval tick = { .tv_sec = 3 };
                    int s = select(fd + 1, &rd, NULL, NULL, &tick);
                    if (s <= 0) break;
                }
                int k = hub_tls_read(t, buf, sizeof buf);
                if (k < 0) break;
                if (k == 0) continue;
                total += k;
                if (hub_tls_write(t, buf, k) != k) { printf("WRITE FAIL\n"); break; }
            }
            printf("CLOSED echoed=%ld\n", total); fflush(stdout);
            hub_tls_free(t); close(fd);
        }
        return 0;
    }
    if (argc >= 6 && !strcmp(argv[1], "cloud")) {
        size_t n;
        uint8_t *ca = slurp(argv[4], &n);
        if (!ca || !hub_tls_cli_init(ca, n, argv[5], argv[2])) { printf("CA FAIL\n"); return 1; }
        struct addrinfo *ai;
        if (getaddrinfo(argv[2], argv[3], NULL, &ai)) { printf("DNS FAIL\n"); return 1; }
        for (int i = 0; i < 2; i++) {      /* 두 번: 두 번째 세션도 검증되는지(CA 를 세션마다 읽는지) */
            int fd = socket(AF_INET, SOCK_STREAM, 0);
            if (connect(fd, ai->ai_addr, ai->ai_addrlen)) { perror("connect"); return 1; }
            struct timeval tv = { .tv_sec = 10 };
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
            hub_tls_t *t = hub_tls_cloud_new(fd);
            double t0 = now();
            int r = hub_tls_handshake(t);
            if (r) printf("CLOUD HS FAIL -0x%04x\n", -r);
            else printf("CLOUD HS OK %s %s %.0fms\n", hub_tls_version(t), hub_tls_cipher(t), (now() - t0) * 1000);
            if (!r) {   /* MQTT PINGREQ 하나 보내 본다(로그인 전이라 서버가 끊을 수 있음 — 쓰기만 확인) */
                unsigned char ping[2] = { 0xC0, 0x00 };
                printf("write=%d\n", hub_tls_write(t, ping, 2));
            }
            hub_tls_free(t); close(fd);
        }
        return 0;
    }
    printf("usage\n");
    return 2;
}
