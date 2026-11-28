# BearSSL (MIT, Thomas Pornin — https://www.bearssl.org/) — 기기 쪽 TLS 1.1 서버(hub_tls.c).
# 린나이 기기는 TLS 1.1 + TLS_RSA_WITH_AES_*_CBC_SHA 만 쓰고, ESP-IDF 의 mbedTLS 3 은 TLS 1.1 이 없다.
# 원본 그대로(src·inc·LICENSE.txt). 받은 커밋은 UPSTREAM_COMMIT. 고치지 말고 새 커밋으로 통째로 바꿀 것.
file(GLOB_RECURSE BEARSSL_SRCS "${CMAKE_CURRENT_LIST_DIR}/src/*.c")
idf_component_register(SRCS ${BEARSSL_SRCS}
                       INCLUDE_DIRS "inc"
                       PRIV_INCLUDE_DIRS "src")
# 남의 코드라 경고는 끈다(IDF 는 -Werror=all). 운영체제 난수·시계는 쓰지 않는다 — 난수는 hub_tls.c 가 하드웨어 RNG 로 넣는다.
target_compile_options(${COMPONENT_LIB} PRIVATE -w -Wno-error -O2)
target_compile_definitions(${COMPONENT_LIB} PRIVATE BR_USE_URANDOM=0 BR_USE_GETENTROPY=0 BR_USE_WIN32_RAND=0 BR_RDRAND=0
                           BR_USE_UNIX_TIME=0 BR_USE_WIN32_TIME=0)
