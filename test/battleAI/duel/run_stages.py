#!/usr/bin/env python3
"""Runs the stage duels of AIDuelTest and writes manifest.json, results.tsv, armies.tsv and report.md.

Every battle is one `vcmitest` process (AIDuelTest.WholeBattleBetweenTwoAIs), configured through VCMI_DUEL_* variables.
The stages live in stages/<name>/stage.json, shared settings in duel.json. Army sizes are computed by the test itself
from the game data, so nothing derived from the game files is stored in the repository. Results go to results/ (ignored by git).

manifest.json is the passport of the run: AIs, VCMI_* variables, git commit, hashes of the test binary and its libraries,
--par, --timeout. A run does not continue in a folder whose passport differs.
"""
import argparse
import concurrent.futures
import datetime
import hashlib
import json
import math
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[2]
KEY = ("stage", "variant", "a", "b", "orient", "seed")
FIELDS = list(KEY) + ["ai_l", "ai_r", "mcts_hash", "outcome", "winner", "winner_faction", "rounds", "actions", "ms",
                      "l_avg_ms", "r_avg_ms", "l_max_ms", "r_max_ms", "l_start", "l_kept", "r_start", "r_kept", "rejected", "rc", "raw"]
# outcome of a battle: win (either side), draw, unfinished (1000 actions), timeout (--timeout), rejected (the server
# refused an action), crash (any other end without DUEL_RESULT)
FINISHED = ("win", "draw")
OUTCOMES = FINISHED + ("unfinished", "timeout", "rejected", "crash")
# variables the runner sets for every battle; the passport records the other VCMI_* variables
RUNNER_ENV = {"VCMI_DUEL_STAGE", "VCMI_DUEL_LEVELS", "VCMI_DUEL_WEEKS", "VCMI_DUEL_UPGRADED", "VCMI_DUEL_HERO",
              "VCMI_DUEL_FACTION_L", "VCMI_DUEL_FACTION_R", "VCMI_DUEL_BONUS_L", "VCMI_DUEL_BONUS_R",
              "VCMI_DUEL_LEFT", "VCMI_DUEL_RIGHT", "VCMI_DUEL_SEED"}


def load_config():
    cfg = json.loads((HERE / "duel.json").read_text())
    stages = {}
    for d in sorted((HERE / "stages").iterdir()):
        if (d / "stage.json").is_file():
            stages[d.name] = json.loads((d / "stage.json").read_text())
    return cfg, dict(sorted(stages.items(), key=lambda kv: (kv[1]["weeks"], kv[1]["levels"])))


def job_list(cfg, stages, seeds):
    """Every unordered pair of factions (mirrors included), each in both orientations, equal and with a bonus for the first faction.
    The seed is the outermost loop, so an interrupted run has whole seeds of every stage rather than all seeds of a few pairs."""
    f = cfg["factions"]
    jobs = []
    for seed in range(1, seeds + 1):
        for stage, st in stages.items():
            for variant in ("equal", "unequal"):
                for i in range(len(f)):
                    for j in range(i, len(f)):
                        for orient in (0, 1):
                            jobs.append(dict(stage=stage, variant=variant, a=f[i], b=f[j], orient=orient, seed=seed,
                                             bonus=st["unequalBonusPercent"] if variant == "unequal" else 0, st=st))
    return jobs


def key(j):
    return tuple(str(j[k]) for k in KEY)


# ---------- passport ----------
def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def is_library(p):
    return p.is_file() and (p.suffix in (".so", ".dylib", ".dll") or ".so." in p.name)


def binary_info(path):
    """sha256 of the test binary and one sha256 over the shared libraries next to it and in AI/ (libvcmi, the AIs)"""
    b = Path(path).resolve()
    libs = sorted(p for d in (b.parent, b.parent / "AI") if d.is_dir() for p in d.iterdir() if is_library(p))
    h = hashlib.sha256()
    for p in libs:
        h.update(f"{p.relative_to(b.parent)} {sha256_file(p)}\n".encode())
    return {"path": str(b), "sha256": sha256_file(b), "libs_sha256": h.hexdigest(), "libs": len(libs)}


def git_info():
    def git(*a):
        return subprocess.run(["git", "-C", str(REPO), *a], capture_output=True, text=True, check=True).stdout
    try:
        commit = git("rev-parse", "HEAD").strip()
        dirty = bool(git("status", "--porcelain", "--untracked-files=no").strip())
        diff = git("diff", "HEAD") if dirty else ""
    except (OSError, subprocess.CalledProcessError):
        return {"commit": None, "dirty": None, "diff_sha256": None}
    return {"commit": commit, "dirty": dirty, "diff_sha256": hashlib.sha256(diff.encode()).hexdigest() if dirty else None}


def user_env():
    return {k: v for k, v in sorted(os.environ.items()) if k.startswith("VCMI_") and k not in RUNNER_ENV}


def mcts_hash(ai_left, ai_right):
    """Short hash of the VCMI_MCTS_* variables, '-' when neither AI is MCTS (unset variables mean the defaults in the code)"""
    if "MCTS" not in ai_left.upper() and "MCTS" not in ai_right.upper():
        return "-"
    mcts = {k: v for k, v in user_env().items() if k.startswith("VCMI_MCTS_")}
    return hashlib.sha256(json.dumps(mcts, sort_keys=True).encode()).hexdigest()[:12]


def make_passport(cfg, stages, args):
    return {"ai_left": args.ai_left, "ai_right": args.ai_right, "env": user_env(), "git": git_info(), "binary": binary_info(args.bin),
            "par": args.par, "timeout": args.timeout, "mem_limit": args.mem_limit, "hero": cfg["hero"], "factions": cfg["factions"],
            "stages": stages}


def passport_diff(old, new):
    """Names of the passport entries that differ; the binary's path may change as long as its hashes do not"""
    diff = []
    for k, v in new.items():
        if k == "binary":
            ob = old.get("binary") or {}
            diff += [f"binary.{x}" for x in ("sha256", "libs_sha256") if ob.get(x) != v[x]]
        elif old.get(k) != v:
            diff.append(k)
    return diff


def read_passport(out_dir):
    p = out_dir / "manifest.json"
    return json.loads(p.read_text()) if p.exists() else None


def check_passport(out_dir, passport):
    """Exits if the folder holds results of another configuration, or results without a passport (older runner)"""
    old = read_passport(out_dir)
    if old is None:
        if read_rows(out_dir / "results.tsv"):
            sys.exit(f"{out_dir} has results but no manifest.json (written by an older runner), so it is unknown what they were run with. "
                     f"Use a new --out.")
        return None
    diff = passport_diff(old, passport)
    if diff:
        lines = [f"  {k}: {json.dumps(old.get(k), sort_keys=True)} -> {json.dumps(passport[k], sort_keys=True)}" for k in diff
                 if not k.startswith("binary.")]
        lines += [f"  {k}: {(old.get('binary') or {}).get(k[7:])} -> {passport['binary'][k[7:]]}" for k in diff if k.startswith("binary.")]
        sys.exit(f"{out_dir}/manifest.json was written for another configuration; not continuing there. Differences:\n"
                 + "\n".join(lines) + "\nUse a new --out for this configuration.")
    return old


def write_passport(out_dir, passport, old, run):
    data = dict(passport)
    data["created"] = old["created"] if old else run["started"]
    data["runs"] = (old.get("runs", []) if old else []) + [run]
    tmp = out_dir / "manifest.json.tmp"
    tmp.write_text(json.dumps(data, indent=2, sort_keys=True) + "\n")
    os.replace(tmp, out_dir / "manifest.json")


def tsv(v):
    return str(v).replace("\t", " ").replace("\r", " ").replace("\n", " ")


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
    timed_out = False
    try:
        p = subprocess.run(cmd, cwd=Path(args.bin).parent, env=env, capture_output=True, text=True, timeout=args.timeout)
        out, rc = p.stdout + p.stderr, p.returncode
    except subprocess.TimeoutExpired as e:
        # keep what the battle printed before it was stopped
        out = "".join(x.decode(errors="replace") if isinstance(x, bytes) else x for x in (e.stdout, e.stderr) if x)
        rc, timed_out = 124, True
    res = None if timed_out else re.search(r"DUEL_RESULT .*", out)
    row = dict(stage=j["stage"], variant=j["variant"], a=j["a"], b=j["b"], orient=j["orient"], seed=j["seed"], rc=rc,
               ai_l=args.ai_left, ai_r=args.ai_right, mcts_hash=args.mcts_hash,
               rejected=len(re.findall(r"DUEL_REJECTED", out)), winner="", winner_faction="")
    if timed_out:
        outcome = "timeout"
    elif res:
        kv = dict(x.split("=", 1) for x in res.group(0).split()[1:] if "=" in x)
        w = kv.get("winner", "")
        outcome = "win" if w in ("L", "R") else "draw" if w == "draw" else "crash"
        row.update(winner=w, winner_faction=left if w == "L" else right if w == "R" else "", rounds=kv.get("rounds", ""),
                   actions=kv.get("actions", ""), ms=kv.get("ms", ""), l_avg_ms=kv.get("L_avg_ms", ""), r_avg_ms=kv.get("R_avg_ms", ""),
                   l_max_ms=kv.get("L_max_ms", ""), r_max_ms=kv.get("R_max_ms", ""), l_start=kv.get("L_ai_start", ""),
                   l_kept=kv.get("L_ai_kept", ""), r_start=kv.get("R_ai_start", ""), r_kept=kv.get("R_ai_kept", ""),
                   raw=res.group(0).strip())
    elif "did not finish in 1000 actions" in out:
        outcome = "unfinished"
    elif row["rejected"]:
        outcome = "rejected"
    else:
        outcome = "crash"
    row["outcome"] = outcome
    armies = re.findall(r"DUEL_ARMY .*", out)
    bad = ""
    if outcome not in FINISHED or rc != 0:
        bad = (f"# outcome={outcome} rc={rc} timeout={args.timeout}s\n# "
               + " ".join(f"{k}={v}" for k, v in env.items() if k.startswith("VCMI_")) + "\n" + out)
    return row, armies, bad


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


def legacy_outcome(r):
    """Rows written before the outcome column: what can be told from winner and rc"""
    if r["winner"] in ("L", "R"):
        return "win"
    if r["winner"] == "draw":
        return "draw"
    if r["rc"] == "124":
        return "timeout"
    if r["rejected"] not in ("", "0"):
        return "rejected"
    return "crash"


def read_rows(path):
    """Rows of results.tsv by the file's own header (older files have fewer columns); the last row of a battle wins"""
    if not path.exists():
        return []
    lines = path.read_text().splitlines()
    if not lines:
        return []
    header = lines[0].split("\t")
    rows = {}
    for line in lines[1:]:
        if not line:
            continue
        r = dict.fromkeys(FIELDS, "")
        r.update(zip(header, line.split("\t")))
        if not r["outcome"]:
            r["outcome"] = legacy_outcome(r)
        rows[tuple(r[k] for k in KEY)] = r
    return list(rows.values())


def write_rows(path, rows):
    tmp = path.with_name(path.name + ".tmp")
    tmp.write_text("\t".join(FIELDS) + "\n" + "".join("\t".join(tsv(r.get(k, "")) for k in FIELDS) + "\n" for r in rows))
    os.replace(tmp, path)


def outcome_counts(rows):
    c = {o: 0 for o in OUTCOMES}
    for r in rows:
        c[r["outcome"]] = c.get(r["outcome"], 0) + 1
    return ", ".join(f"{o} {n}" for o, n in c.items())


def ai_names(rows, passport, args):
    """Names of the AIs from the passport, else from the rows; the command line only for old folders with neither"""
    if passport:
        return f"{passport['ai_left']} (left) vs {passport['ai_right']} (right)"
    pairs = sorted({(r["ai_l"], r["ai_r"]) for r in rows if r["ai_l"]})
    if pairs:
        return "; ".join(f"{l} (left) vs {r} (right)" for l, r in pairs)
    return f"{args.ai_left} (left) vs {args.ai_right} (right), from the command line: this folder has no passport and its rows name no AI"


def decision_ms(rows, side):
    avg = [float(r[f"{side}_avg_ms"]) for r in rows if r[f"{side}_avg_ms"]]
    mx = [float(r[f"{side}_max_ms"]) for r in rows if r[f"{side}_max_ms"]]
    if not avg:
        return "-"
    return f"mean {sum(avg) / len(avg):.0f} ms, longest {max(mx):.0f} ms" if mx else f"mean {sum(avg) / len(avg):.0f} ms"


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
    passport = read_passport(out_dir)
    L = []
    L.append(f"# Duel stages report\n\nAI: {ai_names(rows, passport, args)}; hero {cfg['hero']} on both sides; "
             f"{len(rows)} battles: {outcome_counts(rows)}; rejected moves: {sum(int(r['rejected'] or 0) for r in rows)}.\n")
    if passport:
        g, b = passport["git"], passport["binary"]
        env = ", ".join(f"{k}={v}" for k, v in passport["env"].items()) or "none (defaults in the code)"
        L.append(f"Passport: commit {g['commit']}{' (dirty)' if g['dirty'] else ''}; vcmitest sha256 {b['sha256'][:12]}, "
                 f"libraries {b['libs_sha256'][:12]} ({b['libs']}); --par {passport['par']}, --timeout {passport['timeout']} s; "
                 f"VCMI variables: {env}.\n")
    else:
        L.append("Passport: none (results written by an older runner).\n")
    for stage, st in stages.items():
        sr = [r for r in rows if r["stage"] == stage]
        if not sr:
            continue
        L.append(f"## {stage}: {st['description']}\n")
        eq = [r for r in sr if r["variant"] == "equal" and r["outcome"] in FINISHED]
        un = [r for r in sr if r["variant"] == "unequal" and r["outcome"] in FINISHED]
        L.append(f"Battles: {len(sr)}: {outcome_counts(sr)}. Time per decision: left AI {decision_ms(sr, 'l')}; "
                 f"right AI {decision_ms(sr, 'r')}.\n")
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
    ap.add_argument("--retry-failed", action="store_true",
                    help="run again the battles that did not finish (unfinished, timeout, rejected, crash); by default they are kept as they are")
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

    args.mcts_hash = mcts_hash(args.ai_left, args.ai_right)
    passport = make_passport(cfg, stages, args)
    old_passport = check_passport(out_dir, passport)
    res_path = out_dir / "results.tsv"
    rows = read_rows(res_path)
    wanted = job_list(cfg, chosen, args.seeds)
    wanted_keys = {key(j) for j in wanted}
    failed = [r for r in rows if r["outcome"] not in FINISHED and tuple(r[k] for k in KEY) in wanted_keys]
    if args.retry_failed:
        # drop the failed rows of the battles run again, so every battle keeps one row
        rows = [r for r in rows if r["outcome"] in FINISHED or tuple(r[k] for k in KEY) not in wanted_keys]
    done = {tuple(r[k] for k in KEY) for r in rows}
    jobs = [j for j in wanted if key(j) not in done]
    kept_failed = 0 if args.retry_failed else len(failed)
    print(f"{len(jobs)} battles to run ({len(done & wanted_keys)} already in results, {kept_failed} of them did not finish"
          f"{' and are kept: --retry-failed runs them again' if kept_failed else ''}), {args.par} in parallel, "
          f"{args.ai_left} vs {args.ai_right}", flush=True)
    if args.dry_run or not jobs:
        return
    write_passport(out_dir, passport, old_passport,
                   {"started": datetime.datetime.now().astimezone().isoformat(timespec="seconds"), "stages": list(chosen),
                    "seeds": args.seeds, "battles": len(jobs), "retry_failed": args.retry_failed})
    if args.retry_failed or not res_path.exists() or res_path.read_text().split("\n", 1)[0].split("\t") != FIELDS:
        write_rows(res_path, rows)
    known_armies = set()
    if (out_dir / "armies.tsv").exists():
        known_armies = set((out_dir / "armies.tsv").read_text().splitlines())
    (out_dir / "failures").mkdir(exist_ok=True)
    started = time.time()
    count = 0

    def work(j):
        row, armies, bad = run_job(j, cfg, args)
        return j, row, armies, bad

    pool = concurrent.futures.ThreadPoolExecutor(args.par)
    futures = [pool.submit(work, j) for j in jobs]
    try:
        # results are written as each battle ends, so a slow battle does not hold back the ones after it
        for fut in concurrent.futures.as_completed(futures):
            j, row, armies, bad = fut.result()
            with res_path.open("a") as fh:
                fh.write("\t".join(tsv(row.get(k, "")) for k in FIELDS) + "\n")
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
    except KeyboardInterrupt:
        pool.shutdown(wait=False, cancel_futures=True)
        sys.exit(f"interrupted after {count} battles; run the same command to continue")
    pool.shutdown()
    print(report(out_dir, cfg, chosen, args))
    print(f"\nresults: {out_dir}/results.tsv, report: {out_dir}/report.md")


if __name__ == "__main__":
    main()
