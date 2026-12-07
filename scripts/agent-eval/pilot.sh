#!/bin/bash
# Przebiegi zadania (#665): 9 przebiegow (A, B, C x 3) w kolejnosci losowej, zapisanej przed
# startem w <WORK>/order.txt (ziarno T1 20261207, T2 20261208). Trzy tory po 4 rdzenie; tor i
# bierze pozycje i, i+3, i+6 kolejnosci, po kolei. Sedziego (judge.sh) uruchamia sie osobno.
#   T1: po kazdym przebiegu jego punktacja automatyczna i audyt na tym samym torze.
#   T2: tory robia tylko przebieg i audyt; punktacja dopiero po wszystkich przebiegach, po jednym
#       kontenerze naraz na torze 0 - testy T2 zaleza od tempa, a pelny ctest przy trzech torach
#       naraz migal w T1 (rejestracja T2).
#
# Uzycie: [TASK=T1|T2] scripts/agent-eval/pilot.sh
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
root=$(cd "$here/../.." && pwd -P)
. "$here/task.sh"
export TASK
order=$WORK/order.txt
seed=20261207
[[ $TASK == T1 ]] || seed=20261208

mkdir -p "$WORK"
if [[ ! -f $order ]]; then
  python3 -c 'import random,sys; r=[c+str(i) for c in "ABC" for i in (1,2,3)]; random.Random(int(sys.argv[1])).shuffle(r); print("\n".join(r))' "$seed" > "$order"
fi
mapfile -t runs < "$order"
echo "kolejnosc: ${runs[*]}"

score() {
  "$here/score.sh" "$WORK/runs/$1" "$2" > "$WORK/score-$1.log" 2>&1 || echo "[$2] $1 score.sh rc=$?"
}

lane() {
  local l=$1 i r
  for ((i = l; i < ${#runs[@]}; i += 3)); do
    r=${runs[i]}
    [[ -e $WORK/runs/$r/meta.txt ]] && { echo "[$l] $r juz jest, pomijam"; continue; }
    echo "[$l] $(date +%H:%M) start $r"
    "$here/run.sh" "${r:0:1}" "${r:1}" "$l" > "$WORK/runs-$r.log" 2>&1 || echo "[$l] $r run.sh rc=$?"
    [[ $TASK != T1 ]] || score "$r" "$l"
    "$here/audit.py" "$WORK/runs/$r" > "$WORK/audit-$r.log" 2>&1 || echo "[$l] $r audit.py rc=$?"
    echo "[$l] $(date +%H:%M) koniec $r"
  done
}

lane 0 & lane 1 & lane 2 &
wait

if [[ $TASK != T1 ]]; then
  for r in "${runs[@]}"; do
    [[ -e $WORK/runs/$r/score.json ]] && { echo "$r ma juz score.json, pomijam"; continue; }
    echo "$(date +%H:%M) punktacja $r"
    score "$r" 0
  done
fi
