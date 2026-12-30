# Stage duels

Battles between every pair of towns at three stages of the game, played by the real combat AIs in `AIDuelTest`
(`test/battleAI/AIDuelTest.cpp`) without client or graphics.

```
test/battleAI/duel/run.sh                      # all stages, 10 seeds, 6 battles in parallel
test/battleAI/duel/run.sh --stage early --seeds 1 --par 4
test/battleAI/duel/run.sh --dry-run            # only count the battles
test/battleAI/duel/run.sh --report-only        # rebuild report.md from saved results
test/battleAI/duel/run.sh --retry-failed       # run again the battles that did not finish
python3 -I test/battleAI/duel/test_run_stages.py  # checks of the runner with a fake vcmitest, no battles
```

It needs `vcmitest` (`cmake -DENABLE_TEST=ON`, `ninja vcmitest`) and the original game data installed for VCMI. Options: `--bin`, `--ai-left`,
`--ai-right` (any name AIDuelTest knows), `--seeds`, `--par`, `--mem-limit 1G` (wraps each battle in `systemd-run`), `--out`.
Interrupted runs continue where they stopped, but only with the same configuration: the first run writes `manifest.json`,
the passport of the folder (AIs, the `VCMI_*` variables, git commit and whether the tree is dirty, sha256 of `vcmitest` and of the
libraries next to it, `--par`, `--timeout`, hero, factions, stages). A run whose passport differs stops and names the differences;
use a new `--out` for it. More seeds or another stage with the same passport continue in the same folder.

## Layout

- `duel.json`: the nine factions, the hero (`core:lordHaart`, his starting skills go to both sides), the AIs, the number of seeds.
- `stages/<stage>/stage.json`: `early` (levels 1-4, 1 week, base creatures), `mid` (levels 1-6, 3 weeks, upgraded),
  `late` (levels 1-7, 5 weeks, upgraded) and the bonus of the unequal fights (25%).
- `run_stages.py`: the runner, the statistics and the report. `run.sh` starts it.

## Method

- Army: weekly growth of a fully built town with Castle and hordes, no Grail, times the weeks; one stack per creature level.
  The test computes the numbers from the game data, so they are not stored here.
- Every pair of the nine factions, mirrors included (45), is played in both orientations; this is done with equal armies and with
  +25% on every stack of the first faction of the pair, for each seed.
- Results: `manifest.json`, `results.tsv` (one battle per row), `armies.tsv`, `report.md`, `failures/` in `results/`
  (ignored by git, as they derive from the game data). Every row names the AIs, a short hash of the `VCMI_MCTS_*` variables,
  the mean and longest decision time of each side and the raw `DUEL_RESULT` line. Rows are written as the battles end;
  the seed is the outermost loop, so a stopped run has whole seeds.
- Every battle ends as `win`, `draw`, `unfinished` (1000 actions), `timeout` (`--timeout`), `rejected` (the server refused an action)
  or `crash`. The report counts each kind; the win rates use the finished battles. A battle that did not finish keeps its row and its
  output in `failures/` and is not run again unless `--retry-failed` is given.
  The report gives the win rates with 95% Wilson intervals and exact binomial p-values, and the share of the army's aiValue kept by the winner
  (won battles only; units that are not casualties count in full, even if hurt).

The environment variables the runner sets for AIDuelTest (`VCMI_DUEL_STAGE`, `_FACTION_L/R`, `_LEVELS`, `_WEEKS`, `_UPGRADED`, `_BONUS_L/R`, `_HERO`)
are described at the top of `AIDuelTest.cpp`.
