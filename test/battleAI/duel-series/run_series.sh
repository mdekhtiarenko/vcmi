#!/usr/bin/env bash
# run_series.sh SERIES   - plays one duel series from $DUELS/configs/SERIES.conf, seed by seed, resumable
# run_series.sh summary SERIES REF
# conf line:  name|bin_dir|ms_per_move|C|rollout_rounds      opponents: OPPONENTS env (space separated)
set -euo pipefail
DUELS=${DUELS:-$HOME/Documents/HMM3/duels}
SEEDS=${SEEDS:-50}                                # 50 seeds x 2 sides = 100 duels per config and opponent
SPELLS=${SPELLS:-core:slow,core:haste,core:lightningBolt,core:bless,core:magicArrow,core:curse}
if [ -z "${PAR:-}" ]; then
	cores=$(lscpu -p=Core,Socket 2>/dev/null | grep -v '^#' | sort -u | wc -l); [ "$cores" -gt 0 ] || cores=$(nproc)
	PAR=$(( cores > 1 ? cores - 1 : 1 ))
fi
XDG=$DUELS/xdg

one() {   # one SERIES CFG OPP SEED SIDE
	local series=$1 cfg=$2 opp=$3 seed=$4 side=$5 out=$DUELS/$1
	mkdir -p "$out/logs" "$out/stats"
	IFS='|' read -r name bin ms c rounds < <(grep "^$cfg|" "$DUELS/configs/$series.conf")
	local l r; if [ "$side" = L ]; then l=MCTSBattleAI; r=$opp; else l=$opp; r=MCTSBattleAI; fi
	local tag=${cfg}_${opp}_s${seed}_${side}
	local limit=$(( 600 + 200 * ms / 1000 ))   # seconds; a duel past this counts as "timeout"
	local res rc=0
	res=$(cd "$bin" && timeout "$limit" env XDG_DATA_HOME="$XDG/data" XDG_CONFIG_HOME="$XDG/config" XDG_CACHE_HOME="$XDG/cache" \
		VCMI_DUEL_LEFT=$l VCMI_DUEL_RIGHT=$r VCMI_DUEL_SEED=$seed VCMI_DUEL_SPELLS=$SPELLS \
		VCMI_MCTS_ITERS=100000000 VCMI_MCTS_MAX_MS=$ms VCMI_MCTS_C=$c VCMI_MCTS_ROLLOUT_ROUNDS=$rounds \
		VCMI_DUEL_LOG="$out/logs/$tag.txt" VCMI_MCTS_STATS="$out/stats/$tag.txt" \
		./vcmitest --gtest_filter='AIDuelTest.WholeBattleBetweenTwoAIs' 2>&1) || rc=$?
	local rejected; rejected=$(grep -c '^DUEL_REJECTED' <<<"$res" || true)
	local line; line=$(grep '^DUEL_RESULT' <<<"$res" | head -1 || true)
	local outcome=fail
	if [ "$rc" = 124 ]; then outcome=timeout
	elif [ -n "$line" ]; then
		local w; w=$(sed -n 's/.* winner=\([^ ]*\).*/\1/p' <<<"$line")
		if [ "$w" = "$side" ]; then outcome=win; elif [ "$w" = draw ]; then outcome=draw; else outcome=loss; fi
	else printf '%s\n' "$res" | tail -30 > "$out/logs/${tag}.fail.txt"
	fi
	printf '%s\t%s\t%s\t%s\t%s\t%s\n' "$cfg" "$opp" "$seed" "$side" "$outcome" "$rejected" >> "$out/results.tsv"
}

series() {
	local s=$1 out=$DUELS/$1
	mkdir -p "$out/logs" "$out/stats"; touch "$out/results.tsv"
	echo "series $s: PAR=$PAR SEEDS=$SEEDS opponents: $OPPONENTS"
	for seed in $(seq "${FIRST:-1}" "$SEEDS"); do for side in L R; do for opp in $OPPONENTS; do
		cut -d'|' -f1 "$DUELS/configs/$s.conf" | grep -v '^\s*$' | while read -r cfg; do echo "$cfg $opp $seed $side"; done
	done; done; done | while read -r cfg opp seed side; do
		awk -F'\t' -v k="$cfg $opp $seed $side" '$5!="fail" && ($1" "$2" "$3" "$4)==k {f=1} END{exit !f}' "$out/results.tsv" || echo "$cfg $opp $seed $side"
	done | xargs -r -P "$PAR" -L 1 bash "$0" one "$s"
	touch "$out/DONE"
}

summary() {   # summary SERIES REF_CONFIG
	python3 - "$DUELS/$1/results.tsv" "$2" "$DUELS/configs/$1.conf" <<'PY'
import sys, math
from math import comb
res, ref, conf = sys.argv[1], sys.argv[2], sys.argv[3]
order = [l.split('|')[0] for l in open(conf) if l.strip()]
rows, other, rej = {}, {}, {}
for l in open(res):
    f = l.rstrip('\n').split('\t')
    if len(f) < 6: continue
    v, o, s, d, out, r = f
    if out in ('win', 'loss', 'draw'):
        rows[(v, o, s, d)] = int(out == 'win'); rej[(v, o)] = rej.get((v, o), 0) + int(r)
    else:
        other.setdefault((v, o), {}).setdefault(out, 0); other[(v, o)][out] += 1
def wilson(w, n, z=1.96):
    p = w / n; c = (p + z*z/(2*n)) / (1 + z*z/n); h = z*math.sqrt(p*(1-p)/n + z*z/(4*n*n)) / (1 + z*z/n)
    return p, c - h, c + h
def mcn(b, c):
    n = b + c
    return 1.0 if n == 0 else min(1.0, 2*sum(comb(n, t) for t in range(min(b, c)+1)) / 2**n)
for o in sorted({k[1] for k in rows}):
    print(f'vs {o}: MCTS wins, 95% interval (Wilson)')
    for v in order:
        ks = [k for k in rows if k[0] == v and k[1] == o]
        if not ks: continue
        w, n = sum(rows[k] for k in ks), len(ks); p, lo, hi = wilson(w, n)
        print(f'  {v:12} {w:3}/{n:3} = {100*p:5.1f}%  ({100*lo:.1f}-{100*hi:.1f}%, +-{100*(hi-lo)/2:.1f})  rejected {rej.get((v,o),0)}  not finished {other.get((v,o),{})}')
    print(f'  paired with {ref} (same seed and side):')
    for v in order:
        if v == ref: continue
        pr = [(rows[k], rows[(ref,) + k[1:]]) for k in rows if k[0] == v and k[1] == o and (ref,) + k[1:] in rows]
        if not pr: continue
        n = len(pr); b = sum(a > r for a, r in pr); c = sum(a < r for a, r in pr)
        se = math.sqrt(max(0, (b + c) - (b - c)**2 / n)) / n
        print(f'    {v:12} minus {ref}: {100*(b-c)/n:+.1f} points (+-{196*se:.1f}), won only by {v} {b}, only by {ref} {c}, McNemar p={mcn(b, c):.3f}')
PY
}

case "${1:-}" in
	one) shift; one "$@" ;;
	summary) summary "$2" "$3" ;;
	*) series "$1" ;;
esac
