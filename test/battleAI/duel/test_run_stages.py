#!/usr/bin/env python3
"""Checks of run_stages.py without real battles: a fake vcmitest prints what AIDuelTest prints.

    python3 -I test/battleAI/duel/test_run_stages.py

The fake battle's end is chosen by FAKE_DUEL_RULES (JSON: "<left faction> <right faction> <bonus L> <seed>" -> win_l, win_r,
draw, unfinished, timeout, rejected, crash, slow); everything else is a win of the left side.
"""
import csv
import importlib.util
import json
import os
import stat
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
RUNNER = HERE / "run_stages.py"

FAKE_VCMITEST = r'''#!/usr/bin/env python3
import json, os, sys, time
e = os.environ
rule = json.loads(e.get("FAKE_DUEL_RULES", "{}")).get(
    f"{e['VCMI_DUEL_FACTION_L']} {e['VCMI_DUEL_FACTION_R']} {e['VCMI_DUEL_BONUS_L']} {e['VCMI_DUEL_SEED']}", "win_l")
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
    print("AIDuelTest.cpp:486: Failure\nbattle did not finish in 1000 actions")
    sys.exit(1)
if rule == "rejected":
    print(f"DUEL_REJECTED seed={e['VCMI_DUEL_SEED']} ai={e['VCMI_DUEL_LEFT']} action=bad")
    sys.exit(1)
w = {"win_r": "R", "draw": "draw"}.get(rule, "L")
print(f"DUEL_RESULT seed={e['VCMI_DUEL_SEED']} L={e['VCMI_DUEL_LEFT']} R={e['VCMI_DUEL_RIGHT']} winner={w} rounds=3 actions=20 ms=50 "
      f"L_avg_ms=12.5 L_max_ms=40 R_avg_ms=3.25 R_max_ms=9 L_ai_start=1000 L_ai_kept=600 R_ai_start=1000 R_ai_kept=0")
'''

EARLY_BATTLES = 45 * 2 * 2  # pairs with mirrors x orientations x variants


def load_runner():
    spec = importlib.util.spec_from_file_location("run_stages", RUNNER)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class RunnerTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        root = Path(self.tmp.name)
        self.bin = root / "bin" / "vcmitest"
        (root / "bin" / "AI").mkdir(parents=True)
        self.bin.write_text(FAKE_VCMITEST)
        self.bin.chmod(self.bin.stat().st_mode | stat.S_IXUSR)
        (root / "bin" / "AI" / "libMCTSBattleAI.so").write_text("fake library")
        self.out = root / "out"
        self.env = {k: v for k, v in os.environ.items() if not k.startswith("VCMI_")}

    def tearDown(self):
        self.tmp.cleanup()

    def run_stages(self, *extra, env=None, check=True):
        cmd = [sys.executable, "-I", str(RUNNER), "--bin", str(self.bin), "--out", str(self.out), "--stage", "early", "--seeds", "1",
               "--par", "8", "--timeout", "1", "--ai-left", "MCTSBattleAI", "--ai-right", "BattleAI", *extra]
        p = subprocess.run(cmd, env=dict(self.env, **(env or {})), capture_output=True, text=True)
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
             "core:dungeon core:castle 0 1": "crash", "core:stronghold core:castle 0 1": "rejected",
             "core:fortress core:castle 0 1": "draw", "core:conflux core:castle 0 1": "win_r"}

    def test_outcomes_rows_and_passport(self):
        self.run_stages(env={"FAKE_DUEL_RULES": json.dumps(self.RULES), "VCMI_MCTS_ITERS": "300"})
        rows = self.rows()
        self.assertEqual(len(rows), EARLY_BATTLES)
        self.assertEqual(len({tuple(r[k] for k in ("stage", "variant", "a", "b", "orient", "seed")) for r in rows}), EARLY_BATTLES)
        want = {"core:tower": "timeout", "core:inferno": "unfinished", "core:dungeon": "crash", "core:stronghold": "rejected",
                "core:fortress": "draw", "core:conflux": "win"}
        for faction, outcome in want.items():
            self.assertEqual(self.row(faction, "core:castle")["outcome"], outcome, faction)
        self.assertEqual(self.row("core:conflux", "core:castle")["winner"], "R")
        r = self.row("core:castle", "core:rampart")
        self.assertEqual((r["ai_l"], r["ai_r"], r["outcome"], r["winner"]), ("MCTSBattleAI", "BattleAI", "win", "L"))
        self.assertEqual((r["l_avg_ms"], r["r_avg_ms"], r["l_max_ms"], r["r_max_ms"]), ("12.5", "3.25", "40", "9"))
        self.assertTrue(r["raw"].startswith("DUEL_RESULT seed=1 L=MCTSBattleAI"), r["raw"])
        self.assertRegex(r["mcts_hash"], r"^[0-9a-f]{12}$")
        # the output of a stopped battle is kept
        timeout_file = next((self.out / "failures").glob("early_equal_core-castle_core-tower_1_1.txt"))
        self.assertIn("--- round 1 ---", timeout_file.read_text())
        self.assertIn("outcome=timeout", timeout_file.read_text())
        # passport
        m = json.loads((self.out / "manifest.json").read_text())
        self.assertEqual((m["ai_left"], m["ai_right"], m["par"], m["timeout"]), ("MCTSBattleAI", "BattleAI", 8, 1))
        self.assertEqual(m["env"], {"VCMI_MCTS_ITERS": "300"})
        self.assertEqual(m["binary"]["libs"], 1)
        self.assertEqual(len(m["binary"]["sha256"]), 64)
        self.assertIn("commit", m["git"])
        self.assertEqual(len(m["runs"]), 1)
        # report counts every kind of end
        report = (self.out / "report.md").read_text()
        self.assertIn("AI: MCTSBattleAI (left) vs BattleAI (right)", report)
        self.assertIn("win 170, draw 2, unfinished 2, timeout 2, rejected 2, crash 2", report)
        self.assertIn("left AI mean 12 ms, longest 40 ms", report)

    def test_resume_keeps_failures_and_writes_no_duplicates(self):
        rules = {"FAKE_DUEL_RULES": json.dumps(self.RULES)}
        self.run_stages(env=rules)
        before = self.rows()
        p = self.run_stages(env=rules)
        self.assertIn("0 battles to run (180 already in results, 8 of them did not finish", p.stdout)
        self.assertEqual(self.rows(), before)
        # --retry-failed runs the eight failed battles again (each rule hits the equal and the unequal variant), now they end; still one row per battle
        p = self.run_stages("--retry-failed")
        self.assertIn("8 battles to run", p.stdout)
        rows = self.rows()
        self.assertEqual(len(rows), EARLY_BATTLES)
        self.assertEqual({r["outcome"] for r in rows}, {"win", "draw"})
        self.assertEqual(len(json.loads((self.out / "manifest.json").read_text())["runs"]), 2)

    def test_other_configuration_is_refused(self):
        self.run_stages("--dry-run")
        self.assertFalse((self.out / "manifest.json").exists())
        self.run_stages(env={"VCMI_MCTS_ITERS": "100"})
        before = (self.out / "results.tsv").read_text()
        for extra, env, what in ((("--seeds", "2"), {"VCMI_MCTS_ITERS": "1000"}, "env"),
                                 (("--seeds", "2", "--ai-left", "BattleAI"), {"VCMI_MCTS_ITERS": "100"}, "ai_left"),
                                 (("--seeds", "2", "--par", "2"), {"VCMI_MCTS_ITERS": "100"}, "par")):
            p = self.run_stages(*extra, env=env, check=False)
            self.assertNotEqual(p.returncode, 0)
            self.assertIn(f"  {what}:", p.stderr)
            self.assertEqual((self.out / "results.tsv").read_text(), before)
        self.bin.write_text(FAKE_VCMITEST + "\n# rebuilt\n")
        p = self.run_stages("--seeds", "2", env={"VCMI_MCTS_ITERS": "100"}, check=False)
        self.assertIn("binary.sha256", p.stderr)
        # a second seed with the same configuration continues in the same folder
        self.bin.write_text(FAKE_VCMITEST)
        p = self.run_stages("--seeds", "2", env={"VCMI_MCTS_ITERS": "100"})
        self.assertIn("180 battles to run (180 already in results", p.stdout)
        self.assertEqual(len(self.rows()), 2 * EARLY_BATTLES)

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
        self.assertIn("win 1, draw 0, unfinished 0, timeout 1", p.stdout)

    def test_results_are_written_as_battles_end(self):
        # the first battle of the run is slow; the battles after it are written before it
        self.run_stages(env={"FAKE_DUEL_RULES": json.dumps({"core:castle core:castle 0 1": "slow"})})
        rows = self.rows()
        first = [i for i, r in enumerate(rows) if (r["variant"], r["a"], r["b"], r["orient"]) == ("equal", "core:castle", "core:castle", "0")]
        self.assertEqual(len(first), 1)
        self.assertGreater(first[0], 8)


class JobOrderTest(unittest.TestCase):
    def test_seed_is_the_outermost_loop(self):
        rs = load_runner()
        cfg, stages = rs.load_config()
        jobs = rs.job_list(cfg, stages, 3)
        per_seed = len(jobs) // 3
        self.assertEqual(per_seed, len(stages) * EARLY_BATTLES)
        self.assertEqual([j["seed"] for j in jobs], [s for s in (1, 2, 3) for _ in range(per_seed)])
        self.assertEqual({j["stage"] for j in jobs[:per_seed]}, set(stages))


if __name__ == "__main__":
    unittest.main()
