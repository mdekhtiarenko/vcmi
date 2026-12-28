#!/usr/bin/env python3
"""Summary of the #38 duels: results.tsv lines  version opponent seed side outcome rejected."""
import sys, math
from collections import defaultdict
from math import comb

rows = {}
rejected = defaultdict(int)
fails = defaultdict(int)
for line in open(sys.argv[1]):
    f = line.rstrip('\n').split('\t')
    if len(f) < 6:
        continue
    v, opp, seed, side, outcome, rej = f
    if outcome == 'fail':
        fails[(v, opp)] += 1
        continue
    rows[(v, opp, int(seed), side)] = 1 if outcome == 'win' else 0   # the last line of a duel counts
    rejected[(v, opp)] += int(rej)

def wilson(w, n, z=1.96):
    if n == 0:
        return 0, 0, 0
    p = w / n
    c = (p + z * z / (2 * n)) / (1 + z * z / n)
    h = z * math.sqrt(p * (1 - p) / n + z * z / (4 * n * n)) / (1 + z * z / n)
    return p, c - h, c + h

def mcnemar(b, c):
    n = b + c
    if n == 0:
        return 1.0
    return min(1.0, 2 * sum(comb(n, t) for t in range(0, min(b, c) + 1)) / 2 ** n)

opps = sorted({k[1] for k in rows})
print('MCTSBattleAI, 1 s per move. Wins of MCTS, 95% interval (Wilson):')
for opp in opps:
    for v in ('with', 'without'):
        keys = [k for k in rows if k[0] == v and k[1] == opp]
        w, n = sum(rows[k] for k in keys), len(keys)
        p, lo, hi = wilson(w, n)
        print(f'  {v:7} #38 vs {opp:22} {w:3}/{n:3} = {100*p:5.1f}%  ({100*lo:.1f}-{100*hi:.1f}%, +-{100*(hi-lo)/2:.1f})'
              f'  rejected moves {rejected[(v, opp)]}, failed runs {fails[(v, opp)]}')

print('Paired (same seed and side in both versions): difference "with" minus "without"')
for group in opps + ['both opponents']:
    sel = opps if group == 'both opponents' else [group]
    pairs = [(rows[('with', o, s, d)], rows[('without', o, s, d)])
             for (v, o, s, d) in rows if v == 'with' and o in sel and ('without', o, s, d) in rows]
    n = len(pairs)
    if not n:
        continue
    b = sum(1 for a, c in pairs if a > c)   # won only with #38
    c = sum(1 for a, c2 in pairs if a < c2)  # won only without #38
    d = (b - c) / n
    se = math.sqrt(max(0.0, (b + c) - (b - c) ** 2 / n)) / n
    print(f'  {group:22} {n:3} pairs: {100*d:+.1f} points (95% +-{100*1.96*se:.1f}), won only with #38 {b}, '
          f'only without {c}, McNemar p={mcnemar(b, c):.3f}')
