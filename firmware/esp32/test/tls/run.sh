#!/bin/sh
# hub_tls.c 를 PC(리눅스)에서 시험한다 — 기기 없이.
#   기기 쪽: BearSSL 서버에 파이썬이 기기 흉내(TLS 1.1, 기기와 같은 암호 4개)로 붙어 메아리를 확인.
#   클라우드 쪽: 실제 www.rkiot.net:8883 에 mbedTLS 로 핸드셰이크(사설 CA·인증서 이름 확인), 틀린 이름은 거절되는지.
# 필요: gcc, cmake, openssl, python3, ESP-IDF(IDF_PATH — 그 안의 mbedTLS 를 PC 용으로 빌드). 인터넷(클라우드 시험).
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
ESP=$HERE/../..
OUT=${OUT:-/tmp/lynnai-tls-test}
: "${IDF_PATH:?IDF_PATH 가 필요합니다(. ~/esp/esp-idf/export.sh)}"
mkdir -p "$OUT/br" "$OUT/mb"
# BearSSL(저장소에 든 것)
if [ ! -f "$OUT/br/libbearssl.a" ]; then
  for f in $(find "$ESP/components/bearssl/src" -name '*.c'); do
    gcc -O2 -w -I"$ESP/components/bearssl/inc" -I"$ESP/components/bearssl/src" -c "$f" -o "$OUT/br/$(basename "$f" .c).o"
  done
  ar rcs "$OUT/br/libbearssl.a" "$OUT"/br/*.o
fi
# mbedTLS(ESP-IDF 에 든 것, PC 기본 설정)
if [ ! -f "$OUT/mb/library/libmbedtls.a" ]; then
  cmake -S "$IDF_PATH/components/mbedtls/mbedtls" -B "$OUT/mb" -DENABLE_TESTING=OFF -DENABLE_PROGRAMS=OFF -DGEN_FILES=OFF \
        -DCMAKE_BUILD_TYPE=Release >/dev/null
  make -C "$OUT/mb" -j"$(nproc)" mbedtls mbedx509 mbedcrypto >/dev/null
fi
gcc -O1 -g -Wall -Wno-unused-parameter -DHUB_TLS_HOST -I"$ESP/main" -I"$ESP/components/bearssl/inc" \
    -I"$IDF_PATH/components/mbedtls/mbedtls/include" -o "$OUT/tls_host" "$HERE/tls_host.c" "$ESP/main/hub_tls.c" \
    "$OUT/br/libbearssl.a" "$OUT/mb/library/libmbedtls.a" "$OUT/mb/library/libmbedx509.a" "$OUT/mb/library/libmbedcrypto.a" -lpthread
# 허브가 만드는 것과 같은 모양의 자체 서명 인증서(RSA-2048, PKCS#1 키)
openssl genrsa -traditional -out "$OUT/key.pem" 2048 2>/dev/null
openssl req -new -x509 -key "$OUT/key.pem" -subj "/C=KR/O=rkiot/CN=rkiot.net" -days 9000 -out "$OUT/crt.pem" 2>/dev/null
cat "$OUT/crt.pem" "$OUT/key.pem" > "$OUT/srv.pem"

echo "== 기기 쪽(BearSSL 서버)"
PORT=18883
"$OUT/tls_host" server $PORT "$OUT/srv.pem" > "$OUT/srv.log" 2>&1 &
SP=$!
sleep 0.5
python3 "$HERE/devclient.py" $PORT || true
sleep 0.5
kill $SP 2>/dev/null || true
grep -v '^I hub_tls' "$OUT/srv.log"

echo "== 클라우드 쪽(mbedTLS, www.rkiot.net)"
"$OUT/tls_host" cloud www.rkiot.net 8883 "$ESP/main/cloud_ca.crt" dev2.ckpush.com | grep -v '^I hub_tls'
echo "-- 틀린 인증서 이름은 거절돼야 함"
"$OUT/tls_host" cloud www.rkiot.net 8883 "$ESP/main/cloud_ca.crt" wrong.example 2>&1 | grep -v '^I hub_tls' | head -2
