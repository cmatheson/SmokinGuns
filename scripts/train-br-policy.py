#!/usr/bin/env python3
"""Train the Bank Robbery bots' option policy by self-play.

usage: train-br-policy.py [--iterations N] [--out FILE] [--resume FILE] [arena options]

Each iteration plays a round of bot-only games with scripts/bot-arena.py,
both teams sampling their options from the current policy, then improves
the policy from how the rounds went (PPO, a policy gradient method). The
policy is two small networks, one per team, read by code/game/ai_br.c from
botfiles/br_policy.txt.

A robber decision earns +1 if the robbers won the round and -1 if they
lost, plus a little for a breach and for taking the gold; defenders get
the opposite.
"""

import argparse
import json
import os
import subprocess
import sys
import tempfile
import time

import numpy as np

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
FEATURES = 16      # including the constant bias input
HIDDEN = 32
OPTIONS = 4
OPTION_NAMES = ["objective", "cover", "hunt", "regroup"]


class Net:
    def __init__(self, rng):
        self.w1 = rng.normal(0, 0.4, (HIDDEN, FEATURES))
        self.b1 = np.zeros(HIDDEN)
        self.w2 = rng.normal(0, 0.1, (OPTIONS, HIDDEN))
        # start out mostly following the scripted objective
        self.b2 = np.array([2.0, 0.0, 0.0, 0.0])

    def params(self):
        return [self.w1, self.b1, self.w2, self.b2]

    def forward(self, x):
        h = np.tanh(x @ self.w1.T + self.b1)
        z = h @ self.w2.T + self.b2
        z = z - z.max(axis=1, keepdims=True)
        p = np.exp(z)
        p /= p.sum(axis=1, keepdims=True)
        return h, p


class Adam:
    def __init__(self, params, lr):
        self.lr = lr
        self.m = [np.zeros_like(p) for p in params]
        self.v = [np.zeros_like(p) for p in params]
        self.t = 0

    def step(self, params, grads):
        self.t += 1
        for p, g, m, v in zip(params, grads, self.m, self.v):
            m *= 0.9
            m += 0.1 * g
            v *= 0.999
            v += 0.001 * g * g
            mh = m / (1 - 0.9 ** self.t)
            vh = v / (1 - 0.999 ** self.t)
            p -= self.lr * mh / (np.sqrt(vh) + 1e-8)


def save(nets, path):
    with open(path, "w") as f:
        f.write(f"{FEATURES} {HIDDEN} {OPTIONS}\n")
        for net in nets:
            for p in net.params():
                f.write(" ".join(f"{v:.6f}" for v in p.ravel()) + "\n")


def load(path, rng):
    vals = open(path).read().split()
    assert [int(v) for v in vals[:3]] == [FEATURES, HIDDEN, OPTIONS], "policy file size mismatch"
    vals = np.array([float(v) for v in vals[3:]])
    nets = [Net(rng), Net(rng)]
    i = 0
    for net in nets:
        for p in net.params():
            n = p.size
            p[...] = vals[i:i + n].reshape(p.shape)
            i += n
    return nets


def round_returns(r, shaping):
    """Return for robber decisions in a round; defenders get the negative."""
    res = r["result"]
    if res in ("robbed", "defenders_dead"):
        g = 1.0
    elif res in ("robbers_dead", "timeout"):
        g = -1.0
    else:
        g = 0.0
    evs = {e[0] for e in r["events"]}
    if "breach" in evs:
        g += shaping
    if "gold" in evs:
        g += 1.5 * shaping
    return g


def batch(rounds, shaping):
    data = {"R": [], "D": []}
    for r in rounds:
        g = round_returns(r, shaping)
        for d in r.get("decisions", []):
            team, option, prob = d[0], d[1], d[2]
            x = np.array(d[3:3 + FEATURES - 1] + [1.0])
            data[team].append((x, option, prob, g if team == "R" else -g))
    out = {}
    for team, rows in data.items():
        if not rows:
            continue
        x = np.stack([r[0] for r in rows])
        a = np.array([r[1] for r in rows])
        p_old = np.array([r[2] for r in rows])
        ret = np.array([r[3] for r in rows])
        out[team] = (x, a, p_old, ret)
    return out


def ppo_update(net, opt, x, a, p_old, ret, epochs, clip, entropy, minibatch, rng):
    adv = ret - ret.mean()
    std = adv.std()
    if std < 1e-6:
        return {}
    adv /= std
    n = len(a)
    stats = {}
    for _ in range(epochs):
        order = rng.permutation(n)
        for s in range(0, n, minibatch):
            idx = order[s:s + minibatch]
            xb, ab, pob, advb = x[idx], a[idx], p_old[idx], adv[idx]
            h, p = net.forward(xb)
            pa = p[np.arange(len(ab)), ab]
            ratio = pa / np.maximum(pob, 1e-6)
            # PPO: no gradient where the ratio is already clipped in the
            # direction the advantage pushes it
            active = ~(((ratio > 1 + clip) & (advb > 0)) | ((ratio < 1 - clip) & (advb < 0)))
            onehot = np.zeros_like(p)
            onehot[np.arange(len(ab)), ab] = 1
            # gradient of -(ratio * adv) with respect to the logits
            dz = -(active * advb * ratio)[:, None] * (onehot - p)
            # entropy bonus: gradient of -entropy
            logp = np.log(np.maximum(p, 1e-9))
            ent = -(p * logp).sum(axis=1, keepdims=True)
            dz += entropy * p * (logp + ent)
            dz /= len(ab)
            gw2 = dz.T @ h
            gb2 = dz.sum(axis=0)
            dh = dz @ net.w2 * (1 - h * h)
            gw1 = dh.T @ xb
            gb1 = dh.sum(axis=0)
            opt.step(net.params(), [gw1, gb1, gw2, gb2])
            stats = {"entropy": float(ent.mean()), "clipped": float(1 - active.mean())}
    return stats


def run_arena(args, policy_file, json_file, explore):
    cmd = [sys.executable, os.path.join(ROOT, "scripts/bot-arena.py"),
           "--rounds", str(args.rounds), "--games", str(args.games), "--quiet",
           "--json", json_file, "--file", f"{policy_file}=botfiles/br_policy.txt"]
    if args.maps:
        cmd += ["--maps", args.maps]
    if args.parallel:
        cmd += ["--parallel", str(args.parallel)]
    if args.timescale:
        cmd += ["--timescale", str(args.timescale)]
    cmd += ["--", "+set", "bot_br_policy", "1", "+set", "bot_br_record", "1",
            "+set", "bot_br_explore", str(explore)]
    out = subprocess.run(cmd, capture_output=True, text=True).stdout
    return json.load(open(json_file)), out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--iterations", type=int, default=30)
    ap.add_argument("--rounds", type=int, default=8, help="rounds per game")
    ap.add_argument("--games", type=int, default=1, help="games per map per iteration")
    ap.add_argument("--maps")
    ap.add_argument("--parallel", type=int)
    ap.add_argument("--timescale", type=int, help="game speed passed to bot-arena.py (25 or 50 keep 50 ms frames)")
    ap.add_argument("--lr", type=float, default=0.003)
    ap.add_argument("--epochs", type=int, default=4)
    ap.add_argument("--clip", type=float, default=0.2)
    ap.add_argument("--entropy", type=float, default=0.01)
    ap.add_argument("--shaping", type=float, default=0.2)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--resume", help="start from this policy file")
    ap.add_argument("--out", default=os.path.join(ROOT, "assets/botfiles/br_policy.txt"))
    ap.add_argument("--log", default="br-policy-training.jsonl", help="per-iteration statistics")
    ap.add_argument("--snapshots", action="store_true", help="also keep the policy after each iteration")
    args = ap.parse_args()

    rng = np.random.default_rng(args.seed)
    nets = load(args.resume, rng) if args.resume else [Net(rng), Net(rng)]
    opts = [Adam(n.params(), args.lr) for n in nets]
    work = tempfile.mkdtemp(prefix="brpolicy-")
    policy_file = os.path.join(work, "br_policy.txt")
    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)

    for it in range(args.iterations):
        t0 = time.time()
        save(nets, policy_file)
        rounds, _ = run_arena(args, policy_file, os.path.join(work, f"it{it}.json"), 1)
        data = batch(rounds, args.shaping)
        n = len(rounds)
        won = sum(r["result"] in ("robbed", "defenders_dead") for r in rounds)
        robbed = sum(r["result"] == "robbed" for r in rounds)
        gold = sum(any(e[0] == "gold" for e in r["events"]) for r in rounds)
        line = {"iteration": it, "rounds": n, "robbers_won": won / max(n, 1),
                "robbed": robbed / max(n, 1), "gold": gold / max(n, 1)}
        for t, team in enumerate("RD"):
            if team not in data:
                continue
            x, a, p_old, ret = data[team]
            line[f"{team}_decisions"] = len(a)
            line[f"{team}_options"] = [round(float((a == k).mean()), 3) for k in range(OPTIONS)]
            line[f"{team}_stats"] = ppo_update(nets[t], opts[t], x, a, p_old, ret, args.epochs,
                                               args.clip, args.entropy, 256, rng)
        line["seconds"] = round(time.time() - t0)
        print(json.dumps(line), flush=True)
        with open(args.log, "a") as f:
            f.write(json.dumps(line) + "\n")
        save(nets, args.out)
        if args.snapshots:
            save(nets, f"{args.out}.{it + 1}")


if __name__ == "__main__":
    main()
