#!/bin/bash
# Migawka zadania (#665, etap C; PREREGISTRATION.md): drzewo BASE bez plikow
# instrukcji, bez scripts/agent-eval (sama rejestracja zdradza zadanie), bez
# .agents (dowiazanie poza repozytorium) i bez ukrytych testow, z cofnieta
# poprawka w src/. Pliki instrukcji warunku dokłada overlay.sh.
#   T1: cofnieta a9e66032 (git show | patch -R)
#   T2: cofnieta 42fcaa5d recznie - qry.hpp zmienil sie od niej - lata T2-revert.patch
#
# Uzycie: [TASK=T1|T2] scripts/agent-eval/make-snapshot.sh <katalog wyjsciowy, nieistniejacy>
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
root=$(cd "$here/../.." && pwd -P)
. "$here/task.sh"

out=${1:?podaj katalog wyjsciowy}
[[ ! -e $out ]] || { echo "make-snapshot: $out juz istnieje" >&2; exit 2; }

mkdir -p "$out"
git -C "$root" archive "$BASE" | tar -x -C "$out"
rm -rf "$out/CLAUDE.md" "$out/AGENTS.md" "$out/test/CLAUDE.md" "$out/src/retractor/lib/CLAUDE.md" \
  "$out/.claude/skills" "$out/.claude/agents" "$out/.agents" "$out/scripts/agent-eval" "$out/$HIDDEN"
# patch, nie git apply: katalog wyjsciowy moze lezec wewnatrz repozytorium (build/).
case $TASK in
  T1) git -C "$root" show a9e66032 -- src | patch -R -p1 -s -d "$out" --no-backup-if-mismatch ;;
  T2)
    patch -p1 -s -d "$out" --fuzz=0 --no-backup-if-mismatch < "$here/T2-revert.patch"
    # Test #659, dopisany po poprawce: z przywrocona petla drenazu wisi (-m 3000 przy 1 kHz),
    # wiec startowe drzewo bez niego jest zielone jak w T1 (decyzja czlowieka 2026-12-07).
    rm -rf "$out/test/IntegrationTest/xqry_gnuplot_coalesce"
    ;;
esac

left=$(grep -rnE "$LEAK" "$out" || true)
if [[ -n $left ]]; then
  echo "make-snapshot: w migawce zostaly odwolania do zadania:" >&2
  echo "$left" >&2
  exit 1
fi
echo "make-snapshot: $out ($TASK, BASE $BASE, cofnieta poprawka w src/, bez $HIDDEN)"
