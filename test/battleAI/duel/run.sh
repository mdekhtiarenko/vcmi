#!/usr/bin/env bash
# Runs the stage duels. Usage: test/battleAI/duel/run.sh [--stage early|mid|late]... [--seeds N] [--par N] [--bin path/to/vcmitest]
#                                                    [--ai-left NAME] [--ai-right NAME] [--out DIR] [--mem-limit 1G] [--timeout S] [--max-actions N] [--unequal]
#                                                    [--retry-failed] [--report-only] [--dry-run]
exec python3 -I "$(dirname "$(readlink -f "$0")")/run_stages.py" "$@"
