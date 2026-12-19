#!/usr/bin/env python3
"""Run bot-only Bank Robbery games on headless servers and report how the
rounds ended.

usage: bot-arena.py [options] [-- extra server args...]

Each game is a dedicated server with bots on both teams, run at a high
timescale until it has played the requested number of rounds. Games run
in parallel. The servers log "BR:" events (see g_main.c), which this
collects into per-round records.
"""

import argparse
import collections
import json
import os
import random
import shutil
import subprocess
import sys
import tempfile
import threading
import time

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
BR_MAPS = ["br_alamo_2", "br_backwater", "br_cobber", "br_comanchecanyon", "br_coyotebluff",
           "br_dawnfort", "br_durango", "br_elpaso", "br_farm", "br_hangemhigh", "br_lago",
           "br_lake", "br_mexico", "br_newtown", "br_nonamecity", "br_santacruz", "br_train",
           "br_ghosttown"]
BOTS = ["Clint", "Tuco", "Jane", "Sentenza", "Unknown", "ManWithNoName", "TheMexican", "Oakley"]
TEAM_NAMES = {1: "red", 2: "blue"}


def run_game(args, game_id, mapname, port, extra, results, lock):
    home = tempfile.mkdtemp(prefix="sgarena-")
    for spec in args.file:
        src, dest = spec.split("=", 1)
        dest = os.path.join(home, "smokinguns", dest)
        os.makedirs(os.path.dirname(dest), exist_ok=True)
        shutil.copy(src, dest)
    cmd = [args.server,
           "+set", "fs_basepath", args.basepath, "+set", "fs_homepath", home,
           "+set", "dedicated", "1", "+set", "net_port", str(port), "+set", "sv_pure", "0",
           "+set", "vm_game", "0", "+set", "g_gametype", "5", "+set", "sv_maxclients", "16",
           # timescale stretches each server frame, so raise sv_fps to keep
           # 50 ms game frames, or bots think and move in coarse steps
           "+set", "timescale", str(args.timescale), "+set", "sv_fps", str(int(20 * args.timescale)),
           "+set", "g_roundtime", str(args.roundtime),
           "+set", "bot_minplayers", "0", "+set", "g_doWarmup", "0",
           "+set", "bot_nochat", "1", "+set", "com_hunkmegs", "128"] + extra
    cmd += ["+map", mapname]
    names = BOTS[:]
    random.Random(game_id).shuffle(names)
    for i in range(args.bots * 2):
        team = "red" if i % 2 == 0 else "blue"
        skill = args.red_skill if team == "red" else args.blue_skill
        cmd += ["+addbot", names[i % len(names)], str(skill), team]

    rounds = []
    cur = None
    start = time.time()
    proc = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True, errors="replace", cwd=args.basepath)
    log = open(os.path.join(home, "server.log"), "w") if args.keep_logs else None
    try:
        for line in proc.stdout:
            if log:
                log.write(line)
            line = line.strip()
            if line.startswith("Kill:") and cur is not None:
                cur["kills"] += 1
            if line.startswith("BRDEC ") and cur is not None:
                # a learned-policy decision: client team option prob features...
                f = line.split()
                cur["decisions"].append([f[2], int(f[3]), float(f[4])] + [float(x) for x in f[5:]])
                continue
            if not line.startswith("BR: "):
                if "switched more than" in line and cur is not None:
                    cur["node_overflows"] += 1
                continue
            parts = line[4:].split()
            ev = parts[0]
            if ev == "round":
                cur = {"map": mapname, "game": game_id, "robbers": TEAM_NAMES.get(int(parts[3]), parts[3]),
                       "events": [], "kills": 0, "node_overflows": 0, "decisions": [],
                       "start": time.time()}
            elif cur is None:
                continue
            elif ev in ("gold", "breach", "escape"):
                cur["events"].append((ev, round(time.time() - cur["start"], 2)))
            elif ev == "result":
                cur["result"] = parts[1]
                cur["seconds"] = round((time.time() - cur["start"]) * args.timescale, 1)
                del cur["start"]
                rounds.append(cur)
                cur = None
                if len(rounds) >= args.rounds:
                    break
            if time.time() - start > args.game_timeout:
                break
    finally:
        proc.kill()
        proc.wait()
        if log:
            log.close()
            print(f"  log: {log.name}", file=sys.stderr)
        else:
            shutil.rmtree(home, ignore_errors=True)
    with lock:
        results.extend(rounds)
        if not args.quiet:
            print(f"  game {game_id} {mapname}: {len(rounds)} rounds, "
                  f"{collections.Counter(r['result'] for r in rounds).most_common()}", file=sys.stderr)


def summarize(rounds):
    n = len(rounds)
    if not n:
        return "no rounds"
    c = collections.Counter(r["result"] for r in rounds)
    gold = sum(1 for r in rounds if any(e[0] == "gold" for e in r["events"]))
    breach = sum(1 for r in rounds if any(e[0] == "breach" for e in r["events"]))
    overflow = sum(r["node_overflows"] for r in rounds)
    lines = [f"{n} rounds"]
    for k in ("robbed", "defenders_dead", "robbers_dead", "timeout", "tied"):
        lines.append(f"  {k:15s} {c.get(k, 0):4d}  {100 * c.get(k, 0) / n:5.1f}%")
    won = c.get("robbed", 0) + c.get("defenders_dead", 0)
    lines.append(f"  robbers won     {won:4d}  {100 * won / n:5.1f}%")
    lines.append(f"  vault breached  {breach:4d}  {100 * breach / n:5.1f}%")
    lines.append(f"  gold picked up  {gold:4d}  {100 * gold / n:5.1f}%")
    lines.append(f"  kills/round     {sum(r['kills'] for r in rounds) / n:6.2f}")
    lines.append(f"  node overflows  {overflow}")
    per_map = collections.defaultdict(collections.Counter)
    for r in rounds:
        per_map[r["map"]][r["result"]] += 1
    lines.append("  per map (robbed/total):")
    for m in sorted(per_map):
        tot = sum(per_map[m].values())
        lines.append(f"    {m:20s} {per_map[m]['robbed']:3d}/{tot:<3d} timeout {per_map[m]['timeout']}")
    return "\n".join(lines)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--server", default=os.path.join(ROOT, "build/RelWithDebInfo/smokinguns_dedicated"))
    ap.add_argument("--basepath", default=os.path.join(ROOT, "run"))
    ap.add_argument("--maps", default=",".join(BR_MAPS))
    ap.add_argument("--games", type=int, default=1, help="games per map")
    ap.add_argument("--rounds", type=int, default=6, help="rounds per game")
    ap.add_argument("--bots", type=int, default=3, help="bots per team")
    ap.add_argument("--red-skill", type=float, default=3)
    ap.add_argument("--blue-skill", type=float, default=3)
    ap.add_argument("--timescale", type=float, default=8)
    ap.add_argument("--roundtime", type=float, default=2)
    ap.add_argument("--parallel", type=int, default=max(1, os.cpu_count() - 2))
    ap.add_argument("--game-timeout", type=float, default=600)
    ap.add_argument("--json", help="write the per-round records here")
    ap.add_argument("--keep-logs", action="store_true")
    ap.add_argument("--file", action="append", default=[], metavar="SRC=DEST",
                    help="copy SRC to DEST under each server's smokinguns home directory")
    ap.add_argument("--quiet", action="store_true", help="print only the summary")
    ap.add_argument("--eval-file", help="add this run's totals, named by --label, to a JSON list "
                                        "(shown by scripts/download-page.py --evals)")
    ap.add_argument("--label", default="bots", help="name for --eval-file")
    args, extra = ap.parse_known_args()
    extra = [a for a in extra if a != "--"]

    jobs = [(m, g) for g in range(args.games) for m in args.maps.split(",")]
    results, lock = [], threading.Lock()
    sem = threading.Semaphore(args.parallel)
    threads = []

    def worker(i, m):
        with sem:
            run_game(args, i, m, 28000 + i, extra, results, lock)

    t0 = time.time()
    for i, (m, g) in enumerate(jobs):
        t = threading.Thread(target=worker, args=(i, m))
        t.start()
        threads.append(t)
    for t in threads:
        t.join()
    print(summarize(results))
    print(f"({time.time() - t0:.0f} s)")
    if args.eval_file and results:
        n = len(results)
        entry = {"name": args.label, "rounds": n,
                 "robbers_won": sum(r["result"] in ("robbed", "defenders_dead") for r in results) / n,
                 "robbed": sum(r["result"] == "robbed" for r in results) / n,
                 "breach": sum(any(e[0] == "breach" for e in r["events"]) for r in results) / n,
                 "gold": sum(any(e[0] == "gold" for e in r["events"]) for r in results) / n,
                 "date": time.strftime("%Y-%m-%d %H:%M")}
        try:
            entries = json.load(open(args.eval_file))
        except (OSError, ValueError):
            entries = []
        entries = [e for e in entries if e["name"] != args.label] + [entry]
        with open(args.eval_file, "w") as f:
            json.dump(entries, f, indent=1)
    if args.json:
        with open(args.json, "w") as f:
            json.dump(results, f, indent=1)


if __name__ == "__main__":
    main()
