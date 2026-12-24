#!/bin/bash
# `xqry -f` ma dawac poprawny line protocol (#707).
#
# Do 0.1.16 napisy szly bez cudzyslowow, NaN i nieskonczonosc jako `-nan` i `-inf`, a RATIONAL jako `n/d`,
# np. `mixed mixed_0=x,y,mixed_1=2,mixed_2=1`. Baza odrzuca taki wiersz albo czyta go inaczej.
#
# data.txt ma 4 wiersze i wraca do poczatku, wiec 4 kolejne rekordy to zawsze pelny zestaw. Klient dolacza
# w dowolnej chwili, dlatego porownanie idzie po posortowaniu.
set -e
. "$(dirname "$0")/../serverlib.sh"
rm -rf temp && mkdir -p temp

server_start query.rql -k -r

for stream in mixed quoted infinite nanonly mean; do
  xqry -s "$stream" -m 4 -f >"$stream.raw"
  # Kazdy wiersz konczy sie znacznikiem czasu w nanosekundach; zostaje sama tresc.
  if grep -vqE ' [0-9]{19}$' "$stream.raw"; then
    echo "$stream: wiersz bez znacznika czasu"
    cat "$stream.raw"
    exit 1
  fi
  sed -E 's/ [0-9]{19}$//' "$stream.raw" | LC_ALL=C sort >"$stream.txt"
  bash ../compare.sh "$stream.pattern" "$stream.txt"
done

xqry -k
server_wait_exit
