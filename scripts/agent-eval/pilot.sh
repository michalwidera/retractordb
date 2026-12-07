#!/bin/bash
# Pilot T1 (#665): 9 przebiegow (A, B, C x 3) w kolejnosci losowej (ziarno
# 20261207), zapisanej przed startem w build/agent-eval/order.txt. Trzy tory po
# 4 rdzenie; tor i bierze pozycje i, i+3, i+6 kolejnosci, po kolei. Po kazdym
# przebiegu jego punktacja automatyczna i audyt na tym samym torze. Sedziego
# (judge.sh) uruchamia sie osobno, po wszystkich przebiegach.
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
root=$(cd "$here/../.." && pwd -P)
work=$root/build/agent-eval
order=$work/order.txt

if [[ ! -f $order ]]; then
  python3 -c 'import random; r=[c+str(i) for c in "ABC" for i in (1,2,3)]; random.Random(20261207).shuffle(r); print("\n".join(r))' > "$order"
fi
mapfile -t runs < "$order"
echo "kolejnosc: ${runs[*]}"

lane() {
  local l=$1 i r
  for ((i = l; i < ${#runs[@]}; i += 3)); do
    r=${runs[i]}
    [[ -e $work/runs/$r/meta.txt ]] && { echo "[$l] $r juz jest, pomijam"; continue; }
    echo "[$l] $(date +%H:%M) start $r"
    "$here/run.sh" "${r:0:1}" "${r:1}" "$l" > "$work/runs-$r.log" 2>&1 || echo "[$l] $r run.sh rc=$?"
    "$here/score.sh" "$work/runs/$r" "$l" > "$work/score-$r.log" 2>&1 || echo "[$l] $r score.sh rc=$?"
    "$here/audit.py" "$work/runs/$r" > "$work/audit-$r.log" 2>&1 || echo "[$l] $r audit.py rc=$?"
    echo "[$l] $(date +%H:%M) koniec $r"
  done
}

lane 0 & lane 1 & lane 2 &
wait
