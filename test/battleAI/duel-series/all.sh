#!/usr/bin/env bash
# all.sh: the three series one after another (#38, C, budgets); each writes $DUELS/<series>/summary.txt and DONE
set -uo pipefail
H=$(cd "$(dirname "$0")" && pwd); DUELS=${DUELS:-$HOME/Documents/HMM3/duels}
OPPONENTS="BattleAI BattleAIImprovedModel" bash "$H/run_series.sh" pr38
bash "$H/run_series.sh" summary pr38 no38 > "$DUELS/pr38/summary.txt"
OPPONENTS="BattleAI" bash "$H/run_series.sh" c
bash "$H/run_series.sh" summary c C1.4 > "$DUELS/c/summary.txt"
OPPONENTS="BattleAI BattleAIImprovedModel" bash "$H/run_series.sh" budget
bash "$H/run_series.sh" summary budget 10s > "$DUELS/budget/summary.txt"
touch "$DUELS/ALL_DONE"
