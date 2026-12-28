#!/usr/bin/env bash
# prepare.sh: build of develop without #38 (uncommitted revert in its own worktree), clean data dir, configs
set -euo pipefail
REPO=${REPO:-$HOME/Documents/HMM3/vcmi}
BUILD=${BUILD:-$HOME/Documents/HMM3/build}        # your develop build (14edb1f79) with ENABLE_TEST=ON
DUELS=${DUELS:-$HOME/Documents/HMM3/duels}
PR38_MERGE=329af9426563bde85f2151c1f8c95a2a07a0aabd
mkdir -p "$DUELS/configs"
[ -x "$BUILD/bin/vcmitest" ] || { echo "no $BUILD/bin/vcmitest"; exit 1; }
head=$(git -C "$REPO" rev-parse HEAD); echo "repo HEAD $(git -C "$REPO" log -1 --format='%h %s')"
git -C "$REPO" merge-base --is-ancestor "$PR38_MERGE" "$head" || { echo "HEAD has no #38"; exit 1; }

# develop without #38: detached worktree, revert applied without a commit
src=$DUELS/src-no38
[ -e "$src" ] || git -C "$REPO" worktree add --detach "$src" "$head"
git -C "$src" reset -q --hard "$head"
git -C "$src" revert -n -m 1 "$PR38_MERGE"
git -C "$src" submodule update --init --depth 1 test/googletest
launcher=""; command -v ccache >/dev/null && launcher="-DCMAKE_CXX_COMPILER_LAUNCHER=ccache -DCMAKE_C_COMPILER_LAUNCHER=ccache"
cmake -G Ninja -S "$src" -B "$DUELS/build-no38" -DCMAKE_BUILD_TYPE=Release $launcher \
	-DENABLE_CLIENT=OFF -DENABLE_LAUNCHER=OFF -DENABLE_EDITOR=OFF -DENABLE_LOBBY=OFF -DENABLE_VIDEO=OFF \
	-DENABLE_TRANSLATIONS=OFF -DENABLE_DISCORD=OFF -DENABLE_MMAI=OFF -DENABLE_NULLKILLER2_AI=OFF \
	-DENABLE_MCTS_AI=ON -DENABLE_TEST=ON
ninja -C "$DUELS/build-no38" vcmitest

# clean data dir: links to your Heroes III Data files, no mods, no game settings
lod=${H3BITMAP:-$(find "$HOME/.local/share/vcmi" -maxdepth 2 -iname 'h3bitmap.lod' 2>/dev/null | head -1)}
[ -f "$lod" ] || { echo "H3bitmap.lod not found; run with H3BITMAP=/path/to/H3bitmap.lod"; exit 1; }
rm -rf "$DUELS/xdg"; mkdir -p "$DUELS/xdg/data/vcmi/Data" "$DUELS/xdg/config" "$DUELS/xdg/cache"
for f in "$(dirname "$lod")"/*; do ln -s "$f" "$DUELS/xdg/data/vcmi/Data/$(basename "$f")"; done
echo "data from $(dirname "$lod")"

B=$BUILD/bin; N=$DUELS/build-no38/bin
printf '%s\n' "with38|$B|1000|1.4|3" "no38|$N|1000|1.4|3" > "$DUELS/configs/pr38.conf"
printf '%s\n' "C0.1|$B|1000|0.1|3" "C0.2|$B|1000|0.2|3" "C0.3|$B|1000|0.3|3" "C0.5|$B|1000|0.5|3" "C1.0|$B|1000|1.0|3" "C1.4|$B|1000|1.4|3" > "$DUELS/configs/c.conf"
printf '%s\n' "0.5s|$B|500|1.4|3" "1s|$B|1000|1.4|3" "3s|$B|3000|1.4|3" "5s|$B|5000|1.4|3" "10s|$B|10000|1.4|3" "10s_r6|$B|10000|1.4|6" > "$DUELS/configs/budget.conf"
echo prepared
