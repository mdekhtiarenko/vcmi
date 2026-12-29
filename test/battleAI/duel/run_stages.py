#!/usr/bin/env python3
"""Runs the stage duels of AIDuelTest and writes results.tsv, armies.tsv and report.md.

Every battle is one `vcmitest` process (AIDuelTest.WholeBattleBetweenTwoAIs), configured through VCMI_DUEL_* variables.
The stages live in stages/<name>/stage.json, shared settings in duel.json. Army sizes are computed by the test itself
from the game data, so nothing derived from the game files is stored in the repository. Results go to results/ (ignored by git).
"""
import argparse
import concurrent.futures
import json
import math
import os
import re
import shutil
import subprocess
import sys
import threading
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[2]
FIELDS = ["stage", "variant", "a", "b", "orient", "seed", "winner", "winner_faction", "rounds", "actions", "ms",
          "l_start", "l_kept", "r_start", "r_kept", "rejected", "rc"]


def load_config():
    cfg = json.loads((HERE / "duel.json").read_text())
    stages = {}
    for d in sorted((HERE / "stages").iterdir()):
        if (d / "stage.json").is_file():
            stages[d.name] = json.loads((d / "stage.json").read_text())
    return cfg, dict(sorted(stages.items(), key=lambda kv: (kv[1]["weeks"], kv[1]["levels"])))


def job_list(cfg, stage, st, seeds):
    """Every unordered pair of factions (mirrors included), each in both orientations, equal and with a bonus for the first faction."""
    f = cfg["factions"]
    jobs = []
    for variant in ("equal", "unequal"):
        for i in range(len(f)):
            for j in range(i, len(f)):
                for orient in (0, 1):
                    for seed in range(1, seeds + 1):
                        jobs.append(dict(stage=stage, variant=variant, a=f[i], b=f[j], orient=orient, seed=seed,
                                         bonus=st["unequalBonusPercent"] if variant == "unequal" else 0, st=st))
    return jobs


def key(j):
    return (j["stage"], j["variant"], j["a"], j["b"], str(j["orient"]), str(j["seed"]))


def run_job(j, cfg, args):
    left, right = (j["a"], j["b"]) if j["orient"] == 0 else (j["b"], j["a"])
    bonus_a = j["bonus"]
    env = dict(os.environ,
               VCMI_DUEL_STAGE=j["stage"], VCMI_DUEL_LEVELS=str(j["st"]["levels"]), VCMI_DUEL_WEEKS=str(j["st"]["weeks"]),
               VCMI_DUEL_UPGRADED="1" if j["st"]["upgraded"] else "0", VCMI_DUEL_HERO=cfg["hero"],
               VCMI_DUEL_FACTION_L=left, VCMI_DUEL_FACTION_R=right,
               VCMI_DUEL_BONUS_L=str(bonus_a if j["orient"] == 0 else 0), VCMI_DUEL_BONUS_R=str(0 if j["orient"] == 0 else bonus_a),
               VCMI_DUEL_LEFT=args.ai_left, VCMI_DUEL_RIGHT=args.ai_right, VCMI_DUEL_SEED=str(j["seed"]))
    cmd = [str(args.bin), "--gtest_filter=AIDuelTest.WholeBattleBetweenTwoAIs"]
    if args.mem_limit and shutil.which("systemd-run"):
        cmd = ["systemd-run", "--user", "--scope", "--quiet", "-p", f"MemoryMax={args.mem_limit}", "-p", "MemorySwapMax=0", "env"] + \
              [f"{k}={v}" for k, v in env.items() if k.startswith("VCMI_")] + cmd
    try:
        p = subprocess.run(cmd, cwd=Path(args.bin).parent, env=env, capture_output=True, text=True, timeout=args.timeout)
        out, rc = p.stdout + p.stderr, p.returncode
    except subprocess.TimeoutExpired:
        out, rc = "", 124
    res = re.search(r"DUEL_RESULT .*", out)
    row = dict(stage=j["stage"], variant=j["variant"], a=j["a"], b=j["b"], orient=j["orient"], seed=j["seed"], rc=rc,
               rejected=len(re.findall(r"DUEL_REJECTED", out)), winner="", winner_faction="")
    if res:
        kv = dict(x.split("=", 1) for x in res.group(0).split()[1:] if "=" in x)
        w = kv["winner"]
        row.update(winner=w, winner_faction=left if w == "L" else right if w == "R" else "", rounds=kv["rounds"], actions=kv["actions"],
                   ms=kv["ms"], l_start=kv.get("L_ai_start", ""), l_kept=kv.get("L_ai_kept", ""),
                   r_start=kv.get("R_ai_start", ""), r_kept=kv.get("R_ai_kept", ""))
    armies = re.findall(r"DUEL_ARMY .*", out)
    return row, armies, (out if rc != 0 or not res else "")


# ---------- statistics ----------
def wilson(k, n, z=1.96):
    if n == 0:
        return 0.0, 0.0
    p = k / n
    d = 1 + z * z / n
    c = p + z * z / (2 * n)
    m = z * math.sqrt(p * (1 - p) / n + z * z / (4 * n * n))
    return (c - m) / d, (c + m) / d


def binom_p(k, n):
    """Two-sided exact binomial p-value against 0.5"""
    if n == 0:
        return 1.0
    pk = [math.comb(n, i) for i in range(n + 1)]
    limit = pk[k]
    return min(1.0, sum(x for x in pk if x <= limit) / 2 ** n)


def pct(k, n):
    lo, hi = wilson(k, n)
    return f"{100 * k / n:.1f}% [{100 * lo:.1f}; {100 * hi:.1f}]" if n else "-"


def read_rows(path):
    rows = []
    if path.exists():
        for line in path.read_text().splitlines()[1:]:
            rows.append(dict(zip(FIELDS, line.split("\t"))))
    return rows


def kept_share(rows):
    shares = []
    for r in rows:
        if r["winner"] == "L" and r["l_start"]:
            shares.append(int(r["l_kept"]) / int(r["l_start"]))
        elif r["winner"] == "R" and r["r_start"]:
            shares.append(int(r["r_kept"]) / int(r["r_start"]))
    return shares


def mean_ci(xs):
    if not xs:
        return "-"
    m = sum(xs) / len(xs)
    sd = math.sqrt(sum((x - m) ** 2 for x in xs) / (len(xs) - 1)) if len(xs) > 1 else 0
    h = 1.96 * sd / math.sqrt(len(xs))
    return f"{100 * m:.1f}% ±{100 * h:.1f} (n={len(xs)})"


def short(f):
    return f.split(":")[-1]


def report(out_dir, cfg, stages, args):
    rows = read_rows(out_dir / "results.tsv")
    L = []
    L.append(f"# Duel stages report\n\nAI: {args.ai_left} (left) vs {args.ai_right} (right); hero {cfg['hero']} on both sides; "
             f"{len(rows)} battles; failures (rc != 0): {sum(1 for r in rows if r['rc'] != '0')}; rejected moves: "
             f"{sum(int(r['rejected']) for r in rows)}.\n")
    for stage, st in stages.items():
        sr = [r for r in rows if r["stage"] == stage]
        if not sr:
            continue
        L.append(f"## {stage}: {st['description']}\n")
        eq = [r for r in sr if r["variant"] == "equal" and r["rc"] == "0"]
        un = [r for r in sr if r["variant"] == "unequal" and r["rc"] == "0"]
        draws = sum(1 for r in sr if r["winner"] == "draw")
        # side bias in equal fights
        lw = sum(1 for r in eq if r["winner"] == "L")
        rw = sum(1 for r in eq if r["winner"] == "R")
        L.append(f"**Equal armies** ({len(eq)} battles, draws {sum(1 for r in eq if r['winner']=='draw')}): left side wins {pct(lw, lw + rw)}, "
                 f"p={binom_p(lw, lw + rw):.3g} against 50%.\n")
        # per faction, mirrors excluded
        L.append("Win rate per faction, equal armies, mirrors excluded (95% Wilson interval, exact binomial p against 50%, "
                 f"significant after Bonferroni at p < {0.05 / len(cfg['factions']):.4f}):\n")
        L.append("| faction | wins/games | win rate | p |\n|---|---|---|---|")
        for f in cfg["factions"]:
            g = [r for r in eq if r["a"] != r["b"] and f in (r["a"], r["b"]) and r["winner"] in ("L", "R")]
            w = sum(1 for r in g if r["winner_faction"] == f)
            p = binom_p(w, len(g))
            L.append(f"| {short(f)} | {w}/{len(g)} | {pct(w, len(g))} | {p:.3g}{' *' if p < 0.05 / len(cfg['factions']) else ''} |")
        L.append("")
        L.append("Pair matrix, equal armies: wins of the row faction out of games against the column faction (both sides, all seeds)\n")
        fs = cfg["factions"]
        L.append("| | " + " | ".join(short(f) for f in fs) + " |\n|---|" + "---|" * len(fs))
        for f in fs:
            cells = []
            for g2 in fs:
                if f == g2:
                    cells.append("-")
                    continue
                g = [r for r in eq if {r["a"], r["b"]} == {f, g2} and r["winner"] in ("L", "R")]
                cells.append(f"{sum(1 for r in g if r['winner_faction'] == f)}/{len(g)}")
            L.append(f"| {short(f)} | " + " | ".join(cells) + " |")
        L.append("")
        # unequal
        bonus_rows = [r for r in un if r["winner"] in ("L", "R")]
        def bonus_won(r):
            return r["winner"] == ("L" if r["orient"] == "0" else "R")
        nm = [r for r in bonus_rows if r["a"] != r["b"]]
        mi = [r for r in bonus_rows if r["a"] == r["b"]]
        w_nm = sum(1 for r in nm if bonus_won(r))
        w_mi = sum(1 for r in mi if bonus_won(r))
        L.append(f"**Unequal armies** (+{st['unequalBonusPercent']}% on every stack of the first faction of the pair, {len(un)} battles): "
                 f"the side with the bonus wins {pct(w_nm + w_mi, len(nm) + len(mi))} overall, p={binom_p(w_nm + w_mi, len(nm) + len(mi)):.3g}; "
                 f"different factions {pct(w_nm, len(nm))}, mirrors {pct(w_mi, len(mi))}.\n")
        # does the bonus go to the stronger or the weaker faction
        strong, weak = [0, 0], [0, 0]
        for r in nm:
            g = [e for e in eq if e["a"] == r["a"] and e["b"] == r["b"] and e["winner"] in ("L", "R")]
            wa = sum(1 for e in g if e["winner_faction"] == r["a"])
            if not g or 2 * wa == len(g):
                continue
            tgt = strong if 2 * wa > len(g) else weak
            tgt[0] += 1 if bonus_won(r) else 0
            tgt[1] += 1
        L.append(f"Bonus on the faction that was stronger in the equal fights of that pair: wins {pct(*strong)}; "
                 f"on the weaker one: wins {pct(*weak)}.\n")
        # kept share
        won_eq = kept_share(eq)
        un_with = [r for r in bonus_rows if bonus_won(r)]
        un_without = [r for r in bonus_rows if not bonus_won(r)]
        L.append("Share of the army's aiValue kept by the winner (won battles only; units not counted as casualties, partly hurt stacks count in full):\n")
        L.append(f"- equal armies: {mean_ci(won_eq)}")
        L.append(f"- armies with bonus, bonus side won: {mean_ci(kept_share(un_with))}")
        L.append(f"- armies with bonus, the other side won: {mean_ci(kept_share(un_without))}")
        L.append(f"- battle length, equal: mean {sum(int(r['rounds']) for r in eq) / max(1, len(eq)):.1f} rounds\n")
    # compositions
    arm = out_dir / "armies.tsv"
    if arm.exists():
        L.append("## Army compositions\n\nCounts = weekly growth of a town with Castle and hordes (no Grail) x weeks, rounded; creature:count (aiValue each). "
                 "Total aiValue in the last columns; +% variant has every stack multiplied.\n")
        seen = {}
        for line in arm.read_text().splitlines():
            stage, faction, bonus, total, stacks = line.split("\t")
            seen.setdefault((stage, faction), {})[bonus] = (total, stacks)
        for stage in stages:
            L.append(f"### {stage}\n")
            L.append("| faction | stacks (count x aiValue) | total aiValue | with bonus: stacks | with bonus: total |\n|---|---|---|---|---|")
            for f in cfg["factions"]:
                d = seen.get((stage, f), {})
                if "0" not in d:
                    continue
                b = [k for k in d if k != "0"]
                def fmt2(s):
                    out = []
                    for p in s.split(";"):
                        name, count, ai = p.rsplit(":", 2)
                        out.append(f"{count} {short(name)} ({ai})")
                    return ", ".join(out)
                row = f"| {short(f)} | {fmt2(d['0'][1])} | {int(d['0'][0]):,} |"
                row += f" {fmt2(d[b[0]][1])} | {int(d[b[0]][0]):,} |" if b else " - | - |"
                L.append(row)
            L.append("")
    (out_dir / "report.md").write_text("\n".join(L) + "\n")
    return "\n".join(L)


def main():
    cfg, stages = load_config()
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--stage", action="append", choices=list(stages), help="stage to run (repeatable, default all)")
    ap.add_argument("--seeds", type=int, default=cfg["seeds"], help="battles per pair, side and variant (default %(default)s)")
    ap.add_argument("--par", type=int, default=6, help="parallel battles (default %(default)s)")
    ap.add_argument("--bin", default=None, help="vcmitest binary (default: build/bin/vcmitest next to the repository)")
    ap.add_argument("--ai-left", default=cfg["ais"]["left"])
    ap.add_argument("--ai-right", default=cfg["ais"]["right"])
    ap.add_argument("--out", default=str(HERE / "results"), help="result directory (default %(default)s)")
    ap.add_argument("--mem-limit", default=None, help="MemoryMax for every battle via systemd-run, e.g. 1G")
    ap.add_argument("--timeout", type=int, default=600, help="seconds per battle")
    ap.add_argument("--dry-run", action="store_true", help="only count the battles")
    ap.add_argument("--report-only", action="store_true", help="rebuild report.md from the saved results")
    args = ap.parse_args()

    if args.bin is None:
        for cand in (REPO.parent / "build" / "bin" / "vcmitest", REPO / "build" / "bin" / "vcmitest", REPO / "bin" / "vcmitest"):
            if cand.exists():
                args.bin = cand
                break
        else:
            sys.exit("vcmitest not found: build it (cmake -DENABLE_TEST=ON; ninja vcmitest) or pass --bin")
    out_dir = Path(args.out)
    out_dir.mkdir(parents=True, exist_ok=True)
    chosen = {k: v for k, v in stages.items() if not args.stage or k in args.stage}
    if args.report_only:
        print(report(out_dir, cfg, chosen, args))
        return

    done = {tuple(r[k] for k in ("stage", "variant", "a", "b", "orient", "seed")) for r in read_rows(out_dir / "results.tsv") if r["rc"] == "0"}
    jobs = [j for s, st in chosen.items() for j in job_list(cfg, s, st, args.seeds) if key(j) not in done]
    print(f"{len(jobs)} battles to run ({len(done)} already done), {args.par} in parallel, {args.ai_left} vs {args.ai_right}", flush=True)
    if args.dry_run or not jobs:
        return
    res_path = out_dir / "results.tsv"
    if not res_path.exists():
        res_path.write_text("\t".join(FIELDS) + "\n")
    lock = threading.Lock()
    known_armies = set()
    if (out_dir / "armies.tsv").exists():
        known_armies = set((out_dir / "armies.tsv").read_text().splitlines())
    (out_dir / "failures").mkdir(exist_ok=True)
    started = time.time()
    count = 0

    def work(j):
        row, armies, bad = run_job(j, cfg, args)
        return j, row, armies, bad

    with concurrent.futures.ThreadPoolExecutor(args.par) as pool:
        for j, row, armies, bad in pool.map(work, jobs):
            with lock:
                with res_path.open("a") as fh:
                    fh.write("\t".join(str(row.get(k, "")) for k in FIELDS) + "\n")
                with (out_dir / "armies.tsv").open("a") as fh:
                    for a in armies:
                        kv = dict(x.split("=", 1) for x in a.split()[1:])
                        line = "\t".join([j["stage"], kv["faction"], kv["bonus"], kv["ai_total"], kv["stacks"]])
                        if line not in known_armies:
                            known_armies.add(line)
                            fh.write(line + "\n")
                if bad:
                    name = "_".join(map(str, key(j))).replace(":", "-")
                    (out_dir / "failures" / f"{name}.txt").write_text(bad)
                count += 1
                if count % 100 == 0 or count == len(jobs):
                    print(f"  {count}/{len(jobs)} done, {time.time() - started:.0f} s", flush=True)
    print(report(out_dir, cfg, chosen, args))
    print(f"\nresults: {out_dir}/results.tsv, report: {out_dir}/report.md")


if __name__ == "__main__":
    main()
