#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""
Asset pipeline tests (#41): the test map kqcook1 cooked with the pinned tools.

    python3 tools/assets/build_maptools.py        # once
    python3 tests/assets/run_asset_tests.py
    python3 tests/assets/run_asset_tests.py --only cook --json report.json
    python3 tests/assets/run_asset_tests.py --update-golden

Groups:
  cook   (#140) cooks tests/assets/content's kqcook1 twice, into two folders
         at different depths, and checks that the BSP and AAS are
         byte-identical, and that their SHA-256 match this build's goldens in
         tests/assets/golden.json (key: <os>-<arch>, e.g. linux-x86_64).

Exit status 0 pass, 1 fail, 2 setup missing (tools not built: run
tools/assets/build_maptools.py).
"""

import argparse
import json
import os
import platform
import shutil
import sys
import tempfile
import time

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(REPO, "tools", "assets"))
import cook_map  # noqa: E402

CONTENT = os.path.join(REPO, "tests", "assets", "content")
GOLDEN = os.path.join(REPO, "tests", "assets", "golden.json")
MAP = "kqcook1"


def build_key():
    machine = platform.machine().lower()
    machine = {"amd64": "x86_64", "arm64": "aarch64"}.get(machine, machine)
    return f"{platform.system().lower()}-{machine}"


def load_golden():
    if os.path.isfile(GOLDEN):
        with open(GOLDEN, encoding="utf-8") as f:
            return json.load(f)
    return {}


def test_cook(args, work, results):
    """Two cooks are byte-identical and match the goldens."""
    first = cook_map.cook(CONTENT, MAP, os.path.join(work, "a"), args.tools)
    second = cook_map.cook(CONTENT, MAP, os.path.join(work, "b", "deeper", "still"), args.tools)
    identical = True
    for name in sorted(first["files"]):
        same = first["files"][name] == second["files"][name]
        identical = identical and same
        results.append({"case": f"cook/identical/{name}", "pass": same,
                        "detail": first["files"][name] if same else f"{first['files'][name]} vs {second['files'][name]}"})

    key = build_key()
    golden = load_golden()
    if args.update_golden:
        if not identical:
            results.append({"case": "cook/golden", "pass": False, "detail": "two cooks differ; goldens not recorded"})
            return
        golden.setdefault(key, {})[MAP] = {"tools": first["tools"], "compilers": first["compilers"],
                                           "files": first["files"]}
        with open(GOLDEN, "w", encoding="utf-8") as f:
            json.dump(golden, f, indent=2, sort_keys=True)
            f.write("\n")
        results.append({"case": "cook/golden", "pass": True, "detail": f"recorded {key}"})
        return
    want = golden.get(key, {}).get(MAP)
    if want is None:
        results.append({"case": "cook/golden", "pass": False,
                        "detail": f"no golden for {key}; record it with --update-golden"})
        return
    if want["tools"] != first["tools"]:
        results.append({"case": "cook/golden", "pass": False,
                        "detail": f"goldens were recorded with tools {want['tools']}, these are {first['tools']}"})
        return
    hint = ""
    if want.get("compilers") != first["compilers"]:
        hint = f" (goldens built with {want.get('compilers')}, these tools with {first['compilers']})"
    for name, digest in sorted(first["files"].items()):
        ok = want["files"].get(name) == digest
        results.append({"case": f"cook/golden/{name}", "pass": ok,
                        "detail": digest if ok else f"{digest}, golden {want['files'].get(name)}{hint}"})


GROUPS = {"cook": test_cook}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--tools", default=cook_map.DEFAULT_TOOLS, help="the --prefix given to build_maptools.py")
    ap.add_argument("--only", choices=sorted(GROUPS), help="run one group")
    ap.add_argument("--update-golden", action="store_true", help="record this build's cook hashes")
    ap.add_argument("--json", help="write the results here")
    ap.add_argument("--keep", action="store_true", help="keep the work folder")
    args = ap.parse_args()

    try:
        cook_map.tool_paths(args.tools)
    except (FileNotFoundError, cook_map.CookError) as e:
        print(e, file=sys.stderr)
        return 2

    work = tempfile.mkdtemp(prefix="q3assets-")
    results = []
    start = time.time()
    try:
        for name in [args.only] if args.only else sorted(GROUPS):
            try:
                GROUPS[name](args, os.path.join(work, name), results)
            except (cook_map.CookError, OSError) as e:
                results.append({"case": name, "pass": False, "detail": str(e)})
    finally:
        if args.keep:
            print(f"work folder: {work}")
        else:
            shutil.rmtree(work, ignore_errors=True)

    for r in results:
        print(f"{'pass' if r['pass'] else 'FAIL'} {r['case']}: {r['detail']}")
    failed = [r for r in results if not r["pass"]]
    print(f"{'FAILED' if failed else 'all passed'} ({len(results)} checks, {time.time() - start:.0f} s)")
    if args.json:
        with open(args.json, "w", encoding="utf-8") as f:
            json.dump({"build": build_key(), "results": results}, f, indent=2)
            f.write("\n")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
