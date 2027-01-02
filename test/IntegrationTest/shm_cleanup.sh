#!/bin/bash
# Sprzatanie segmentow magistrali nalezacych do puli przestrzeni nazw testow integracyjnych.
#
# Segmentu magistrali z zalozenia nie kasuje nikt (bus.hpp): skasowanie go w chwili, gdy inna
# instancja trzyma odwzorowanie, zerwaloby jej magistrale. Dla przestrzeni PULI ta ostroznosc
# nie ma zastosowania, bo po przebiegu suity nie zyje juz zadna instancja, ktora ich uzywala,
# a kazdy segment zajmuje okolo 2,1 MiB REALNIE (jest zerowany przy tworzeniu, wiec strony sa
# przydzielone). Szesnascie przestrzeni to okolo 33 MiB, ktore po suicie zostawaly na stale --
# w kontenerze CI z domyslnym /dev/shm 64 MiB to polowa calego zasobu.
#
# Uruchamiany jako test CTest z FIXTURES_CLEANUP, czyli PO wszystkich testach, ktore
# przestrzeni uzywaja. Kasuje wylacznie nazwy z puli TEGO drzewa budowy (it00_<skrot>..) i
# dowolna wersje ukladu w nazwie segmentu, zeby bump kSegmentName nie zostawial poprzedniej
# wersji. Inne drzewo moze byc wlasnie testowane, wiec jego segmentow nie rusza (#746).
#
# Uzycie: shm_cleanup.sh <rozmiar puli> <skrot drzewa>, oba z test/IntegrationTest/CMakeLists.txt.
set -e
. "$(dirname "$0")/portable.sh"

pool=${1:?rozmiar puli}
tree=${2:?skrot drzewa budowy}
index=0
while [ "$index" -lt "$pool" ]; do
  suffix=$(printf 'it%02d_%s' "$index" "$tree")
  shm_remove "^xrdbbus_v[0-9]+_${suffix}\$" || true
  index=$((index + 1))
done

# shm_list konczy sie kodem 2, gdy katalogu obiektow IPC nie da sie ustalic. Kontrola
# jest wtedy jawnie POMINIETA - cicho zdana bramka higieny bylaby gorsza niz jej brak.
shm_status=0
leftovers=$(shm_list "^xrdbbus_v[0-9]+_it[0-9]{2}_${tree}\$") || shm_status=$?
if [ "$shm_status" -ne 0 ]; then
  echo "POMINIETO: higiena IPC niesprawdzalna na tej platformie"
elif [ -n "$leftovers" ]; then
  echo "shm_cleanup: segmenty puli przetrwaly kasowanie:"
  echo "$leftovers"
  exit 1
fi
