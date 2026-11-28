"""기기 흉내: TLS 1.1, 기기와 같은 암호 4개(002f 0035 0005 0004). 메아리 크기별 확인."""
import socket, ssl, sys, time, warnings
warnings.filterwarnings("ignore")
port = int(sys.argv[1])
def ctx(ver_max=ssl.TLSVersion.TLSv1_1, ciphers="AES128-SHA:AES256-SHA:RC4-SHA:RC4-MD5"):
    c = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT); c.check_hostname = False; c.verify_mode = ssl.CERT_NONE
    c.minimum_version = ssl.TLSVersion.TLSv1; c.maximum_version = ver_max
    c.set_ciphers(ciphers + ":@SECLEVEL=0")
    c.options |= 0x4 | ssl.OP_NO_TICKET          # 옛 재협상 허용(BearSSL 은 확장 없이도 받는다), 티켓 없음
    return c
def run(name, sizes, **kw):
    s = socket.create_connection(("127.0.0.1", port), timeout=5)
    t0 = time.time()
    try:
        w = ctx(**kw).wrap_socket(s)
    except Exception as e:
        print(f"{name}: HANDSHAKE FAIL {e}"); return
    hs = (time.time() - t0) * 1000
    ok = True
    for n in sizes:
        data = bytes((i * 7 + n) & 0xff for i in range(n))
        w.sendall(data)
        got = b""
        while len(got) < n:
            d = w.recv(65536)
            if not d: break
            got += d
        if got != data:
            ok = False; print(f"  size {n}: MISMATCH got {len(got)}"); break
    print(f"{name}: {w.version()} {w.cipher()[0]} hs={hs:.0f}ms echo {'OK' if ok else 'FAIL'} sizes={sizes}")
    w.close()
run("device-like TLS1.1", [2, 136, 258, 1000, 2048])
run("TLS1.0", [100], ver_max=ssl.TLSVersion.TLSv1)
run("TLS1.2 SHA256", [100, 2000], ver_max=ssl.TLSVersion.TLSv1_2, ciphers="AES256-SHA256")
run("record > 2KB (expect fail)", [3000])
run("only RC4 (expect fail)", [10], ciphers="RC4-SHA:RC4-MD5")
