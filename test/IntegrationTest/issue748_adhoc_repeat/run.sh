#!/usr/bin/env bash
# Zapytanie ad hoc powtarza podwyrazenie dzialajacego zapytania (#748).
#
# Do 0.1.18 bylo odrzucane jako "denotes two different programs", gdy optymalizacja przepisala wczesniej program
# strumienia posredniego. Test porownuje rekordy `q` z rekordami `y` i sprawdza, ze `y` niczego nie zgubilo.
set -e
. "$(dirname "$0")/../serverlib.sh"

scenario=$1
# Kazda wartosc wystepuje raz, wiec z rekordu widac, z ktorego wiersza i z ktorej kolumny pochodzi.
seq 1 2000 | awk '{ print $1, 100000 + $1 }' > src.txt
seq 1 2000 | awk '{ print 200000 + $1, 300000 + $1 }' > src2.txt
seq 1 2000 | awk '{ print 400000 + $1 }' > aux.txt
root=$PWD
sources="DECLARE v INTEGER, w INTEGER STREAM src, 1/20 TEXTFILE '../src.txt'
DECLARE x INTEGER, z INTEGER STREAM src2, 1/20 TEXTFILE '../src2.txt'
DECLARE u INTEGER STREAM aux, 1/20 TEXTFILE '../aux.txt'"
copy="SELECT * STREAM m FROM src>1"
double="SELECT * STREAM y FROM ((src>1)>1)+aux"

fail() { echo "FAIL: $scenario: $*"; exit 1; }

# start <zapytania planu> [dyrektywa] - kazdy serwer pracuje w nowym katalogu, bez plikow poprzedniego.
start() {
  rm -rf "$root/run"
  mkdir "$root/run"
  cd "$root/run"
  printf '%s\n%s\n%s\n' "${2:-}" "$sources" "$1" > plan.rql
  server_start plan.rql -k -r
  xqry -s y -m 3 > /dev/null
}

substrates() { xqry -d | grep -oE 'STREAM_[A-Za-z0-9_]+' | sort; }

# accepted <zapytanie> - przyjete, a zbior strumieni posrednich zostaje ten sam.
accepted() {
  local answer
  substrates > before.txt
  answer=$(xqry -a "$1" 2>&1) || fail "'$1' odrzucone: $answer"
  substrates > after.txt
  [ -s before.txt ] || fail "plan nie ma strumieni posrednich"
  cmp -s before.txt after.txt || fail "'$1' zmienilo strumienie posrednie: $(paste -s -d ' ' after.txt)"
}

# refused <zapytanie> <fragment odmowy>
refused() {
  local answer rc=0
  answer=$(xqry -a "$1" 2>&1) || rc=$?
  [ "$rc" -ne 0 ] || fail "'$1' przyjete, a mialo byc odrzucone"
  case "$answer" in
    *"$2"*) ;;
    *) fail "'$1': oczekiwano odmowy '$2', jest (kod $rc): $answer" ;;
  esac
}

# stop <strumien> - strumien przybywa, a serwer konczy sie kodem 0.
stop() {
  xqry -s "$1" -m 15 > /dev/null || fail "strumien $1 nie przybywa"
  xqry -k > /dev/null
  server_wait_exit
}

# records <strumien> <liczba kolumn> - jeden rekord w wierszu.
records() {
  od -An -v -td4 "$1" | tr -s ' ' '\n' | grep -v '^$' |
    awk -v n="$2" '{ printf "%s%s", $1, (NR % n == 0) ? "\n" : " " }'
}

# steady <strumien> <liczba kolumn> <pierwszy rekord> <okres> - strumien ma komplet rekordow od poczatku: kazda z dwoch
# pierwszych kolumn rosnie o 1 co <okres> rekordow.
steady() {
  records "$1" "$2" > "$1.records"
  [ "$(head -n 1 "$1.records")" = "$3" ] || fail "$1 zaczyna sie od '$(head -n 1 "$1.records")', a nie od '$3'"
  awk -v period="$4" '
    NR > period && ($1 != first[NR % period] + 1 || $2 != second[NR % period] + 1) { bad = 1 }
    { first[NR % period] = $1; second[NR % period] = $2 }
    END { exit (bad || NR < 15) ? 1 : 0 }' "$1.records" && return 0
  cat "$1.records"
  fail "$1 gubi albo zmienia rekordy"
}

# follows <strumien> <liczba kolumn> <ile kolumn porownac> - rekordy strumienia to ciagly fragment rekordow `y`.
follows() {
  records "$1" "$2" > "$1.records"
  awk -v n="$3" '
    { key = $1; for (c = 2; c <= n; c++) key = key " " $c }
    NR == FNR { expected[NR] = key; if (!(key in at)) at[key] = NR; last = NR; next }
    FNR == 1 { if (!(key in at)) { print "brak w y: " key; exit 1 } from = at[key] - 1 }
    from + FNR > last { exit 0 }
    expected[from + FNR] != key { print "rekord " FNR ": " key ", w y: " expected[from + FNR]; exit 1 }
    { same = FNR }
    END { if (same < 10) exit 1 }' y.records "$1.records" && return 0
  cat "$1.records"
  fail "$1 ma inne wartosci niz y"
}

case "$scenario" in
  copy)
    # Kolejnosc `m` i `y` w planie nie ma znaczenia.
    for plan in "$copy"$'\n'"$double" "$double"$'\n'"$copy"; do
      start "$plan"
      accepted "SELECT * STREAM q FROM ((src>1)>1)+aux"
      accepted "SELECT * STREAM wide FROM ((src>1)>1)+src2"
      accepted "SELECT src[0], w STREAM named FROM ((src>1)>1)+aux"
      stop named
      steady y 3 "1 100001 400003" 1
      follows q 3 3
      follows wide 4 2
      follows named 2 2
    done
    ;;
  interleave)
    start "SELECT * STREAM y FROM ((src>1)#(src2>1))+aux"
    accepted "SELECT * STREAM q FROM ((src>1)#(src2>1))+aux"
    stop q
    steady y 3 "200001 300001 400002" 2
    follows q 3 3
    ;;
  refused)
    start "$copy"$'\n'"$double" "SUBSTRAT 'memory'"
    refused "SELECT * STREAM q FROM (((src>1)>1)>5)+aux" \
      "intermediate stream 'STREAM_TIMEMOVE_1_STREAM_TIMEMOVE_1_src' keeps only 1 record(s) in memory, but the query needs 6"
    refused "SELECT m[0] STREAM q FROM ((src>1)>1)+aux" "refers to 'm', which is not in its FROM clause"
    accepted "SELECT * STREAM q FROM ((src>1)>1)+aux"
    stop q
    steady y 3 "1 100001 400003" 1
    follows q 3 3

    # `A_B+C` i `A+B_C` daja te sama nazwe strumienia posredniego. Kopia `m` zwalnia ja w dzialajacym planie.
    pairs=""
    for name in A_B C A B_C; do
      pairs="${pairs}DECLARE a INTEGER STREAM $name, 1/20 TEXTFILE '../aux.txt'"$'\n'
    done
    start "${pairs}SELECT * STREAM m FROM A_B+C
SELECT * STREAM y FROM ((A_B+C)>1)+src"
    refused "SELECT * STREAM q FROM ((A+B_C)>1)+src" "denotes two different programs"
    accepted "SELECT * STREAM q FROM ((A_B+C)>1)+src"
    stop q
    steady y 4 "400001 400001 2 100002" 1
    follows q 4 4
    ;;
  *)
    fail "nieznany scenariusz"
    ;;
esac

echo OK
