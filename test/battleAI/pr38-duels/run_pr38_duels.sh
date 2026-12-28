#!/usr/bin/env bash
# What PR #38 (tree descent checks whose turn it is and which actions are legal) gives MCTSBattleAI.
# Two builds of the fork's develop: "with" = develop as is, "without" = develop with the #38 merge reverted.
# MCTSBattleAI, 1 s per move, C = 1.4, against BattleAI (original model) and BattleAIImprovedModel.
# Seeds 1..SEEDS, MCTS on both sides: 2*SEEDS duels per pairing, 4 pairings, played seed by seed.
#
# Usage:  bash run_pr38_duels.sh prepare   # worktrees + two test builds + clean data dir (your own tree and build stay as they are)
#         bash run_pr38_duels.sh smoke     # 4 duels (seed 1, MCTS on the left), one per pairing
#         bash run_pr38_duels.sh duels     # the series; can be stopped and started again, finished duels are kept
#         bash run_pr38_duels.sh summary   # win rates, 95% intervals, paired test
#         bash run_pr38_duels.sh all       # prepare + duels + summary
set -euo pipefail

REPO=${REPO:-$HOME/Documents/HMM3/vcmi}           # your clone; only fetch and "git worktree add" touch it
REMOTE=${REMOTE:-fork}                            # remote of github.com/mdekhtiarenko/vcmi
WORK=${WORK:-$HOME/Documents/HMM3/pr38-duels}     # everything this script makes goes here
PR38_MERGE=${PR38_MERGE:-329af9426563bde85f2151c1f8c95a2a07a0aabd}   # "Merge pull request #38" on develop
SEEDS=${SEEDS:-75}                                # 75 seeds x 2 sides = 150 duels per pairing
MS=${MS:-1000}                                    # time per MCTS move, ms
C=${C:-1.4}                                       # UCB1 exploration constant
SPELLS=${SPELLS:-core:slow,core:haste,core:lightningBolt,core:bless,core:magicArrow,core:curse}
OPPONENTS=${OPPONENTS:-"BattleAI BattleAIImprovedModel"}
if [ -z "${PAR:-}" ]; then                        # parallel duels: physical cores minus one
	cores=$(lscpu -p=Core,Socket 2>/dev/null | grep -v '^#' | sort -u | wc -l); [ "$cores" -gt 0 ] || cores=$(nproc)
	PAR=$(( cores > 1 ? cores - 1 : 1 ))
fi
XDG=$WORK/xdg
OUT=$WORK/results
HERE=$(cd "$(dirname "$0")" && pwd)

build_dir() { echo "$WORK/build-$1"; }

prepare() {
	git -C "$REPO" fetch "$REMOTE" develop
	local base; base=$(git -C "$REPO" rev-parse "$REMOTE/develop")
	echo "develop = $(git -C "$REPO" log -1 --format='%h %s' "$base")"
	git -C "$REPO" merge-base --is-ancestor "$PR38_MERGE" "$base" || { echo "develop has no #38 merge $PR38_MERGE"; exit 1; }
	local missing="" subjects; subjects=$(git -C "$REPO" log --format=%s "$PR38_MERGE..$base")
	for n in 41 42 43 44 45; do
		grep -q "#$n\b" <<<"$subjects" || missing="$missing #$n"
	done
	if [ -n "$missing" ] && [ "${FORCE:-0}" != 1 ]; then
		echo "Not merged into develop yet:$missing. Merge them first, or run with FORCE=1 to go on anyway."; exit 1
	fi
	mkdir -p "$WORK"
	for v in with without; do
		local src=$WORK/src-$v
		[ -e "$src" ] && git -C "$REPO" worktree remove --force "$src"
		git -C "$REPO" worktree add --detach "$src" "$base"
		git -C "$src" submodule update --init --depth 1 test/googletest
	done
	git -C "$WORK/src-without" revert -m 1 --no-edit "$PR38_MERGE"
	git -C "$WORK/src-without" log -2 --format='  without: %h %s'

	local launcher=""; command -v ccache >/dev/null && launcher="-DCMAKE_CXX_COMPILER_LAUNCHER=ccache -DCMAKE_C_COMPILER_LAUNCHER=ccache"
	for v in with without; do
		cmake -G Ninja -S "$WORK/src-$v" -B "$(build_dir $v)" -DCMAKE_BUILD_TYPE=Release $launcher \
			-DENABLE_CLIENT=OFF -DENABLE_LAUNCHER=OFF -DENABLE_EDITOR=OFF -DENABLE_LOBBY=OFF -DENABLE_VIDEO=OFF \
			-DENABLE_TRANSLATIONS=OFF -DENABLE_DISCORD=OFF -DENABLE_MMAI=OFF -DENABLE_NULLKILLER2_AI=OFF \
			-DENABLE_MCTS_AI=ON -DENABLE_TEST=ON
		ninja -C "$(build_dir $v)" vcmitest
	done

	# clean data dir: only your Heroes III Data files, no mods, no settings of your game
	local lod=${H3BITMAP:-}
	[ -n "$lod" ] || lod=$(find "$HOME/.local/share/vcmi" -maxdepth 2 -iname 'h3bitmap.lod' 2>/dev/null | head -1)
	[ -f "$lod" ] || { echo "H3bitmap.lod not found; run with H3BITMAP=/path/to/H3bitmap.lod"; exit 1; }
	rm -rf "$XDG"; mkdir -p "$XDG/data/vcmi/Data" "$XDG/config" "$XDG/cache"
	for f in "$(dirname "$lod")"/*; do ln -s "$f" "$XDG/data/vcmi/Data/$(basename "$f")"; done
	echo "data: $(dirname "$lod") -> $XDG/data/vcmi/Data"
}

# one duel: one <with|without> <opponent> <seed> <L|R>
one() {
	local v=$1 opp=$2 seed=$3 side=$4 l r
	if [ "$side" = L ]; then l=MCTSBattleAI; r=$opp; else l=$opp; r=MCTSBattleAI; fi
	local tag=${v}_${opp}_s${seed}_${side}
	local res
	res=$(cd "$(build_dir "$v")/bin" && env XDG_DATA_HOME="$XDG/data" XDG_CONFIG_HOME="$XDG/config" XDG_CACHE_HOME="$XDG/cache" \
		VCMI_DUEL_LEFT=$l VCMI_DUEL_RIGHT=$r VCMI_DUEL_SEED=$seed VCMI_DUEL_SPELLS=$SPELLS \
		VCMI_MCTS_ITERS=100000000 VCMI_MCTS_MAX_MS=$MS VCMI_MCTS_C=$C \
		VCMI_DUEL_LOG="$OUT/logs/$tag.txt" VCMI_MCTS_STATS="$OUT/stats/$tag.txt" \
		./vcmitest --gtest_filter='AIDuelTest.WholeBattleBetweenTwoAIs' 2>&1 || true)
	local rejected; rejected=$(grep -c '^DUEL_REJECTED' <<<"$res" || true)
	local line; line=$(grep '^DUEL_RESULT' <<<"$res" | head -1 || true)
	local outcome=fail
	if [ -n "$line" ]; then
		local w; w=$(sed -n 's/.* winner=\([^ ]*\).*/\1/p' <<<"$line")
		if [ "$w" = "$side" ]; then outcome=win; elif [ "$w" = draw ]; then outcome=draw; else outcome=loss; fi
	fi
	printf '%s\t%s\t%s\t%s\t%s\t%s\n' "$v" "$opp" "$seed" "$side" "$outcome" "$rejected" >> "$OUT/results.tsv"
	echo "$tag $outcome"
}

jobs() {
	for s in $(seq "${FIRST:-1}" "$1"); do for side in L R; do for opp in $OPPONENTS; do for v in with without; do
		echo "$v $opp $s $side"; done; done; done; done
}

run_jobs() {
	mkdir -p "$OUT/logs" "$OUT/stats"; touch "$OUT/results.tsv"
	# skip duels already in results.tsv (except failed ones)
	jobs "$1" | while read -r v opp s side; do
		awk -F'\t' -v k="$v $opp $s $side" '$5!="fail" && ($1" "$2" "$3" "$4)==k {f=1} END{exit !f}' "$OUT/results.tsv" || echo "$v $opp $s $side"
	done | xargs -r -P "$PAR" -L 1 bash "$0" one
}

case "${1:-}" in
	prepare) prepare ;;
	one) shift; one "$@" ;;
	smoke) mkdir -p "$OUT/logs" "$OUT/stats"; jobs 1 | grep ' L$' | xargs -r -P "$PAR" -L 1 bash "$0" one ;;
	duels) echo "parallel duels: $PAR"; run_jobs "$SEEDS" ;;
	summary) python3 "$HERE/summary_pr38.py" "$OUT/results.tsv" ;;
	all) prepare; echo "parallel duels: $PAR"; run_jobs "$SEEDS"; python3 "$HERE/summary_pr38.py" "$OUT/results.tsv" ;;
	*) sed -n '2,15p' "$0"; exit 1 ;;
esac
