#!/bin/bash
# Pliki instrukcji warunku A, B albo C (PREREGISTRATION.md, *Warunki*) do
# pustego katalogu; nakladane na migawke z make-snapshot.sh.
#
# Uzycie: scripts/agent-eval/overlay.sh <A|B|C> <katalog>
#         scripts/agent-eval/overlay.sh --check   # roznice miedzy warunkami = tylko pliki instrukcji
set -euo pipefail

BASE=a0edac33
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
root=$(cd "$here/../.." && pwd -P)

overlay() {
  local cond=$1 out=$2
  mkdir -p "$out"
  case $cond in
    A) git -C "$root" archive "$BASE" CLAUDE.md AGENTS.md test/CLAUDE.md src/retractor/lib/CLAUDE.md \
         .claude/skills .claude/agents | tar -x -C "$out" ;;
    B) git -C "$root" archive "$BASE" test/CLAUDE.md src/retractor/lib/CLAUDE.md .claude/skills/macos-build |
         tar -x -C "$out"
       git -C "$root" show "$BASE:scripts/agent-eval/conditions/B.CLAUDE.md" > "$out/CLAUDE.md" ;;
    C) git -C "$root" show "$BASE:scripts/agent-eval/conditions/C.CLAUDE.md" > "$out/CLAUDE.md" ;;
    *) echo "overlay: warunek A, B albo C" >&2; exit 2 ;;
  esac
}

sums() { (cd "$1" && find . \( -type f -o -type l \) -print0 | sort -z | xargs -0 sha1sum); }

if [[ ${1:-} == --check ]]; then
  t=$(mktemp -d)
  trap 'rm -rf "$t"' EXIT
  "$here/make-snapshot.sh" "$t/snap" > /dev/null
  for c in A B C; do
    cp -a "$t/snap" "$t/$c"
    overlay "$c" "$t/$c"
  done
  bad=0
  for p in A:B B:C A:C; do
    echo "== ${p%:*} vs ${p#*:}"
    names=$({ diff <(sums "$t/${p%:*}") <(sums "$t/${p#*:}") || true; } | sed -n 's|^[<>] [0-9a-f]*  \./||p' | sort -u)
    echo "$names"
    if grep -vqE '(^|/)CLAUDE\.md$|^AGENTS\.md$|^\.claude/(skills|agents)/' <<<"$names"; then bad=1; fi
  done
  ((bad == 0)) && echo "overlay: roznice wylacznie w plikach instrukcji" || { echo "overlay: roznica poza plikami instrukcji" >&2; exit 1; }
  exit 0
fi

overlay "${1:?warunek}" "${2:?katalog}"
