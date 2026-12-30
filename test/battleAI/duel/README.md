# Stage duels

Battles between every pair of towns at three stages of the game, played by the real combat AIs in `AIDuelTest`
(`test/battleAI/AIDuelTest.cpp`) without client or graphics.

```
test/battleAI/duel/run.sh                      # all stages, 10 seeds, 6 battles in parallel
test/battleAI/duel/run.sh --stage early --seeds 1 --par 4
test/battleAI/duel/run.sh --dry-run            # only count the battles
test/battleAI/duel/run.sh --report-only        # rebuild report.md from saved results
test/battleAI/duel/run.sh --retry-failed       # run again the battles that failed (timeout, rejected, crash)
test/battleAI/duel/run.sh --unequal            # also the fights with +25% on one side (off for now)
python3 -I test/battleAI/duel/test_run_stages.py  # checks of the runner with a fake vcmitest, no battles
```

It needs Python 3.9 or newer, `vcmitest` (`cmake -DENABLE_TEST=ON`, `ninja vcmitest`) and the original game data installed for VCMI.
Options: `--bin`, `--ai-left`, `--ai-right` (any name AIDuelTest knows), `--seeds`, `--par`, `--mem-limit 1G` (wraps each battle in
`systemd-run`), `--timeout` (seconds per battle, default 1800), `--max-actions` (default 5000), `--out`, `--config` (folder with
`duel.json` and `stages/`, default this folder).
Interrupted runs continue where they stopped, but only with the same configuration: the first run writes `manifest.json`,
the passport of the folder (AIs, the `VCMI_*` variables, git commit and whether the tree is dirty, sha256 of `vcmitest` and of the
libraries next to it, sha256 of VCMI's JSON configs, `--timeout`, `--max-actions`, `--unequal`, MCTS's C, time cap and seed mode,
hero, factions, stages). A run whose passport differs stops and names the differences; use a new `--out` for it. A new git commit,
`--par`, `--mem-limit` or `--timeout` only gives a warning (the hashes catch any change of the battle code and data, MCTS's budget is
iterations, not time, and a battle stopped by `--timeout` is not a result but run again), and each run records its own.
`--unequal` is part of the passport, so the +25% fights cannot be added to a folder later: run them in a new `--out`. The game's own files are not hashed. More seeds or another stage with the
same passport continue in the same folder. One run at a time per folder: a second one exits while the first holds `.lock`.

## Layout

- `duel.json` (in `--config`): the factions, the hero (his starting skills go to both sides), the AIs, the number of seeds.
- `stages/<stage>/stage.json` (in `--config`): creature levels, weeks of growth, upgraded or not, and the bonus of the unequal fights.
- The setups in this folder: the nine factions, hero `core:lordHaart`, 10 seeds; stages `early` (levels 1-4, 1 week, base
  creatures), `mid` (levels 1-6, 3 weeks, upgraded), `late` (levels 1-7, 5 weeks, upgraded), unequal bonus 25%. Army sizes are not
  stored: the test computes them from the game data at run time.
- `run_stages.py`: the runner, the statistics and the report. `run.sh` starts it.

## Method

- Army: weekly growth of a fully built town with Castle and hordes, no Grail, times the weeks; one stack per creature level.
  The test computes the numbers from the game data, so they are not stored here.
- Every pair of the nine factions, mirrors included (45), is played in both orientations with equal armies, for each seed;
  with `--unequal` also with +25% on every stack of the first faction of the pair.
- Results: `manifest.json`, `results.tsv` (one battle per row), `armies.tsv`, `report.md`, `limit_draws/`, `failures/` in `results/`
  (ignored by git, as they derive from the game data). Every row names the AIs, a short hash of the MCTS settings, MCTS's C and seed,
  the mean and longest decision time of each side, the signed margin and the raw `DUEL_RESULT` or `DUEL_LIMIT` line. Rows are
  written as the battles end; the seed is the outermost loop, so a stopped run has whole seeds. A line cut by a killed run is
  skipped and that battle runs again.
- MCTS: unless `VCMI_MCTS_C` is set, the runner gives it C=0.1 (develop's default since PR #47, so an older build plays the same).
  Its budget is the number of iterations; unless `VCMI_MCTS_MAX_MS` is set, the time cap per decision is 60 s, only a safety net.
  The runner reads MCTS's per-decision stats (`VCMI_MCTS_STATS`, unless you set it) and counts the decisions that still hit the
  cap (columns `mcts_decisions`, `mcts_capped`; the report says when any did, and when you set `VCMI_MCTS_STATS` so nothing was counted).
  Unless `VCMI_MCTS_SEED` is set, every battle gets its own MCTS seed, a hash of the battle seed, stage, variant, pair and sides:
  each battle has its own randomness and still replays the same.
  With MCTS on both sides, both read the same variable, so they get the same seed.
- Every battle ends as `win`, `draw`, `limit_draw`, `timeout`, `rejected` (the server refused an action) or `crash`. `limit_draw` is
  a battle stopped by `--max-actions`: it counts as a draw, the report lists it apart, and its whole output is kept in `limit_draws/`
  to look into (column `limit`: `actions`). Without `DUEL_LIMIT` a "did not finish" is a `crash`: every `vcmitest` that reads
  `VCMI_DUEL_MAX_ACTIONS` prints it at the cap. A battle that ends without a result before the cap is a `crash`. `timeout` (`--timeout`)
  depends on the machine, so it is not a result; a `DUEL_RESULT` printed before it still counts. A `timeout`, `rejected` or `crash`
  battle keeps its row and its output in `failures/` and is not run again unless `--retry-failed` is given; its old row stays until
  the new one is written, and its old log is removed then.
- The report gives the win rates with 95% Wilson intervals and exact binomial p-values; the signed margin from MCTS's side (the
  left AI's when neither or both are MCTS; a win +its kept share of aiValue, a loss -the enemy's kept share, a draw or limit draw 0)
  per stage and per pair, with a 95% t interval over independent groups (both sides of a pair with one seed count once; no
  interval below 3 groups, so a pair needs 3 seeds);
  and the share of the army's aiValue kept by the winner (won battles only; units that are not casualties count in full, even if hurt).

The environment variables the runner sets for AIDuelTest (`VCMI_DUEL_STAGE`, `_FACTION_L/R`, `_LEVELS`, `_WEEKS`, `_UPGRADED`, `_BONUS_L/R`, `_HERO`)
are described at the top of `AIDuelTest.cpp`.
