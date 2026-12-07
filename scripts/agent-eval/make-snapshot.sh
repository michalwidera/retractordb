#!/bin/bash
# Migawka zadania T1 (#665, etap C; PREREGISTRATION.md): drzewo BASE bez plikow
# instrukcji, bez scripts/agent-eval (sama rejestracja zdradza zadanie), bez
# .agents (dowiazanie poza repozytorium) i bez ukrytych testow, z cofnieta
# poprawka a9e66032 w src/. Pliki instrukcji warunku dokłada overlay.sh.
#
# Uzycie: scripts/agent-eval/make-snapshot.sh <katalog wyjsciowy, nieistniejacy>
set -euo pipefail

BASE=a0edac33
FIX=a9e66032
HIDDEN=test/IntegrationTest/issue626_r1_var_guard

out=${1:?podaj katalog wyjsciowy}
[[ ! -e $out ]] || { echo "make-snapshot: $out juz istnieje" >&2; exit 2; }
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd -P)

mkdir -p "$out"
git -C "$root" archive "$BASE" | tar -x -C "$out"
rm -rf "$out/CLAUDE.md" "$out/AGENTS.md" "$out/test/CLAUDE.md" "$out/src/retractor/lib/CLAUDE.md" \
  "$out/.claude/skills" "$out/.claude/agents" "$out/.agents" "$out/scripts/agent-eval" "$out/$HIDDEN"
# patch, nie git apply: katalog wyjsciowy moze lezec wewnatrz repozytorium (build/).
git -C "$root" show "$FIX" -- src | patch -R -p1 -s -d "$out" --no-backup-if-mismatch

left=$(grep -rnE '#626|issue626|compiler\.compiler\.17' "$out" || true)
if [[ -n $left ]]; then
  echo "make-snapshot: w migawce zostaly odwolania do zadania:" >&2
  echo "$left" >&2
  exit 1
fi
echo "make-snapshot: $out (BASE $BASE, cofniete $FIX w src/, bez $HIDDEN)"
