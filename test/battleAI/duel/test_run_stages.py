#!/usr/bin/env python3
"""Checks of run_stages.py without real battles: a fake vcmitest prints what AIDuelTest prints.

    python3 -I test/battleAI/duel/test_run_stages.py

The fake battle's end is chosen by FAKE_DUEL_RULES (JSON: "<left faction> <right faction> <bonus L> <seed>" -> win_l, win_r,
draw, unfinished (stopped by the action cap), unfinished_old (a vcmitest output without DUEL_LIMIT: a crash), old_other_cap
(such a vcmitest with another cap), no_result (ended without a result before the cap), timeout, result_then_hang, rejected, crash,
slow, capped (MCTS hit its time cap in one decision)); everything else is a win of the left side. With VCMI_MCTS_STATS set it
writes four MCTS decision lines there, as MCTSBattleAI does.
"""
import csv
import importlib.util
import json
import re
import os
import shutil
import stat
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
RUNNER = HERE / "run_stages.py"

FAKE_VCMITEST = r'''#!/usr/bin/env python3
import json, os, sys, time
e = os.environ
rule = json.loads(e.get("FAKE_DUEL_RULES", "{}")).get(
    f"{e['VCMI_DUEL_FACTION_L']} {e['VCMI_DUEL_FACTION_R']} {e['VCMI_DUEL_BONUS_L']} {e['VCMI_DUEL_SEED']}", "win_l")
if e.get("VCMI_MCTS_STATS"):
    with open(e["VCMI_MCTS_STATS"], "a") as fh:
        for k in range(4):
            fh.write(f"duelseed={e['VCMI_DUEL_SEED']} round=1 unit={k} iters=100 timeout={1 if rule == 'capped' and k == 0 else 0}\n")
for side in ("L", "R"):
    f = e["VCMI_DUEL_FACTION_" + side]
    print(f"DUEL_ARMY stage={e['VCMI_DUEL_STAGE']} side={side} faction={f} bonus={e['VCMI_DUEL_BONUS_' + side]} ai_total=1000 "
          f"stacks={f}-unit:10:100", flush=True)
print("--- round 1 ---", flush=True)
if rule == "timeout":
    time.sleep(30)
if rule == "slow":
    time.sleep(1.5)
if rule == "crash":
    os.abort()
if rule == "unfinished":
    m = e["VCMI_DUEL_MAX_ACTIONS"]
    print(f"DUEL_LIMIT seed={e['VCMI_DUEL_SEED']} L={e['VCMI_DUEL_LEFT']} R={e['VCMI_DUEL_RIGHT']} limit=actions max_actions={m} "
          f"rounds=90 actions={m} ms=700 L_avg_ms=10 L_max_ms=30 R_avg_ms=2 R_max_ms=5")
    print(f"AIDuelTest.cpp:486: Failure\nbattle did not finish in {m} actions")
    sys.exit(1)
if rule == "unfinished_old":
    print(f"AIDuelTest.cpp:486: Failure\nbattle did not finish in {e['VCMI_DUEL_MAX_ACTIONS']} actions")
    sys.exit(1)
if rule == "old_other_cap":
    print("AIDuelTest.cpp:486: Failure\nbattle did not finish in 1000 actions")
    sys.exit(1)
if rule == "no_result":
    print(f"DUEL_NO_RESULT seed={e['VCMI_DUEL_SEED']} actions=40 rounds=4 ms=90")
    print("AIDuelTest.cpp:496: Failure\nbattle ended without a result after 40 actions")
    sys.exit(1)
if rule == "rejected":
    print(f"DUEL_REJECTED seed={e['VCMI_DUEL_SEED']} ai={e['VCMI_DUEL_LEFT']} action=bad")
    sys.exit(1)
w = {"win_r": "R", "draw": "draw"}.get(rule, "L")
lk, rk = {"L": (600, 0), "R": (0, 300)}.get(w, (200, 200))
print(f"DUEL_RESULT seed={e['VCMI_DUEL_SEED']} L={e['VCMI_DUEL_LEFT']} R={e['VCMI_DUEL_RIGHT']} winner={w} rounds=3 actions=20 ms=50 "
      f"L_avg_ms=12.5 L_max_ms=40 R_avg_ms=3.25 R_max_ms=9 L_ai_start=1000 L_ai_kept={lk} R_ai_start=1000 R_ai_kept={rk}", flush=True)
if rule == "result_then_hang":
    time.sleep(30)
'''

EARLY_BATTLES = 45 * 2 * 2  # pairs with mirrors x orientations x variants


def load_runner():
    spec = importlib.util.spec_from_file_location("run_stages", RUNNER)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


# Duel configs used by the checks: the real ones live in their own PR; these only need the same shape.
FIXTURE_DUEL = {
    "description": "Settings for the checks",
    "factions": ["core:castle", "core:rampart", "core:tower", "core:inferno", "core:necropolis", "core:dungeon",
                 "core:stronghold", "core:fortress", "core:conflux"],
    "hero": "core:lordHaart",
    "ais": {"left": "BattleAI", "right": "BattleAI"},
    "seeds": 10,
}
FIXTURE_STAGES = {
    "early": {"description": "Early game for the checks", "levels": 4, "weeks": 1, "upgraded": False, "unequalBonusPercent": 25},
}


def write_fixture_config(conf):
    conf = Path(conf)
    (conf / "stages").mkdir(parents=True, exist_ok=True)
    (conf / "duel.json").write_text(json.dumps(FIXTURE_DUEL))
    for name, st in FIXTURE_STAGES.items():
        (conf / "stages" / name).mkdir(exist_ok=True)
        (conf / "stages" / name / "stage.json").write_text(json.dumps(st))
    return conf


class RunnerTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        root = Path(self.tmp.name)
        self.bin = root / "bin" / "vcmitest"
        (root / "bin" / "AI").mkdir(parents=True)
        self.bin.write_text(FAKE_VCMITEST)
        self.bin.chmod(self.bin.stat().st_mode | stat.S_IXUSR)
        (root / "bin" / "AI" / "libMCTSBattleAI.so").write_text("fake library")
        (root / "config").mkdir()
        (root / "config" / "creatures.json").write_text("{}")
        self.out = root / "out"
        self.conf = write_fixture_config(root / "conf")
        self.env = {k: v for k, v in os.environ.items() if not k.startswith("VCMI_")}

    def tearDown(self):
        self.tmp.cleanup()

    def cmd(self, *extra, unequal=True):
        return [sys.executable, "-I", str(RUNNER), "--config", str(self.conf), "--bin", str(self.bin), "--out", str(self.out), "--stage", "early", "--seeds", "1",
                "--par", "8", "--timeout", "5", "--max-actions", "3000", "--ai-left", "MCTSBattleAI", "--ai-right", "BattleAI",
                *(["--unequal"] if unequal else []), *extra]

    def run_stages(self, *extra, env=None, check=True, unequal=True):
        p = subprocess.run(self.cmd(*extra, unequal=unequal), env=dict(self.env, **(env or {})), capture_output=True, text=True)
        if check:
            self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        return p

    def rows(self):
        with (self.out / "results.tsv").open() as fh:
            return list(csv.DictReader(fh, delimiter="\t"))

    def row(self, l, r, bonus_l=0, seed=1):
        for x in self.rows():
            left, right = (x["a"], x["b"]) if x["orient"] == "0" else (x["b"], x["a"])
            bl = 0 if x["variant"] == "equal" or x["orient"] == "1" else 25
            if (left, right, bl, x["seed"]) == (l, r, bonus_l, str(seed)):
                return x
        self.fail(f"no row for {l} {r}")

    RULES = {"core:tower core:castle 0 1": "timeout", "core:inferno core:castle 0 1": "unfinished",
             "core:necropolis core:castle 0 1": "unfinished_old",
             "core:dungeon core:castle 0 1": "crash", "core:stronghold core:castle 0 1": "rejected",
             "core:fortress core:castle 0 1": "draw", "core:conflux core:castle 0 1": "win_r",
             "core:tower core:rampart 0 1": "no_result", "core:inferno core:rampart 0 1": "old_other_cap",
             "core:necropolis core:rampart 0 1": "result_then_hang", "core:dungeon core:rampart 0 1": "capped"}

    def test_outcomes_rows_and_passport(self):
        self.run_stages(env={"FAKE_DUEL_RULES": json.dumps(self.RULES), "VCMI_MCTS_ITERS": "300"})
        rows = self.rows()
        self.assertEqual(len(rows), EARLY_BATTLES)
        self.assertEqual(len({tuple(r[k] for k in ("stage", "variant", "a", "b", "orient", "seed")) for r in rows}), EARLY_BATTLES)
        want = {("core:tower", "core:castle"): ("timeout", ""), ("core:inferno", "core:castle"): ("limit_draw", "actions"),
                ("core:necropolis", "core:castle"): ("crash", ""), ("core:dungeon", "core:castle"): ("crash", ""),
                ("core:stronghold", "core:castle"): ("rejected", ""), ("core:fortress", "core:castle"): ("draw", ""),
                ("core:conflux", "core:castle"): ("win", ""), ("core:tower", "core:rampart"): ("crash", ""),
                ("core:inferno", "core:rampart"): ("crash", ""), ("core:necropolis", "core:rampart"): ("win", ""),
                ("core:dungeon", "core:rampart"): ("win", "")}
        for (fl, fr), outcome in want.items():
            r = self.row(fl, fr)
            self.assertEqual((r["outcome"], r["limit"]), outcome, (fl, fr))
        # a result printed before the timeout counts; the time cap MCTS hit is counted
        self.assertEqual(self.row("core:necropolis", "core:rampart")["rc"], "124")
        self.assertEqual((self.row("core:dungeon", "core:rampart")["mcts_decisions"], self.row("core:dungeon", "core:rampart")["mcts_capped"]),
                         ("4", "1"))
        self.assertEqual(self.row("core:castle", "core:rampart")["mcts_capped"], "0")
        self.assertEqual(self.row("core:conflux", "core:castle")["winner"], "R")
        # a battle stopped by the action cap is a draw, with what DUEL_LIMIT printed
        r = self.row("core:inferno", "core:castle")
        self.assertEqual((r["winner"], r["rounds"], r["actions"], r["l_avg_ms"], r["margin"]), ("draw", "90", "3000", "10", "0"))
        self.assertTrue(r["raw"].startswith("DUEL_LIMIT "), r["raw"])
        self.assertEqual((self.row("core:tower", "core:castle")["winner"], self.row("core:tower", "core:castle")["margin"]), ("", ""))
        # signed margin from the left AI's side: +kept share on a win, -enemy's kept share on a loss, 0 on a draw, none on a failure
        self.assertEqual(self.row("core:castle", "core:rampart")["margin"], "0.6000")
        self.assertEqual(self.row("core:castle", "core:rampart")["margin_ai"], "MCTSBattleAI")
        self.assertEqual(self.row("core:conflux", "core:castle")["margin"], "-0.3000")
        self.assertEqual(self.row("core:fortress", "core:castle")["margin"], "0")
        self.assertEqual(self.row("core:dungeon", "core:castle")["margin"], "")
        # MCTS gets its own seed in every battle, derived from the battle's key; the fake vcmitest echoes it
        seeds = {x["mcts_seed"] for x in rows}
        self.assertEqual(len(seeds), EARLY_BATTLES)
        self.assertTrue(all(x.isdigit() and 0 < int(x) < 2 ** 32 for x in seeds))
        r = self.row("core:inferno", "core:castle")
        self.assertEqual(r["mcts_c"], "0.1")
        self.assertIn("VCMI_MCTS_C=0.1", (self.out / "limit_draws" / "early_equal_core-castle_core-inferno_1_1.txt").read_text())
        self.assertIn("VCMI_MCTS_MAX_MS=60000", (self.out / "limit_draws" / "early_equal_core-castle_core-inferno_1_1.txt").read_text())
        self.assertIn(f"VCMI_MCTS_SEED={r['mcts_seed']}", (self.out / "limit_draws" / "early_equal_core-castle_core-inferno_1_1.txt").read_text())
        r = self.row("core:castle", "core:rampart")
        self.assertEqual((r["ai_l"], r["ai_r"], r["outcome"], r["winner"]), ("MCTSBattleAI", "BattleAI", "win", "L"))
        self.assertEqual((r["l_avg_ms"], r["r_avg_ms"], r["l_max_ms"], r["r_max_ms"]), ("12.5", "3.25", "40", "9"))
        self.assertTrue(r["raw"].startswith("DUEL_RESULT seed=1 L=MCTSBattleAI"), r["raw"])
        self.assertRegex(r["mcts_hash"], r"^[0-9a-f]{12}$")
        # the whole output of a battle stopped by a limit is kept in limit_draws/, of a failed one in failures/
        limit_logs = sorted(x.name for x in (self.out / "limit_draws").iterdir())
        self.assertEqual(len(limit_logs), 2, limit_logs)
        timeout_file = self.out / "failures" / "early_equal_core-castle_core-tower_1_1.txt"
        self.assertIn("--- round 1 ---", timeout_file.read_text())
        self.assertIn("outcome=timeout limit= rc=124", timeout_file.read_text())
        self.assertIn("DUEL_LIMIT", (self.out / "limit_draws" / "early_equal_core-castle_core-inferno_1_1.txt").read_text())
        self.assertIn("DUEL_NO_RESULT", (self.out / "failures" / "early_equal_core-rampart_core-tower_1_1.txt").read_text())
        # timeout 2, rejected 2, crash 8, and the two wins after which the battle hung (rc 124)
        self.assertEqual(len(list((self.out / "failures").iterdir())), 14)
        # passport
        m = json.loads((self.out / "manifest.json").read_text())
        self.assertEqual((m["ai_left"], m["ai_right"], m["par"], m["timeout"], m["max_actions"]), ("MCTSBattleAI", "BattleAI", 8, 5, 3000))
        self.assertEqual(m["env"], {"VCMI_MCTS_ITERS": "300"})
        self.assertTrue(m["mcts_seed"].startswith("per battle"), m["mcts_seed"])
        self.assertEqual(m["mcts_c"], "0.1")
        self.assertEqual((m["mcts_max_ms"], m["unequal"], m["game_config"]["files"]), ("60000", True, 1))
        self.assertEqual(m["binary"]["libs"], 1)
        self.assertEqual(len(m["binary"]["sha256"]), 64)
        self.assertIn("commit", m["git"])
        self.assertEqual(len(m["runs"]), 1)
        # report counts every kind of end
        report = (self.out / "report.md").read_text()
        self.assertIn("AI: MCTSBattleAI (left) vs BattleAI (right)", report)
        self.assertIn("win 164, draw 2, limit_draw 2, timeout 2, rejected 2, crash 8", report)
        self.assertIn("**MCTS hit its time cap** in 2 of 720 decisions", report)
        self.assertIn("**2 battles were stopped by --timeout**", report)
        self.assertIn("left AI mean 12 ms, longest 40 ms", report)
        self.assertIn("## Battles stopped by a limit\n\n2 battles", report)
        self.assertIn("| early | unequal | inferno | castle | 1 | MCTSBattleAI vs BattleAI | actions | 90 | 3000 |", report)
        # equal armies: 82 wins (one of the right side, -0.3), 1 draw and 1 limit draw (0), 6 battles without a result;
        # each pair counts once, by the mean of its two sides
        groups = {}
        for r in rows:
            if r["variant"] == "equal" and r["margin"] != "":
                groups.setdefault((r["a"], r["b"]), []).append(float(r["margin"]))
        mean = sum(sum(g) / len(g) for g in groups.values()) / len(groups)
        self.assertEqual((sum(len(g) for g in groups.values()), len(groups)), (84, 45))
        self.assertIn(f"**Signed margin** of MCTSBattleAI (a win +its kept share of aiValue, a loss -the enemy's kept share, a draw 0; "
                      f"mean, 95% t interval over pairs x seeds, both sides of a pair counted once): equal armies {mean:+.3f} [", report)
        self.assertIn("(n=84, 45 groups); unequal armies", report)
        # one seed: one group per pair, too few for an interval
        self.assertIn("| castle - rampart | +0.600 (n=2; no interval: 1 independent group, needs 3) |", report)
        self.assertIn("| castle - conflux | +0.150 (n=2;", report)

    def test_resume_keeps_failures_and_writes_no_duplicates(self):
        rules = {"FAKE_DUEL_RULES": json.dumps(self.RULES)}
        self.run_stages(env=rules)
        before = self.rows()
        p = self.run_stages(env=rules)
        self.assertIn("0 battles to run (180 already in results, 12 of them failed", p.stdout)
        self.assertEqual(self.rows(), before)
        # --retry-failed runs the twelve failed battles (timeout, rejected, crash; each rule hits the equal and the unequal variant)
        # again, now they end; limit draws are results and stay; still one row per battle
        p = self.run_stages("--retry-failed")
        self.assertIn("12 battles to run", p.stdout)
        rows = self.rows()
        self.assertEqual(len(rows), EARLY_BATTLES)
        self.assertEqual(len((self.out / "results.tsv").read_text().splitlines()), EARLY_BATTLES + 1)
        self.assertEqual({r["outcome"] for r in rows}, {"win", "draw", "limit_draw"})
        self.assertEqual(len(json.loads((self.out / "manifest.json").read_text())["runs"]), 2)
        # the logs of the earlier tries are gone; the two wins after which the battle hung keep theirs
        self.assertEqual(sorted(x.name for x in (self.out / "failures").iterdir()),
                         ["early_equal_core-rampart_core-necropolis_1_1.txt", "early_unequal_core-rampart_core-necropolis_1_1.txt"])

    def test_other_configuration_is_refused(self):
        self.run_stages("--dry-run")
        self.assertFalse((self.out / "manifest.json").exists())
        self.run_stages(env={"VCMI_MCTS_ITERS": "100"}, unequal=False)
        before = (self.out / "results.tsv").read_text()
        for extra, env, what in ((("--seeds", "2"), {"VCMI_MCTS_ITERS": "1000"}, "env"),
                                 (("--seeds", "2", "--ai-left", "BattleAI"), {"VCMI_MCTS_ITERS": "100"}, "ai_left"),
                                 (("--seeds", "2", "--unequal"), {"VCMI_MCTS_ITERS": "100"}, "unequal"),
                                 (("--seeds", "2", "--max-actions", "1000"), {"VCMI_MCTS_ITERS": "100"}, "max_actions")):
            p = self.run_stages(*extra, env=env, check=False, unequal=False)
            self.assertNotEqual(p.returncode, 0)
            self.assertIn(f"  {what}:", p.stderr)
            self.assertEqual((self.out / "results.tsv").read_text(), before)
        (self.bin.parent.parent / "config" / "creatures.json").write_text('{"changed": 1}')
        p = self.run_stages("--seeds", "2", env={"VCMI_MCTS_ITERS": "100"}, check=False)
        self.assertIn("game_config.sha256", p.stderr)
        (self.bin.parent.parent / "config" / "creatures.json").write_text("{}")
        self.bin.write_text(FAKE_VCMITEST + "\n# rebuilt\n")
        p = self.run_stages("--seeds", "2", env={"VCMI_MCTS_ITERS": "100"}, check=False, unequal=False)
        self.assertIn("binary.sha256", p.stderr)
        # a second seed with the same configuration continues in the same folder
        self.bin.write_text(FAKE_VCMITEST)
        p = self.run_stages("--seeds", "2", env={"VCMI_MCTS_ITERS": "100"}, unequal=False)
        self.assertIn("90 battles to run (90 already in results", p.stdout)
        self.assertEqual(len(self.rows()), EARLY_BATTLES)
        # a longer --timeout only warns: a battle it stops is not a result but run again, so a retry may wait longer
        p = self.run_stages("--seeds", "3", "--timeout", "6", env={"VCMI_MCTS_ITERS": "100"}, unequal=False)
        self.assertIn("warning: timeout differs from the passport", p.stdout)
        runs = json.loads((self.out / "manifest.json").read_text())["runs"]
        self.assertEqual([r["timeout"] for r in runs], [5, 5, 6])
        self.assertIn("--timeout per run 5 s, 6 s", (self.out / "report.md").read_text())

    def test_mcts_seed_is_the_same_on_a_rerun_and_fixed_when_set(self):
        self.run_stages()
        first = {tuple(r[k] for k in ("variant", "a", "b", "orient")): r["mcts_seed"] for r in self.rows()}
        rs = load_runner()
        j = {"seed": 1, "stage": "early", "variant": "equal", "a": "core:castle", "b": "core:tower", "orient": 1}
        self.assertEqual(first[("equal", "core:castle", "core:tower", "1")], rs.battle_mcts_seed(j))
        shutil.rmtree(self.out)
        self.run_stages()
        self.assertEqual({tuple(r[k] for k in ("variant", "a", "b", "orient")): r["mcts_seed"] for r in self.rows()}, first)
        # VCMI_MCTS_SEED set for the run: the old behaviour, one seed for every battle, and another settings hash
        hash_per_battle = self.rows()[0]["mcts_hash"]
        shutil.rmtree(self.out)
        self.run_stages(env={"VCMI_MCTS_SEED": "7", "VCMI_MCTS_C": "1.4"})
        self.assertEqual({(r["mcts_seed"], r["mcts_c"]) for r in self.rows()}, {("7", "1.4")})
        self.assertNotEqual(self.rows()[0]["mcts_hash"], hash_per_battle)
        self.assertEqual(json.loads((self.out / "manifest.json").read_text())["mcts_seed"], "fixed 7 (VCMI_MCTS_SEED)")
        # no MCTS in the duel: no seed
        shutil.rmtree(self.out)
        self.run_stages("--ai-left", "BattleAI")
        self.assertEqual({(r["mcts_seed"], r["mcts_c"], r["mcts_hash"]) for r in self.rows()}, {("-", "-", "-")})

    def test_mcts_on_the_right_side(self):
        self.run_stages("--ai-left", "BattleAI", "--ai-right", "MCTSBattleAI",
                        env={"FAKE_DUEL_RULES": json.dumps({"core:conflux core:castle 0 1": "win_r"})}, unequal=False)
        r = self.row("core:castle", "core:rampart")  # the left side (BattleAI) wins and keeps 60%
        self.assertEqual((r["margin"], r["margin_ai"]), ("-0.6000", "MCTSBattleAI"))
        r = self.row("core:conflux", "core:castle")  # MCTS on the right wins and keeps 30%
        self.assertEqual(r["margin"], "0.3000")
        report = (self.out / "report.md").read_text()
        self.assertIn("**Signed margin** of MCTSBattleAI", report)
        self.assertIn(f"equal armies {(-0.6 * 89 + 0.3) / 90:+.3f} [", report)

    def test_unequal_fights_are_off_by_default(self):
        p = self.run_stages(unequal=False)
        self.assertIn("90 battles to run", p.stdout)
        self.assertEqual({r["variant"] for r in self.rows()}, {"equal"})
        self.assertFalse(json.loads((self.out / "manifest.json").read_text())["unequal"])
        report = (self.out / "report.md").read_text()
        self.assertNotIn("Unequal armies", report)
        self.assertNotIn("armies with bonus", report)
        self.assertIn("unequal fights off", report)

    def test_report_takes_ai_names_from_the_passport(self):
        self.run_stages()
        p = self.run_stages("--report-only", "--ai-left", "BattleAI", "--ai-right", "StupidAI")
        self.assertIn("AI: MCTSBattleAI (left) vs BattleAI (right)", p.stdout)

    def test_folder_of_the_older_runner(self):
        self.out.mkdir()
        old_fields = ["stage", "variant", "a", "b", "orient", "seed", "winner", "winner_faction", "rounds", "actions", "ms",
                      "l_start", "l_kept", "r_start", "r_kept", "rejected", "rc"]
        (self.out / "results.tsv").write_text("\t".join(old_fields) + "\n"
            + "early\tequal\tcore:castle\tcore:rampart\t0\t1\tL\tcore:castle\t3\t20\t50\t10\t5\t10\t0\t0\t0\n"
            + "early\tequal\tcore:castle\tcore:tower\t0\t1\t\t\t\t\t\t\t\t\t\t0\t124\n")
        p = self.run_stages(check=False)
        self.assertNotEqual(p.returncode, 0)
        self.assertIn("no manifest.json", p.stderr)
        p = self.run_stages("--report-only")
        self.assertIn("from the command line: this folder has no passport", p.stdout)
        self.assertIn("win 1, draw 0, limit_draw 0, timeout 1, rejected 0, crash 0", p.stdout)
        self.assertIn("**1 battles were stopped by --timeout**", p.stdout)

    def test_results_are_written_as_battles_end(self):
        # the first battle of the run is slow; the battles after it are written before it
        self.run_stages(env={"FAKE_DUEL_RULES": json.dumps({"core:castle core:castle 0 1": "slow"})})
        rows = self.rows()
        first = [i for i, r in enumerate(rows) if (r["variant"], r["a"], r["b"], r["orient"]) == ("equal", "core:castle", "core:castle", "0")]
        self.assertEqual(len(first), 1)
        self.assertGreater(first[0], 8)


    def test_a_cut_last_line_is_skipped_and_the_battle_runs_again(self):
        self.run_stages()
        res = self.out / "results.tsv"
        text = res.read_text()
        res.write_text(text[:text.rstrip("\n").rfind("\n") + 40])  # the run was killed while it wrote the last row
        p = self.run_stages("--report-only")
        self.assertIn(f"{EARLY_BATTLES - 1} battles: win {EARLY_BATTLES - 1}", p.stdout)
        p = self.run_stages()
        self.assertIn("1 battles to run", p.stdout)
        lines = res.read_text().splitlines()
        self.assertEqual(len(lines), EARLY_BATTLES + 1)
        self.assertTrue(all(len(x.split("\t")) == len(lines[0].split("\t")) for x in lines))
        p = self.run_stages("--report-only")
        self.assertIn(f"{EARLY_BATTLES} battles: win {EARLY_BATTLES}", p.stdout)

    def test_an_interrupted_retry_keeps_the_failed_rows(self):
        self.run_stages(env={"FAKE_DUEL_RULES": json.dumps({"core:dungeon core:castle 0 1": "crash"})})
        # the retried battles now hang; the retry is stopped before any of them ends
        env = dict(self.env, FAKE_DUEL_RULES=json.dumps({"core:dungeon core:castle 0 1": "timeout"}))
        proc = subprocess.Popen(self.cmd("--retry-failed"), env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        self.assertIn("2 battles to run", proc.stdout.readline())
        time.sleep(1)
        proc.kill()
        proc.wait()
        proc.stdout.close()
        self.assertEqual(len(self.rows()), EARLY_BATTLES)
        self.assertEqual(self.row("core:dungeon", "core:castle")["outcome"], "crash")
        p = self.run_stages()
        self.assertIn("0 battles to run (180 already in results, 2 of them failed", p.stdout)

    def test_a_second_run_in_the_same_folder_is_refused(self):
        env = dict(self.env, FAKE_DUEL_RULES=json.dumps({"core:castle core:castle 0 1": "timeout"}))
        proc = subprocess.Popen(self.cmd(), env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        self.assertIn("180 battles to run", proc.stdout.readline())
        p = self.run_stages(check=False)
        self.assertNotEqual(p.returncode, 0)
        self.assertIn("another run is using", p.stderr)
        proc.communicate()
        self.assertEqual(proc.returncode, 0)
        self.assertEqual(len((self.out / "results.tsv").read_text().splitlines()), EARLY_BATTLES + 1)

    def test_a_new_commit_only_warns(self):
        self.run_stages()
        m = json.loads((self.out / "manifest.json").read_text())
        m["git"]["commit"] = "0" * 40
        (self.out / "manifest.json").write_text(json.dumps(m))
        p = self.run_stages("--seeds", "2", "--par", "4")
        self.assertIn("warning: git differs from the passport", p.stdout)
        self.assertIn("warning: par differs from the passport", p.stdout)
        runs = json.loads((self.out / "manifest.json").read_text())["runs"]
        self.assertEqual(len(runs), 2)
        self.assertNotEqual(runs[1]["git"]["commit"], "0" * 40)


    def test_a_time_cap_counter_that_is_off_is_reported(self):
        stats = Path(self.tmp.name) / "my_stats.txt"
        self.run_stages(env={"VCMI_MCTS_STATS": str(stats)}, unequal=False)
        self.assertEqual({r["mcts_decisions"] for r in self.rows()}, {""})
        self.assertIn("**MCTS's time cap was not counted** in 90 battles", (self.out / "report.md").read_text())


    def test_help_works_without_configs_and_a_run_says_what_is_missing(self):
        p = subprocess.run([sys.executable, "-I", str(RUNNER), "--config", str(self.out / "none"), "--help"], capture_output=True, text=True)
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertIn("--config", p.stdout)
        p = subprocess.run([sys.executable, "-I", str(RUNNER), "--config", str(self.out / "none"), "--dry-run"], capture_output=True, text=True)
        self.assertNotEqual(p.returncode, 0)
        self.assertIn("no duel configs in", p.stderr)


class MarginTest(unittest.TestCase):
    def test_the_printed_mean_is_the_centre_of_its_interval(self):
        rs = load_runner()
        rows = [dict(margin=m, g=g) for m, g in (("1", "a"), ("1", "a"), ("-1", "b"), ("-1", "c"))]
        text = rs.margin_ci(rows, lambda r: r["g"])
        mean, lo, hi = (float(x) for x in re.match(r"([+-][\d.]+) \[([+-][\d.]+); ([+-][\d.]+)\]", text).groups())
        self.assertAlmostEqual(mean, -1 / 3, places=3)
        self.assertAlmostEqual(mean, (lo + hi) / 2, places=2)
        self.assertIn("(n=4, 3 groups)", text)


class JobOrderTest(unittest.TestCase):
    def test_seed_is_the_outermost_loop(self):
        rs = load_runner()
        with tempfile.TemporaryDirectory() as tmp:
            cfg, stages = rs.load_config(write_fixture_config(tmp))
        self.assertEqual(len(rs.job_list(cfg, stages, 1)), len(stages) * EARLY_BATTLES // 2)
        jobs = rs.job_list(cfg, stages, 3, unequal=True)
        per_seed = len(jobs) // 3
        self.assertEqual(per_seed, len(stages) * EARLY_BATTLES)
        self.assertEqual([j["seed"] for j in jobs], [s for s in (1, 2, 3) for _ in range(per_seed)])
        self.assertEqual({j["stage"] for j in jobs[:per_seed]}, set(stages))


if __name__ == "__main__":
    unittest.main()
