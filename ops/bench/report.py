#!/usr/bin/env python3
"""Turn a benchmark run's files (downloaded from S3 into OUT) into the PR comment.

usage: report.py OUT RUN_URL > comment.md
"""
import json, os, re, sys

out, run_url = sys.argv[1], sys.argv[2]
p = lambda *a: os.path.join(out, *a)

ev = {}
holds = []
if os.path.exists(p("events.txt")):
    for line in open(p("events.txt")):
        k, _, v = line.strip().partition("=")
        if k == "hold_rc":
            holds.append(v)
        ev[k] = v

def load(name):
    try:
        return json.load(open(p(name)))
    except Exception:
        return None

def tail(name, n=40):
    try:
        lines = open(p(name), errors="replace").read().splitlines()
    except Exception:
        return ""
    return "\n".join(lines[-n:])

status = ev.get("status", "driver_error")
sha = ev.get("sha", os.environ.get("SHA", "?"))[:7]
score = int(ev.get("score", 0) or 0)
ramp = load("ramp.json")

L = []
reasons = {
    "install_failed": "`install.sh` failed",
    "build_failed": "`build.sh` failed or took longer than 10 minutes",
    "setup_failed": "`setup.sh` failed",
    "missing_scripts": "no `run.sh` in the submission folder",
    "checkout_failed": "the commit couldn't be checked out",
    "no_udp_bind": "the server didn't bind UDP port 7000 within 30 seconds",
    "not_conformant": "the conformance check failed",
    "server_unreachable": "the server box never came up (infrastructure problem, not your entry)",
    "driver_error": "the benchmark itself broke (infrastructure problem, not your entry)",
}
if status == "done":
    L.append(f"## Official benchmark: **{score:,} players**")
else:
    L.append("## Official benchmark: no score")
    L.append(f"Stopped because {reasons.get(status, status)}.")
L.append("")
L.append(f"Commit `{sha}` · server AWS `c6in.2xlarge`, load generator `c6in.8xlarge` · "
         f"HOTSPOT_SEED `{ev.get('seed', '?')}` · [run log]({run_url})")
L.append("")

if "check_rc" in ev:
    L.append(f"**Conformance check** (200 bots, 120 s): {'PASS' if ev['check_rc'] == '0' else 'FAIL'}")
    if ev["check_rc"] != "0":
        L += ["", "<details><summary>check output</summary>", "", "```", tail("check.log", 60), "```", "</details>"]
    L.append("")

def fmt_vis(v):
    return f"{100 * v:.2f}%" if isinstance(v, (int, float)) else "?"

if ramp:
    L.append(f"**Ramp** (+1,000 players a minute, each step judged over its last 45 s): best step **{ramp['score']:,}**")
    L.append("")
    L.append("| players | verdict | tick p95 | tick p99 | visibility | why it failed |")
    L.append("|---:|---|---:|---:|---:|---|")
    for s in ramp.get("steps", []):
        why = "; ".join(s.get("failures", []))[:200]
        L.append(f"| {s['players']:,} | {s['verdict']} | {s.get('tick_p95', '?')} ms | {s.get('tick_p99', '?')} ms | {fmt_vis(s.get('visibility'))} | {why} |")
    if not ramp.get("valid", True):
        L.append("")
        L.append("Ramp invalid: " + "; ".join(ramp.get("odds_notes", [])))
    L.append("")

if holds:
    L.append("**5-minute holds** (fresh server each, stepping down 1,000 until one passes):")
    L.append("")
    L.append("| players | result | tick p95 | tick p99 | visibility | bytes/player/s | why it failed |")
    L.append("|---:|---|---:|---:|---:|---:|---|")
    seen = []
    for h in holds:
        n = int(h.split(":")[0])
        if n in seen:
            continue
        seen.append(n)
        j = load(f"hold{n}.json")
        if not j or not j.get("steps"):
            L.append(f"| {n:,} | no report | | | | | |")
            continue
        s = j["steps"][0]
        res = "**pass**" if j.get("score") == n else ("void" if j.get("void") else "fail")
        why = "; ".join(s.get("failures", []) + ([] if j.get("valid") else j.get("odds_notes", [])))[:200]
        L.append(f"| {n:,} | {res} | {s.get('tick_p95', '?')} ms | {s.get('tick_p99', '?')} ms | {fmt_vis(s.get('visibility'))} | {j.get('bytes_per_player_s', 0):,} | {why} |")
    L.append("")

if status in ("install_failed", "build_failed", "setup_failed"):
    log = {"install_failed": "install.log", "build_failed": "build.log", "setup_failed": "setup.log"}[status]
    L += ["<details><summary>" + log + " (last 40 lines)</summary>", "", "```", tail(log), "```", "</details>", ""]

ena = open(p("ena_after.txt")).read() if os.path.exists(p("ena_after.txt")) else ""
drops = [l.strip() for l in ena.splitlines() if "exceeded" in l and re.search(r":\s*[1-9]", l)]
if drops:
    L.append("Note: the server's network card hit AWS bandwidth limits during the run (`" + "`, `".join(drops) + "`).")
    L.append("")

L.append("<sub>Score = the highest player count that passes the 5-minute hold (docs/CORE.md → Scoring). "
         "Benchmarks run when a maintainer adds the `benchmark` label; a new commit needs a new label.</sub>")
print("\n".join(L))
