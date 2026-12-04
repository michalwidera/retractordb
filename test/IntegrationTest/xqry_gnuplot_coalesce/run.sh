#!/bin/bash
# covers: qry.qry.18~1
# xqry w trybie gnuplot (-p) przy odbiorcy wolniejszym od strumienia (#659).
#
# Do 2026-12-04 xqry wysylal pelny kadr na KAZDY wiersz. Cel `ninja ecg-qrs` (360 Hz, okno
# 1440 x 3) wymagal 360 kadrow/s, a gnuplot przyjmowal ~47: kolejka odpowiedzi zapelniala sie,
# serwer odcinal klienta, ten przez minute rysowal zalegle dane, a potem `xplot.sh` zamykal
# silnik. Teraz kadr idzie raz po kazdym oproznieniu kolejki lokalnej, wiec wiersze zalegle
# w czasie rysowania wchodza do okna razem.
#
# Scenariusz: strumien 1 kHz, `xqry -p -m 3000` do odbiorcy, ktory przyjmuje ~50 kadrow/s.
# Kadr na wiersz to 3000 kadrow, czyli ~60 s samego odbioru - limit 30 s konczy taki przebieg
# kodem 124. Z laczeniem kadrow klient konczy sie po kilku sekundach, a kadrow jest wyraznie
# mniej niz wierszy. Ostatni kadr musi niesc pelne okno, czyli zaden wiersz nie przepadl
# przed koncem.
set -e
. "$(dirname "$0")/../serverlib.sh"
rm -rf temp && mkdir -p temp
rm -f frames.txt

server_start query.rql -r

window=200
limit=3000
# Kod xqry z PIPESTATUS, wiec bez `|| true`: po nim tablica opisywalaby juz samo `true`.
set +e
run_timeout 30 xqry -s out -m "$limit" -p "$window,0,60" </dev/null | python3 slow_reader.py frames.txt
status=${PIPESTATUS[0]}
set -e

frames=$(grep -c '^plot' frames.txt || true)
echo "xqry: kod $status, kadrow $frames przy $limit wierszach"
if [ "$status" -ne 0 ]; then
  echo "FAIL: xqry zakonczyl sie kodem $status (124 = nie zmiescil sie w 30 s, czyli kadr na kazdy wiersz)"
  exit 1
fi
if [ "$frames" -lt 1 ] || [ "$frames" -ge "$limit" ]; then
  echo "FAIL: $frames kadrow - oczekiwano co najmniej 1 i mniej niz $limit"
  exit 1
fi

# Punkty ostatniego kadru: wiersze miedzy ostatnim `plot` a pierwszym `e` za nim.
points=$(tr -d '\r' <frames.txt | awk '/^plot/ { n = 0; inblock = 1; next } inblock && $0 == "e" { inblock = 0; last = n; next } inblock { n++ } END { print last + 0 }')
if [ "$points" -ne "$window" ]; then
  echo "FAIL: ostatni kadr ma $points punktow zamiast $window"
  exit 1
fi

xqry -k
server_wait_exit
