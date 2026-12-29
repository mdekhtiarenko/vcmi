# Stage duels

Battles between every pair of towns at three stages of the game, played by the real combat AIs in `AIDuelTest`
(`test/battleAI/AIDuelTest.cpp`) without client or graphics.

```
test/battleAI/duel/run.sh                      # all stages, 10 seeds, 6 battles in parallel
test/battleAI/duel/run.sh --stage early --seeds 1 --par 4
test/battleAI/duel/run.sh --dry-run            # only count the battles
test/battleAI/duel/run.sh --report-only        # rebuild report.md from saved results
```

It needs `vcmitest` (`cmake -DENABLE_TEST=ON`, `ninja vcmitest`) and the original game data installed for VCMI. Options: `--bin`, `--ai-left`,
`--ai-right` (any name AIDuelTest knows), `--seeds`, `--par`, `--mem-limit 1G` (wraps each battle in `systemd-run`), `--out`.
Interrupted runs continue where they stopped.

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
- Results: `results.tsv` (one battle per row), `armies.tsv`, `report.md` in `results/` (ignored by git, as they derive from the game data).
  The report gives the win rates with 95% Wilson intervals and exact binomial p-values, and the share of the army's aiValue kept by the winner
  (won battles only; units that are not casualties count in full, even if hurt).

The environment variables the runner sets for AIDuelTest (`VCMI_DUEL_STAGE`, `_FACTION_L/R`, `_LEVELS`, `_WEEKS`, `_UPGRADED`, `_BONUS_L/R`, `_HERO`)
are described at the top of `AIDuelTest.cpp`.
