#!/usr/bin/env bash
# Floor ablacji bez interakcji (#665, B4): pelny ctest na buildzie z wszystkimi RDB_OPT_* i sonda OFF.
# Przelaczniki RDB_OPT_* nie moga zmieniac tego, co silnik liczy - tylko jak szybko; floor to pilnuje.
#
#   scripts/ablation-floor.sh [argumenty ctest...]     np. -R it_provenance_guard, -j 8
#
# Kroki: (1) wybor katalogu w build/Release-Ablation/, ktorego CMakeCache.txt ma kazde RDB_OPT_* i
# RDB_BENCH_PROBE rowne OFF, a CMAKE_HOME_DIRECTORY wskazuje to repozytorium; (2) przebudowa i ponowne
# sprawdzenie cache (rekonfiguracja dopisuje nowa opcje z wartoscia domyslna); (3) PATH z katalogami
# programow tego buildu na przedzie i sprawdzenie, ze xretractor, xtrdb, xqry rozwiazuja sie do nich;
# (4) xretractor --build-info bez zadnego ON; (5) ctest w $A/test.
# Krok (3) jest sednem: testy integracyjne wolaja programy po nazwie, a CTestTestfile kazdego katalogu
# tylko DOPISUJE katalog instalacji do PATH - bez prefiksu biegly na Debugu z ~/.local/bin (#328,
# 2026-10-04: zielone 348/348 bez ani jednego testu integracyjnego na silniku all-off). Nigdy nie
# `ninja install` z tego katalogu: nadpisaloby ~/.local/bin buildem Release.
# Brak katalogu all-off: utworzyc go `scripts/buildrdb.sh release-ablation` (menu interaktywne - czlowiek).
# Kody wyjscia: kod ctest; 2 - brak/niejednoznaczny katalog albo nieudana kontrola przed testami.
set -euo pipefail

root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)

all_off() { # katalog z CMakeCache.txt: wszystkie RDB_OPT_* i RDB_BENCH_PROBE OFF, zrodla z tego repozytorium
  local c="$1/CMakeCache.txt"
  [[ -f $c ]] || return 1
  grep -qx "CMAKE_HOME_DIRECTORY:INTERNAL=$root" "$c" || return 1
  grep -qE '^RDB_OPT_[A-Z_]+:BOOL=' "$c" || return 1
  ! grep -E '^(RDB_OPT_[A-Z_]+|RDB_BENCH_PROBE):BOOL=' "$c" | grep -qvE ':BOOL=OFF$'
}

dirs=()
for d in "$root"/build/Release-Ablation/*/; do
  d=${d%/}
  if all_off "$d"; then dirs+=("$d"); fi
done
if ((${#dirs[@]} != 1)); then
  echo "ablation-floor: oczekiwany dokladnie jeden katalog all-off w build/Release-Ablation/, jest ${#dirs[@]}:" >&2
  # Pusta tablica rozwija sie przez ${tab[@]+"${tab[@]}"}: bash 3.2 (macOS) pod set -u konczyl tu
  # bledem `dirs[@]: unbound variable`, z kodem 1 zamiast 2 i bez podpowiedzi z nastepnego wiersza.
  printf '  %s\n' ${dirs[@]+"${dirs[@]}"} >&2
  ((${#dirs[@]})) || echo "  utworz go: scripts/buildrdb.sh release-ablation (interaktywny - zrobi to czlowiek)" >&2
  exit 2
fi
A=${dirs[0]}
echo "ablation-floor: katalog $A"

cmake --build "$A"
if ! all_off "$A"; then
  echo "ablation-floor: po przebudowie cache ma przelacznik inny niz OFF (nowa opcja?):" >&2
  grep -E '^(RDB_OPT_[A-Z_]+|RDB_BENCH_PROBE):BOOL=' "$A/CMakeCache.txt" | grep -vE ':BOOL=OFF$' >&2
  exit 2
fi

export PATH="$A/src/retractor:$A/src/rdb:$A/src/qry:$PATH"
for p in xretractor xtrdb xqry; do
  r=$(command -v "$p" || true)
  echo "ablation-floor: $p -> ${r:-(brak)}"
  if [[ $r != "$A"/src/* ]]; then
    echo "ablation-floor: $p nie rozwiazuje sie do $A/src/ - test bieglby na innej binarce" >&2
    exit 2
  fi
done

info=$(xretractor --build-info | grep -E '^(RDB_OPT_[A-Z_]+|RDB_BENCH_PROBE)=' || true)
if [[ -z $info ]] || grep -qv '=OFF$' <<<"$info"; then
  echo "ablation-floor: xretractor --build-info nie potwierdza all-off:" >&2
  echo "${info:-(brak linii RDB_OPT_*)}" >&2
  exit 2
fi

ctest --test-dir "$A/test" -j 4 --output-on-failure "$@"
