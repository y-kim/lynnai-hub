#!/usr/bin/env python3
"""드라이버 시험 실행기: SmartThings lua_libs 의 integration_test 틀로 src/init.lua 를 돌린다.

  python3 test/run_tests.py <lua_libs 폴더> [-v]      (또는 환경 변수 ST_LUA_LIBS)

lua_libs 는 https://github.com/SmartThingsCommunity/SmartThingsEdgeDrivers/releases 의
lua_libs-api_vNN.tar.gz 를 풀어 쓴다. Lua 5.3 은 파이썬 lupa 가 들고 있는 것을 쓴다(pip install lupa).
시험 틀은 실패해도 종료 코드를 0 으로 내므로, 출력의 "Passed N of M" 을 읽어 판정한다.
-v 를 붙이면 틀의 기록 전체를 보인다.
"""
import glob
import os
import re
import subprocess
import sys

here = os.path.dirname(os.path.abspath(__file__))
src = os.path.join(os.path.dirname(here), "src")


def run_one(path, libs):
    """시험 파일 하나를 이 프로세스에서 돌린다(틀이 os.exit 를 부를 수 있다)."""
    from lupa import lua53
    os.chdir(src)                       # 틀이 ../profiles 와 init.lua 를 여기서 찾는다
    L = lua53.LuaRuntime(unpack_returned_tuples=True)
    L.globals().package.path = ";".join(
        [f"{src}/?.lua", f"{src}/?/init.lua", f"{libs}/?.lua", f"{libs}/?/init.lua"])
    L.globals().arg = L.table_from({0: path})
    try:
        L.execute(open(path, encoding="utf-8").read())
    except Exception as e:              # noqa: BLE001
        print("LUA ERROR:", e)
        sys.exit(1)


def main():
    args = [a for a in sys.argv[1:] if a != "-v"]
    verbose = "-v" in sys.argv[1:]
    if args[:1] == ["--one"]:
        return run_one(args[1], args[2])
    libs = os.path.abspath(args[0] if args else os.environ.get("ST_LUA_LIBS", ""))
    if not os.path.isdir(os.path.join(libs, "st")):
        sys.exit("lua_libs 폴더를 알려 주세요: python3 test/run_tests.py <lua_libs 폴더>")
    failed = False
    for path in sorted(glob.glob(os.path.join(here, "test_*.lua"))):
        p = subprocess.run([sys.executable, os.path.abspath(__file__), "--one", path, libs],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        out = p.stdout.decode("utf-8", "replace")
        m = re.search(r"Passed (\d+) of (\d+) tests", out)
        ok = p.returncode == 0 and m is not None and m.group(1) == m.group(2) and m.group(2) != "0"
        failed = failed or not ok
        if verbose or not ok:
            print(out)
        else:
            for line in out.splitlines():
                if line.startswith(("Running test", "PASSED", "FAILED")):
                    print(line)
        print(f"{os.path.basename(path)}: {m.group(0) if m else '결과 줄 없음'} → {'통과' if ok else '실패'}")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
