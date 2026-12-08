#!/usr/bin/env python3
"""Test runner: runs src/init.lua on the integration_test harness from SmartThings lua_libs.

  python3 test/run_tests.py <lua_libs dir> [-v]      (or the ST_LUA_LIBS environment variable)

lua_libs: unpack lua_libs-api_vNN.tar.gz from https://github.com/SmartThingsCommunity/SmartThingsEdgeDrivers/releases
Lua 5.3 comes from the Python lupa package (pip install lupa).
The harness exits 0 even on failure, so the result is read from the "Passed N of M" line.
-v prints the full harness log.
"""
import glob
import os
import re
import subprocess
import sys

here = os.path.dirname(os.path.abspath(__file__))
src = os.path.join(os.path.dirname(here), "src")


def run_one(path, libs):
    """Run one test file in this process (the harness may call os.exit)."""
    from lupa import lua53
    os.chdir(src)                       # the harness looks for ../profiles and init.lua from here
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
        sys.exit("give the lua_libs dir: python3 test/run_tests.py <lua_libs dir>")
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
        print(f"{os.path.basename(path)}: {m.group(0) if m else 'no result line'} → {'PASS' if ok else 'FAIL'}")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
