#!/bin/bash
# covers: qry.qry.16~1
# `xqry -s -m N` na strumieniu 10 kHz ma sie zakonczyc zaraz po N elementach (#599).
#
# Do 2026-11-04 za petla renderowania stala petla drenazu, ktora zdejmowala z lokalnej kolejki
# producenta po jednym elemencie na milisekunde i konczyla sie dopiero na pustej kolejce. Przy
# serwerze emitujacym szybciej niz wiersz na milisekunde kolejka nie bywala pusta nigdy: klient
# wypisywal N poprawnych wierszy i wisial, az ubil go `timeout`.
#
# Straznik tempa emisji: rate_guard.sh.
set -e
. "$(dirname "$0")/../serverlib.sh"
. "$(dirname "$0")/rate_guard.sh"
rm -rf temp && mkdir -p temp

server_start query.rql -r

rate_guard

for n in 1 5; do
  status=0
  run_timeout 5 xqry -s out -m "$n" >out_$n.txt || status=$?
  if [ "$status" -ne 0 ]; then
    echo "xqry -s out -m $n: kod $status (124 = nie zakonczyl sie w 5 s), wierszy $(wc -l <out_$n.txt)"
    exit 1
  fi
  [ "$(wc -l <out_$n.txt)" -eq "$n" ] || {
    echo "xqry -s out -m $n: $(wc -l <out_$n.txt) wierszy zamiast $n"
    exit 1
  }
done

xqry -k
server_wait_exit
