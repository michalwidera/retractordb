#!/usr/bin/env bash
# Regula na rodzinie generatora i na jednej jej instancji (#760).
#
# Do 0.1.18 kompilator kopiowal regule `ON ch` do kazdej instancji, ale zaden zapis nie czytal w niej rekordu tej
# instancji, a `ON ch$1` dzialalo tylko przez `xqry -a`. Wzorcem jest plan z recznie wypisanymi strumieniami i regulami.
set -e
. "$(dirname "$0")/../serverlib.sh"

scenario=$1
# Nowy katalog na kazdy przebieg: scenariusze biegna rownolegle, a zrzut z poprzedniego przebiegu zaliczylby test.
work=$(mktemp -d "work_$scenario.XXXXXX")

fail() { echo "FAIL: $scenario: $*"; exit 1; }

# Trzy kanaly z okresem 20 rekordow (1 s): ch$0 nigdy nie przekracza progu 50, ch$1 raz w okresie, ch$2 dwa razy.
# Zrzut `0 TO 3` zaczyna sie w rekordzie nad progiem, wiec jego tresc nie zalezy od chwili dolaczenia reguly.
awk 'BEGIN { for (n = 0; n < 4000; n++) { k = n % 20; print k, (k == 7 ? 97 : k), (k == 3 || k == 13 ? 83 : k) } }' \
  > "$work/rows.txt"

# plan <nazwa> <zapytania i reguly> - plan nad tym samym zrodlem, z osobnym katalogiem wynikow
plan() {
  mkdir "$work/$1"
  printf "STORAGE '%s'\nDECLARE w INTEGER[3] STREAM w, 1/20 TEXTFILE '%s'\n%s\n" "$work/$1" "$work/rows.txt" "$2" \
    > "$work/$1.rql"
}

offline() { xretractor "$work/$1.rql" -r -k -f -m 60 > /dev/null || fail "plan $1 nie dziala"; }

# dumps <nazwa> - nazwy plikow zrzutu, po jednej w wierszu
dumps() { find "$work/$1" -name '*_dump*' -exec basename {} \; | sort; }

# same <plik> - plik niepusty w wyniku rodziny i rowny co do bajtu wynikowi planu recznego
same() {
  [ -s "$work/gen/$1" ] || fail "brak pliku $1"
  cmp "$work/gen/$1" "$work/man/$1" || fail "$1: rodzina rozni sie od planu recznego"
}

# content <plik> <wartosci> - wzorzec z definicji zrodla, zeby oba plany nie byly zgodnie bledne
content() {
  local values
  values=$(read_binary_values "$work/$1" d4) || fail "brak pliku $1"
  [ "$values" = "$2" ] || fail "$1 zawiera '$values' zamiast '$2'"
}

family='SELECT w[$] STREAM ch[3] FROM w'
by_hand='SELECT w[0] STREAM ch$0 FROM w
SELECT w[1] STREAM ch$1 FROM w
SELECT w[2] STREAM ch$2 FROM w'

case "$scenario" in
  family)
    plan gen "$family
RULE high ON ch WHEN ch[0] > 50 DO DUMP 0 TO 3
RULE near ON ch WHEN ch.ch_0 > 50 DO DUMP -2 TO 2 RETENTION 9"
    rules=
    for k in 0 1 2; do
      rules="$rules
RULE high ON ch\$$k WHEN ch\$$k[0] > 50 DO DUMP 0 TO 3
RULE near ON ch\$$k WHEN ch\$$k.ch\$${k}_0 > 50 DO DUMP -2 TO 2 RETENTION 9"
    done
    plan man "$by_hand$rules"
    offline gen
    offline man

    names=$(dumps man)
    [ "$(dumps gen)" = "$names" ] || fail "inne pliki zrzutu: $(dumps gen)"
    case "$names" in *'ch$0'*) fail "zrzut kanalu ponizej progu: $names" ;; esac
    for name in $names; do same "$name"; done
    content 'gen/ch$1_high_dump.tmp' '97 8 9'
    content 'gen/ch$2_near_dump_0.tmp' '1 2 83 4'
    content 'gen/ch$2_near_dump_1.tmp' '11 12 83 14'
    ;;

  set)
    # Reguly na dwoch instancjach pisza dwie zmienne: licznik przekroczen osobno dla kazdego kanalu.
    variables='VAR one = 0
VAR two = 0'
    rules='SELECT ?one, ?two STREAM counts FROM w
RULE count ON ch$1 WHEN ch$1[0] > 50 DO SET ?one = ?one + 1
RULE count ON ch$2 WHEN ch$2.ch$2_0 > 50 DO SET ?two = ?two + 1'
    plan gen "$variables
$family
$rules"
    plan man "$variables
$by_hand
$rules"
    offline gen
    offline man
    same counts
    # Na trzy przekroczenia kanalu 1 przypada szesc kanalu 2.
    last=$(read_binary_values "$work/gen/counts" d4 | awk '{ print $(NF - 1), $NF }')
    [ "$last" = "3 6" ] || fail "liczniki '$last' zamiast '3 6'"
    ;;

  instance)
    rule='RULE high ON ch$1 WHEN ch$1[0] > 50 DO DUMP 0 TO 3 RETENTION 9'
    plan file "$family
$rule"
    plan adhoc "$family"

    for run in file adhoc; do
      server_start "$work/$run.rql" -k -r
      if [ "$run" = file ]; then
        detail=$(xqry -t 'ch$1' 2>&1) || fail "xqry -t: $detail"
        case "$detail" in *RULE*) fail "regula podana jako zapytanie strumienia: $detail" ;; esac
      else
        answer=$(xqry -a "$rule" 2>&1) || fail "regula ad hoc odrzucona: $answer"
      fi
      # Okres zrodla to 20 rekordow, wiec w 30 kolejnych miesci sie przekroczenie progu razem z calym zrzutem.
      xqry -s 'ch$1' -m 30 > /dev/null || fail "strumien ch\$1 nie przybywa"
      xqry -k > /dev/null
      server_wait_exit

      others=$(dumps "$run" | grep -v '^ch\$1_high_dump_[0-9]\.tmp$') || true
      [ -z "$others" ] || fail "$run: zrzut spoza reguly: $others"
      # Numer 0 ma pierwszy zrzut po dolaczeniu; pozniejszy mogl przerwac koniec sesji.
      content "$run/ch\$1_high_dump_0.tmp" '97 8 9'
    done
    ;;

  *) fail "nieznany scenariusz" ;;
esac
echo OK
