#!/usr/bin/env bash
# Zapytanie dolaczone do dzialajacego serwera a deduplikacja substratow (#745).
#
# Dolaczenie kompiluje caly dzialajacy plan jeszcze raz. Do 0.1.18 deduplikacja laczyla przy tym jego wezly
# z wezlami nowego zapytania, choc nowy strumien nie ma historii, a pojemnosc dzialajacego jest juz ustalona.
#   history  nowe strumienie o FROM `src>1` zajmowaly miejsce substratu: `y` dostawalo rekordy NULL
#            i zamienione kolumny
#   ring     nowe zapytanie czytalo z `m` glebiej, niz siega jego pierscien: serwer konczyl sie kodem 5
#   slots    `y` obok kopii `m` siega przez podwyrazenie do `src`. Przy dolaczaniu jego odwolania sa juz
#            numerami slotow, wiec nic poza sama regula nie powstrzymuje zastapienia substratu przez `m`
#   shared   nowe zapytanie trafialo na wspolny wezel `p` i `r`, czyli czytalo iloczyny zamiast `src+src2`
set -e
. "$(dirname "$0")/../serverlib.sh"

scenario=$1
sources="DECLARE v INTEGER, w INTEGER STREAM src, 1/20 TEXTFILE 'rows.txt'
DECLARE x INTEGER, z INTEGER STREAM src2, 1/20 TEXTFILE 'rows.txt'
DECLARE u INTEGER STREAM aux, 1/20 TEXTFILE 'counter.txt'"
products="SELECT src[0]*src2[0], src[1]*src2[1], src[0]*src2[1], src[1]*src2[0] STREAM"

# Kazdy rekord zrodla jest inny, wiec z wartosci widac, ktory rekord i ktora kolumne przeczytano.
seq 1 400 | awk '{ print $1, 1000 + $1 }' > rows.txt
seq 1 400 > counter.txt

# follows <plik> <kolumny> <pierwszy rekord|any> <najmniej rekordow> - dwie pierwsze kolumny to kolejne wiersze rows.txt.
follows() {
  od -An -v -td4 "$1" | tr -s ' ' '\n' | grep -v '^$' > "$1.values"
  awk -v columns="$2" -v first="$3" -v least="$4" '
    { column = (NR - 1) % columns }
    column == 0 {
      if (rows == 0 && first != "any" && $1 != first) bad = 1
      if (rows > 0 && $1 != previous + 1) bad = 1
      previous = $1
      rows++
    }
    column == 1 && $1 != previous + 1000 { bad = 1 }
    END { exit (bad || rows < least) ? 1 : 0 }' "$1.values" && return 0
  echo "FAIL: $scenario: $1 nie jest ciagiem kolejnych rekordow src (najmniej $4):"
  paste -s -d ' ' "$1.values"
  return 1
}

# run <zapytania planu> <zapytania dolaczane...> - serwer z danym planem, dolaczenia po kolei, koniec serwera kodem 0.
run() {
  printf '%s\n%s\n' "$sources" "$1" > plan.rql
  shift
  server_start plan.rql -k -r
  xqry -s y -m 3 > /dev/null
  local statement answer
  for statement in "$@"; do
    answer=$(xqry -a "$statement" 2>&1) || answer="kod $?: $answer"
    [ -z "$answer" ] || { echo "FAIL: $scenario: dolaczenie '$statement': $answer"; exit 1; }
  done
  xqry -s y -m 20 > /dev/null
  xqry -k > /dev/null
  server_wait_exit
}

case "$scenario" in
  history)
    run "SELECT * STREAM y FROM (src>1)>5" \
      "SELECT * STREAM copy FROM src>1" \
      "SELECT src[1], src[0] STREAM swapped FROM src>1"
    follows y 2 1 15
    follows copy 2 any 10
    ;;
  ring)
    run "SELECT * STREAM m FROM src>1 VOLATILE
SELECT * STREAM y FROM src" \
      "SELECT * STREAM deep FROM (src>1)>5"
    follows y 2 1 15
    follows deep 2 any 5
    ;;
  slots)
    run "SELECT * STREAM m FROM src>1 VOLATILE
SELECT src[0], src[1] STREAM y FROM (src>1)>5" \
      "SELECT * STREAM other FROM aux>1"
    follows y 2 1 15
    ;;
  shared)
    run "$products p FROM src+src2
$products y FROM src2+src" \
      "SELECT * STREAM raw FROM (src+src2)>1"
    follows raw 4 any 10
    ;;
  *)
    echo "nieznany scenariusz: $scenario"
    exit 1
    ;;
esac

echo OK
