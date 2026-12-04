#!/usr/bin/env python3
"""
Network relevance providers (#170): what rollback and the providers need.

Groups (--only <group>):
  portals      on maps with doors (q3dm2, q3dm8, q3dm12, q3dm14): save the
               relevance state, open a closed door as the game does, restore.
               The areas connect while it is open and not after, and the area
               bits and saved bytes are as they were (relevance_test).
  views        q3dm7 with two bots: with sv_relevance everyone, each client's
               view sends every candidate of the last snapshot; with bsp,
               fewer.
  interest     q3dm7 with two bots and sv_relevance interest (#170), budget
               4: relevance_test's interest checks pass (the budget holds,
               every ranked entity is updated within some frames with a
               snapshot every frame, 2nd or 3rd, save, run, restore, run
               gives the same state), and the budget cuts.
  client       a real client (headless where SDL's offscreen video driver
               works, else a small window, as on macOS: #304) on the
               loopback network, 20 s on q3dm17 with four bots, sv_relevance
               interest and budget 1, so most entities keep old states: it
               enters the game, gets its snapshots, and neither side reports
               a bad delta or a held state whose storage was reused.
               Skipped without a client build.
  fallback     an unknown sv_relevance warns and uses bsp.
  determinism  tests/determinism/run_determinism.py --snapshots (frames,
               snapshots and R lines) with each provider, on q3dm14, where
               bots open doors; interest with budget 4, so it cuts. With
               --against <binary>, bsp must also match that build, e.g. main
               without this change. And interest with a budget above any
               snapshot sends what bsp does: its snapshots match bsp's. With
               budget 4 it holds states back: the same entities as bsp (S
               lines) but other states (U lines).
  optin        trap_SetRelevance_KQ (#171), through this repo's game QVM
               (make qvm-pk3), whose g_relevance cvar passes "<provider>
               [parameters]" to it in GAME_INIT. Refused, changing nothing: an
               unknown provider, parameters bsp and everyone don't take, bad
               interest parameters, and any call after GAME_INIT. The choice
               ends with the module: map_restart without it, and the next map,
               use sv_relevance again. Then run_determinism.py --snapshots on
               q3dm14 for each provider: chosen by the game, with sv_relevance
               set to another one, it gives the same frames, snapshots and R
               lines as sv_relevance choosing it (interest with budget=4,
               against sv_interestBudget 64). Skipped without the QVM pk3
               beside --engine (exit status 2 with --only optin).

    make release
    tests/relevance/run_relevance.py [--basepath ~/Downloads/q3a] [--against <main build>/quake3e.ded.x64]

Needs retail baseq3 (pak0.pk3). Exit status 0 pass, 1 fail, 2 setup missing.
"""

import argparse
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(REPO, "tests", "common"))
from engine_launch import engine_command, engine_env, find_engine, headless_client  # noqa: E402  (tests/common: every harness starts the engine through it)
DOOR_MAPS = ["q3dm2", "q3dm8", "q3dm12", "q3dm14"]
PORTALS = re.compile(r"relevance_test: portals (\S+)(.*)")
VIEW = re.compile(r"relevance_test: view (\S+) client (\d+) relevant (\d+) of (\d+) linked")
INTEREST = re.compile(r"relevance_test: interest client (\d+) ranked (\d+) always (\d+) selected (\d+) budget (\d+) "
                      r"starve (\S+) \(all sent within (-?\d+) frames\) over (\d+) restore (\S+)")

results = []


def report(ok, name, detail):
    results.append(ok)
    print(f"{'pass' if ok else 'FAIL'} {name}: {detail}")


def engine_run(args, work, label, extra, timeout=90):
    home = os.path.join(work, label)
    os.makedirs(home, exist_ok=True)
    cmd = engine_command(args.engine, args.basepath, home) + [
           "+set", "sv_pure", "0", "+set", "dedicated", "1", "+set", "net_enabled", "0"] + extra + ["+quit"]
    try:
        r = subprocess.run(cmd, stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=timeout,
                           env=engine_env())
        return r.stdout + r.stderr
    except subprocess.TimeoutExpired:
        return "TIMEOUT"


def check_portals(args, work):
    for m in DOOR_MAPS:
        out = engine_run(args, work, f"portals-{m}", ["+map", m, "+wait", "5", "+relevance_test"])
        found = PORTALS.search(out)
        report(bool(found) and found.group(1) == "ok", f"portals/{m}",
               (found.group(1) + found.group(2)) if found else "no relevance_test line")


def check_views(args, work):
    for provider in ("bsp", "everyone"):
        out = engine_run(args, work, f"views-{provider}",
                         ["+set", "sv_relevance", provider, "+map", "q3dm7",
                          "+addbot", "sarge", "4", "+addbot", "doom", "4", "+wait", "50", "+relevance_test"])
        views = [(int(c), int(r), int(n)) for p, c, r, n in VIEW.findall(out) if p == provider]
        if len(views) < 2:
            report(False, f"views/{provider}", f"{len(views)} client views (wanted 2)")
            continue
        text = ", ".join(f"client {c} {r} of {n}" for c, r, n in views)
        if provider == "everyone":
            report(all(r == n for c, r, n in views), f"views/{provider}", f"every candidate sent: {text}")
        else:
            report(all(r < n for c, r, n in views), f"views/{provider}", f"the PVS leaves some out: {text}")


def check_interest(args, work):
    bots = ["+map", "q3dm7", "+addbot", "sarge", "4", "+addbot", "doom", "4", "+wait", "50", "+relevance_test"]
    out = engine_run(args, work, "interest", ["+set", "sv_relevance", "interest", "+set", "sv_interestBudget", "4"]
                     + bots, timeout=180)
    lines = INTEREST.findall(out)
    if len(lines) < 2:
        report(False, "interest/checks", f"{len(lines)} interest lines (wanted 2)")
        return
    for c, ranked, always, sel, budget, starve, within, over, restore in lines:
        ok = starve == "none" and over == "0" and restore == "ok" and int(sel) <= int(budget) \
            and int(sel) == min(int(ranked), int(budget))
        report(ok, f"interest/client {c}", f"ranked {ranked}, always {always}, selected {sel} of budget {budget}, "
               f"all sent within {within} frames, over budget {over}, restore {restore}")
    cut = any(int(r) > int(b) for c, r, a, s, b, *_ in lines)
    report(cut, "interest/cuts", "the budget left some out" if cut else "every client ranked no more than the budget")


def check_client(args, work):
    client = os.path.join(os.path.dirname(args.engine), os.path.basename(args.engine).replace(".ded", ""))
    if not os.path.isfile(client):
        print(f"skip client: no client build beside {args.engine}")
        return
    # the client's video driver, found before the port is chosen and the server binds it
    cenv, video = headless_client(client, args.basepath, os.path.join(work, "video-probe"), window=(320, 240))
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.bind(("127.0.0.1", 0))
        port = s.getsockname()[1]
    shome, chome = os.path.join(work, "client-server"), os.path.join(work, "client-client")
    os.makedirs(shome, exist_ok=True)
    os.makedirs(chome, exist_ok=True)
    scmd = engine_command(args.engine, args.basepath, shome) + [
        "+set", "sv_pure", "0", "+set", "dedicated", "1", "+set", "net_ip", "127.0.0.1", "+set", "net_port", str(port),
        "+set", "developer", "1", "+set", "sv_relevance", "interest", "+set", "sv_interestBudget", "1",
        "+map", "q3dm17", "+addbot", "sarge", "3", "+addbot", "doom", "3", "+addbot", "major", "3", "+addbot", "keel", "3"]
    slog_path = os.path.join(work, "client-server.log")
    slog = open(slog_path, "w")
    sp = subprocess.Popen(scmd, stdin=subprocess.DEVNULL, stdout=slog, stderr=subprocess.STDOUT, env=engine_env())
    try:
        time.sleep(3)
        ccmd = engine_command(client, args.basepath, chome) + [
            "+set", "sv_pure", "0", "+set", "s_initsound", "0", "+set", "r_mode", "-2", "+set", "com_maxfps", "125",
            "+set", "developer", "1", "+set", "cl_shownet", "1",
            "+set", "activeAction", "wait 2500; quit", "+connect", f"127.0.0.1:{port}"] + video
        try:
            r = subprocess.run(ccmd, stdin=subprocess.DEVNULL, capture_output=True, text=True, errors="replace",
                               timeout=90, env=cenv)
            out = r.stdout + r.stderr
        except subprocess.TimeoutExpired:
            out = "TIMEOUT"
    finally:
        sp.terminate()
        try:
            sp.wait(10)
        except subprocess.TimeoutExpired:
            sp.kill()
        slog.close()
    with open(slog_path, errors="replace") as f:
        sout = f.read()
    entered = out.find("entered the game")
    packets = 0
    for line in out[entered:].splitlines() if entered >= 0 else []:
        m = re.match(r"^((?:\d+ )+)", line)  # cl_shownet 1: message sizes
        if m:
            packets += len(m.group(1).split())
    bad = [l for l in (out + sout).splitlines()
           if re.search(r"delta|out of date|ERROR|overwritten", l, re.I) and "GL_" not in l]
    report(entered >= 0 and packets >= 100 and not bad, "client",
           f"entered {'yes' if entered >= 0 else 'NO'}, {packets} messages, "
           + (f"bad: {bad[:3]}" if bad else "no delta errors"))


def check_fallback(args, work):
    out = engine_run(args, work, "fallback", ["+set", "sv_relevance", "nonesuch", "+map", "q3dm17",
                                              "+addbot", "sarge", "4", "+wait", "20", "+relevance_test"])
    warned = 'no provider "nonesuch", using bsp' in out
    views = VIEW.findall(out)
    report(bool(warned and views and all(p == "bsp" for p, *_ in views)), "fallback",
           "warns and uses bsp" if warned else "no warning")


def check_determinism(args, work):
    script = os.path.join(REPO, "tests", "determinism", "run_determinism.py")
    base = [sys.executable, script, "--engine", args.engine, "--basepath", args.basepath,
            "--map", "q3dm14", "--snapshots"]
    runs = [("bsp", ["--relevance", "bsp"] + (["--against", args.against] if args.against else [])),
            ("everyone", ["--relevance", "everyone"]),
            ("interest", ["--relevance", "interest", "--set", "sv_interestBudget", "4"]),
            # a budget above any snapshot: interest sends what bsp does
            ("interest-as-bsp", ["--relevance", "interest", "--set", "sv_interestBudget", "256",
                                 "--against", args.engine, "--against-relevance", "bsp", "--no-seed-check"])]
    for name, extra in runs:
        r = subprocess.run(base + extra, capture_output=True, text=True)
        lines = [l for l in r.stdout.splitlines() if l.startswith(("PASS", "FAIL", "WARNING"))]
        report(r.returncode == 0, f"determinism/{name}", "; ".join(lines) or r.stdout[-300:])
    # budget 4 against bsp: the snapshots carry the same entities all the way (with the
    # states left out of the comparison), and the states do differ
    held = base + ["--relevance", "interest", "--set", "sv_interestBudget", "4", "--against", args.engine,
                   "--against-relevance", "bsp", "--no-seed-check"]
    r = subprocess.run(held + ["--against-skip", "update"], capture_output=True, text=True)
    same = "PASS: against matches" in r.stdout
    r2 = subprocess.run(held, capture_output=True, text=True)
    diverge = [l for l in r2.stdout.splitlines() if l.startswith("FAIL: against diverges")]
    report(r.returncode == 0 and same and bool(diverge), "determinism/interest-holds",
           ("the same entities as bsp for every frame; " if same else "entities DIFFER from bsp; ")
           + (diverge[0] if diverge else "interest at budget 4 sent exactly what bsp does: nothing held back"))


OPTIN = re.compile(r"(g_relevance|relevance_optin): trap_SetRelevance_KQ\( \"([^\"]*)\", \"([^\"]*)\" \) (\w+)")


def qvm_pk3(engine):
    """The QVM pk3 built beside the engine (make qvm-pk3)."""
    path = os.path.join(os.path.dirname(os.path.abspath(engine)), "baseq3", "zz-quake3e-game.pk3")
    return path if os.path.isfile(path) else None


def check_optin(args, work):
    pk3 = qvm_pk3(args.engine)
    if not pk3:
        print(f"skip optin: no baseq3/zz-quake3e-game.pk3 beside {args.engine} (make qvm-pk3)")
        if args.only == "optin":
            sys.exit(2)     # setup missing
        return

    def run(label, extra, cfg):
        home = os.path.join(work, label)
        os.makedirs(os.path.join(home, "baseq3"), exist_ok=True)
        shutil.copy(pk3, os.path.join(home, "baseq3"))
        with open(os.path.join(home, "baseq3", "optin.cfg"), "w") as f:
            f.write(cfg)
        return engine_run(args, work, label, extra + ["+map", "q3dm17", "+addbot", "sarge", "4",
                                                      "+wait", "5", "+exec", "optin.cfg"])

    # refused in GAME_INIT, and after it: sv_relevance everyone stays
    for name, value in [("unknown", "nonesuch"), ("bsp-params", "bsp budget=4"),
                        ("everyone-params", "everyone x"), ("interest-budget0", "interest budget=0"),
                        ("interest-unknown", "interest budget=4 far=9"),
                        ("interest-twice", "interest budget=4 budget=5"),
                        ("interest-weights", "interest weights=4,0,2"),
                        ("interest-word", "interest budget")]:
        out = run(f"optin-{name}", ["+set", "sv_relevance", "everyone", "+set", "g_relevance", value],
                  "wait 20\nrelevance_test\nrelevance_optin bsp\nrelevance_test\nquit\n")
        calls = OPTIN.findall(out)
        views = VIEW.findall(out)
        ok = ([c[3] for c in calls] == ["refused", "refused"] and len(views) == 2
              and all(v[0] == "everyone" for v in views))
        report(ok, f"optin/refuses-{name}",
               f"g_relevance \"{value}\": " + ", ".join(f"{c[0]} {c[3]}" for c in calls)
               + f"; views {sorted(set(v[0] for v in views))}")

    # accepted, overriding sv_relevance; ends with the module (map_restart, a new map)
    out = run("optin-lifetime", ["+set", "sv_relevance", "bsp", "+set", "g_relevance", "everyone"],
              "wait 20\nrelevance_test\nset g_relevance \"interest budget=3\"\nmap_restart 0\nwait 20\n"
              "relevance_test\nset g_relevance \"\"\nmap_restart 0\nwait 20\nrelevance_test\n"
              "set g_relevance everyone\nmap q3dm7\nwait 20\nrelevance_test\nset g_relevance \"\"\nmap q3dm17\n"
              "wait 20\nrelevance_test\nquit\n")
    seen = []
    for line in out.splitlines():
        v = VIEW.search(line)
        if v and v.group(2) == "0":
            seen.append(v.group(1))
        i = INTEREST.search(line)
        if i and i.group(1) == "0":
            seen.append(f"budget {i.group(5)}")
    want = ["everyone", "interest", "budget 3", "bsp", "everyone", "bsp"]
    report(seen == want, "optin/lifetime",
           f"views after map, map_restart (interest budget=3), map_restart (none), map, map: {seen}")

    # with sv_relevance interest too, the game's parameters end with the module:
    # map_restart without a choice is back to sv_interestBudget
    out = run("optin-lifetime-interest", ["+set", "sv_relevance", "interest", "+set", "sv_interestBudget", "64",
                                          "+set", "g_relevance", "interest budget=3"],
              "wait 20\nrelevance_test\nset g_relevance \"\"\nmap_restart 0\nwait 20\nrelevance_test\nquit\n")
    budgets = [i.group(5) for i in INTEREST.finditer(out) if i.group(1) == "0"]
    report(budgets == ["3", "64"], "optin/lifetime-interest",
           f"interest budgets after map (budget=3), map_restart (none): {budgets}")

    script = os.path.join(REPO, "tests", "determinism", "run_determinism.py")
    base = [sys.executable, script, "--engine", args.engine, "--basepath", args.basepath, "--map", "q3dm14",
            "--snapshots", "--pk3", pk3, "--no-seed-check", "--against", args.engine]
    runs = [("bsp", ["--relevance", "bsp", "--against-set", "sv_relevance", "everyone",
                     "--against-set", "g_relevance", "bsp"]),
            ("everyone", ["--relevance", "everyone", "--against-set", "sv_relevance", "bsp",
                          "--against-set", "g_relevance", "everyone"]),
            ("interest", ["--relevance", "interest", "--set", "sv_interestBudget", "4",
                          "--against-set", "sv_relevance", "bsp", "--against-set", "sv_interestBudget", "64",
                          "--against-set", "g_relevance", "interest budget=4"])]
    for name, extra in runs:
        try:
            r = subprocess.run(base + extra, capture_output=True, text=True, timeout=900)
        except subprocess.TimeoutExpired:
            report(False, f"optin/snapshots-{name}", "TIMEOUT")
            continue
        lines = [l for l in r.stdout.splitlines() if l.startswith(("PASS", "FAIL", "WARNING"))]
        report(r.returncode == 0 and any(l.startswith("PASS: against") for l in lines),
               f"optin/snapshots-{name}", "; ".join(lines) or r.stdout[-300:])


GROUPS = {"portals": check_portals, "views": check_views, "interest": check_interest, "client": check_client,
          "fallback": check_fallback,
          "determinism": check_determinism, "optin": check_optin}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--engine", help="dedicated server (default: find_engine in tests/common/engine_launch.py)")
    ap.add_argument("--basepath", default=os.environ.get("Q3_BASEPATH", "~/Downloads/q3a"))
    ap.add_argument("--against", help="another build's dedicated server, which bsp must match")
    ap.add_argument("--only", choices=sorted(GROUPS))
    args = ap.parse_args()
    args.basepath = os.path.expanduser(args.basepath)
    args.engine = args.engine or find_engine(dedicated=True)
    if not args.engine or not os.path.isfile(args.engine):
        print("Build the dedicated server first: make release BUILD_CLIENT=0", file=sys.stderr)
        return 2
    if not os.path.isfile(os.path.join(args.basepath, "baseq3", "pak0.pk3")):
        print(f"No baseq3/pak0.pk3 in {args.basepath}; pass --basepath.", file=sys.stderr)
        return 2

    work = tempfile.mkdtemp(prefix="q3relevance-")
    if "+" in work:
        print(f"The temporary folder {work} has a '+', which the engine reads as a command.", file=sys.stderr)
        return 2
    try:
        for name, fn in GROUPS.items():
            if not args.only or args.only == name:
                fn(args, work)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    print(f"{'all passed' if all(results) else 'FAILED'} ({len(results)} checks)")
    return 0 if all(results) else 1


if __name__ == "__main__":
    sys.exit(main())
