#!/usr/bin/env bash
# Zapytanie ad hoc a pierscien dzialajacego strumienia w pamieci (#746).
#
# Pierscien dostaje rozmiar przy tworzeniu strumienia. Do 0.1.18 dolaczenie `m>5` do `m` o jednym rekordzie
# konczylo sie kodem 0, a chwile pozniej serwer ginal kodem 5 na odczycie rekordu, ktorego pierscien nie mial.
# Test pilnuje obu stron: odmowy (serwer liczy dalej, nazwa pozostaje wolna) i przyjecia tego, co sie miesci -
# bez tej drugiej zielona bylaby takze naprawa "odmawiaj zawsze".
set -e
. "$(dirname "$0")/../serverlib.sh"

scenario=$1
seq 1 2000 > rows.txt
sources="DECLARE v INTEGER STREAM src, 1/20 TEXTFILE 'rows.txt'
DECLARE x INTEGER STREAM src2, 1/20 TEXTFILE 'rows.txt'
DECLARE z INTEGER STREAM src3, 1/7 TEXTFILE 'rows.txt'"

fail() { echo "FAIL: $scenario: $*"; exit 1; }

# start <zapytania planu> [dyrektywa]
start() {
  printf '%s\n%s\n%s\n' "${2:-}" "$sources" "$1" > plan.rql
  server_start plan.rql -k -r
}

# refused <FROM> <oczekiwany poczatek odmowy> - odmowa z powodem, bez sladu po `q` w planie i na magistrali.
refused() {
  local answer rc=0
  answer=$(xqry -a "SELECT * STREAM q FROM $1" 2>&1) || rc=$?
  [ "$rc" -ne 0 ] || fail "'$1' przyjete, a mialo byc odrzucone"
  case "$answer" in
    *"Rejected: $2"*) ;;
    *) fail "'$1': oczekiwano odmowy '$2', jest (kod $rc): $answer" ;;
  esac
  xqry -d > dir.txt
  bus_own > bus.txt
  if grep -qw q dir.txt || grep -qE '\|[[:space:]]+q$' bus.txt; then
    cat dir.txt bus.txt
    fail "odrzucone '$1' zostawilo 'q' w planie albo na magistrali"
  fi
}

# accepted <nazwa> <FROM>
accepted() {
  local answer
  answer=$(xqry -a "SELECT * STREAM $1 FROM $2" 2>&1) || fail "'$2' odrzucone: $answer"
}

# grows <strumien> - klient dostaje nowe rekordy, czyli serwer liczy.
grows() { xqry -s "$1" -m 5 > /dev/null || fail "strumien $1 nie przybywa"; }

# steps <strumien> <krok> - kolejne rekordy pliku rosna o <krok>.
steps() {
  od -An -v -td4 "$1" | tr -s ' ' '\n' | grep -v '^$' > "$1.values"
  awk -v step="$2" 'NR > 1 && $1 != previous + step { bad = 1 } { previous = $1 } END { exit (bad || NR < 4) ? 1 : 0 }' \
    "$1.values" && return 0
  paste -s -d ' ' "$1.values"
  fail "$1 nie jest ciagiem o kroku $2"
}

stop() {
  xqry -k > /dev/null
  server_wait_exit
}

case "$scenario" in
  stream)
    start "SELECT * STREAM m FROM src VOLATILE
SELECT * STREAM y FROM src"
    kept="stream 'm' keeps only 1 record(s) in memory, but the query needs"
    refused "m>1" "$kept 2"
    refused "m>5" "$kept 6"
    refused "m-1/10" "$kept 2"
    refused "m-1/2" "$kept 10"
    refused "m@(1,2)" "$kept"
    refused "m+src3" "$kept"
    refused "m#src3" "$kept"
    refused "(m>5)+src2" "$kept 6"
    grows m
    # Nazwa z odmowy jest wolna, a zapytania o biezacy rekord mieszcza sie w pierscieniu.
    accepted q "m"
    accepted total "m+src2"
    grows q
    grows total
    stop
    steps q 1
    steps y 1
    ;;
  substrate)
    start "SELECT * STREAM y FROM (src>1)+src2" "SUBSTRAT 'memory'"
    refused "((src>1)>5)+src2" "intermediate stream 'STREAM_TIMEMOVE_1_src' keeps only 1 record(s) in memory, but the query needs 6"
    grows y
    accepted q "(src>1)+src2"
    grows q
    stop
    ;;
  enough)
    start "SELECT * STREAM m FROM src RETENTION 8 STORAGE MEMORY
SELECT * STREAM d FROM src"
    accepted shifted "m>5"
    accepted slower "m-1/5"
    accepted edge "m>7"
    accepted disk "d>20"
    refused "m>8" "stream 'm' keeps only 8 record(s) in memory, but the query needs 9"
    grows edge
    grows slower
    grows disk
    stop
    steps shifted 1
    steps edge 1
    steps slower 4
    steps disk 1
    ;;
  *)
    fail "nieznany scenariusz"
    ;;
esac

echo OK
