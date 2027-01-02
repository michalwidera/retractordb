#!/usr/bin/env bash
# Ostrzezenie #738 w dzialajacej usludze: odwolanie po nazwie, ktore wskazuje inne pole niz w 0.1.18.
#
# Kanaly ad hoc i `--reset` nie maja stderr operatora, wiec ostrzezenie idzie do dziennika. Zapytanie
# i regula ad hoc odwoluja sie do strumienia, ktory skompilowal sie wczesniej: dawna nazwa pola musi
# przetrwac w dzialajacym planie, bo kompilacja kopii planu juz jej nie odtworzy.
set -e
. "$(dirname "$0")/../serverlib.sh"

fail() {
  echo "FAIL: $1"
  cat "$2"
  exit 1
}

{
  echo "DECLARE v INTEGER, w INTEGER STREAM src, 1/10 TEXTFILE 'd.txt'"
  echo "DECLARE u INTEGER STREAM aux, 1/10 TEXTFILE 's.txt'"
  echo "SELECT * STREAM z FROM src"
  echo "SELECT * STREAM a FROM aux"
} > base.rql
{
  cat base.rql
  echo "SELECT src_1 STREAM after FROM z"
} > next.rql

log="${TMPDIR:-/tmp}/xretractor.log"
offset=0
[ -f "$log" ] && offset=$(wc -c < "$log")

server_start base.rql -k -r
xqry -a "SELECT src_1 STREAM y FROM z"
xqry -a "SELECT z[1] STREAM indexed FROM z"
xqry -a "RULE big ON z WHEN z.src_1 > 35 DO DUMP 0 TO 1"
xqry -s y -m 6 | tr -d '\r' > y.txt
xqry --reset next.rql
xqry -k
server_wait_exit

# Druga kolumna `src` to 20, 40, 60; pierwsza (odczyt z 0.1.18) - 10, 30, 50.
grep -Eq '^(20|40|60) ?$' y.txt || fail "zapytanie ad hoc nie oddalo drugiej kolumny" y.txt
grep -Eq '^(10|30|50) ?$' y.txt && fail "zapytanie ad hoc czyta pierwsza kolumne" y.txt

tail -c +$((offset + 1)) "$log" > warnings.log
for expected in \
  "AdHoc: stream 'y': 'src_1' reads z[1]; release 0.1.18 read z[0]" \
  "AdHoc: stream 'z', rule 'big': 'z.src_1' reads z[1]; release 0.1.18 read z[0]" \
  "Reset plan: stream 'after': 'src_1' reads z[1]; release 0.1.18 read z[0]"; do
  [ "$(grep -cF "$expected" warnings.log)" -eq 1 ] || fail "w dzienniku nie ma dokladnie raz: $expected" warnings.log
done
[ "$(grep -c "release 0.1.18" warnings.log)" -eq 3 ] || fail "ostrzezenia ponad oczekiwane trzy" warnings.log

echo OK
