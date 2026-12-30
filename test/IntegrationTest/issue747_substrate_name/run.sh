#!/usr/bin/env bash
# Strumien uzytkownika o nazwie, ktora kompilator nadaje podwyrazeniu `src>1` (#747).
#
# Do 0.1.18 plan przechodzil z kodem 0, a `(src>1)+aux` czytalo strumien uzytkownika zamiast `src>1`. Dolaczenie takiego
# strumienia do planu, w ktorym `src>1` juz dzialalo, konczylo sie sukcesem, choc strumien nie powstawal. Test pilnuje
# obu stron: odmowy z nazwa i tego, ze dzialajacy plan po odmowie liczy dalej te same wartosci.
set -e
. "$(dirname "$0")/../serverlib.sh"

scenario=$1
# Scenariusze biegna rownolegle w jednym katalogu.
work="work_$scenario"
rm -rf "$work"
mkdir "$work"
seq 1 4000 | awk '{ print $1, 10000 + $1 }' > "$work/pairs.txt"
seq 1 4000 > "$work/rows.txt"

cat > "$work/sources.rql" <<RQL
STORAGE '$work'
DECLARE v INTEGER, w INTEGER STREAM src, 1/20 TEXTFILE '$work/pairs.txt'
DECLARE u INTEGER STREAM aux, 1/20 TEXTFILE '$work/rows.txt'
RQL

name=STREAM_TIMEMOVE_1_src
swapped="SELECT src[1], src[0] STREAM $name FROM src"
declared="DECLARE a INTEGER, b INTEGER STREAM $name, 1/20 TEXTFILE '$work/pairs.txt'"
reader="SELECT * STREAM y FROM (src>1)+aux"
reason="Stream name '$name' is also the name of an intermediate stream of this plan; rename the stream"

fail() { echo "FAIL: $scenario: $*"; exit 1; }

# plan <plik> <zapytanie...> - plan ze zrodlami testu i podanymi zapytaniami.
plan() {
  local file=$1
  shift
  { cat "$work/sources.rql"; printf '%s\n' "$@"; } > "$file"
}

# refused <kod> <odpowiedz> - odmowa z powodem, bez przerwania procesu.
refused() {
  [ "$1" -ne 0 ] || fail "przyjete, a mialo byc odrzucone: $2"
  case "$2" in
    *FATAL*) fail "przerwanie zamiast odmowy: $2" ;;
    *"$reason"*) ;;
    *) fail "oczekiwano odmowy '$reason', jest (kod $1): $2" ;;
  esac
}

# columns <strumien> <szerokosc rekordu> <i> <j> - w kazdym rekordzie pole j to pole i zwiekszone o 10000, jak w src.
columns() {
  local values
  values=$(read_binary_values "$work/$1" d4)
  awk -v width="$2" -v low="$3" -v high="$4" '
    { for (at = 0; at + width <= NF; at += width) { rows++; if ($(at + high) != $(at + low) + 10000) bad = 1 } }
    END { exit (bad || rows < 2) ? 1 : 0 }' <<< "$values" && return 0
  fail "$1 ma zle kolumny albo mniej niz 2 rekordy: $values"
}

case "$scenario" in
  file)
    for user in "$swapped" "$declared"; do
      for order in first last; do
        if [ "$order" = first ]; then plan "$work/new.rql" "$user" "$reader"; else plan "$work/new.rql" "$reader" "$user"; fi
        rc=0
        answer=$(xretractor "$work/new.rql" -r -k -f -m 3 2>&1) || rc=$?
        refused "$rc" "$answer"
      done
    done
    # Bez podwyrazenia `src>1` nazwa jest wolna i oznacza strumien uzytkownika.
    plan "$work/new.rql" "$swapped" "SELECT * STREAM y FROM $name+aux"
    xretractor "$work/new.rql" -r -k -f -m 4 > /dev/null || fail "plan bez zderzenia nazw nie dziala"
    columns y 3 2 1
    ;;

  reload)
    plan "$work/plan.rql" "$reader"
    server_start "$work/plan.rql" -k -r
    for user in "$swapped" "$declared"; do
      plan "$work/new.rql" "$user" "$reader"
      rc=0
      answer=$(xqry -q "$work/new.rql" 2>&1) || rc=$?
      refused "$rc" "$answer"
      xqry -s y -m 2 > /dev/null || fail "po odmowie strumien y nie przybywa"
    done
    ;;

  attach-reader)
    plan "$work/plan.rql" "$swapped"
    server_start "$work/plan.rql" -k -r
    rc=0
    answer=$(xqry -a "$reader" 2>&1) || rc=$?
    refused "$rc" "$answer"
    xqry -s "$name" -m 2 > /dev/null || fail "po odmowie strumien $name nie przybywa"
    # Nazwa `y` z odmowy jest wolna, a inne przesuniecie nie zderza sie z niczym.
    answer=$(xqry -a "SELECT * STREAM y FROM (src>2)+aux" 2>&1) || fail "poprawne zapytanie odrzucone: $answer"
    xqry -s y -m 4 > /dev/null || fail "strumien y nie przybywa"
    ;;

  attach-stream)
    plan "$work/plan.rql" "$reader"
    server_start "$work/plan.rql" -k -r
    for user in "$swapped" "$declared"; do
      rc=0
      answer=$(xqry -a "$user" 2>&1) || rc=$?
      # Zajeta nazwe DECLARE odrzuca wczesniejsza kontrola, z wlasnym powodem.
      [ "$user" = "$swapped" ] || reason="Rejected: stream '$name' already exists in this instance"
      refused "$rc" "$answer"
      xqry -s y -m 2 > /dev/null || fail "po odmowie strumien y nie przybywa"
    done
    answer=$(xqry -a "SELECT src[1], src[0] STREAM renamed FROM src" 2>&1) || fail "strumien o innej nazwie odrzucony: $answer"
    xqry -s renamed -m 4 > /dev/null || fail "strumien renamed nie przybywa"
    ;;

  *) fail "nieznany scenariusz" ;;
esac

if [ "$scenario" != file ]; then
  xqry -k > /dev/null
  server_wait_exit
  # Dzialajacy plan ma po odmowach te same wartosci co przed nimi.
  columns y 3 1 2
fi
case "$scenario" in
  attach-reader) columns "$name" 2 2 1 ;;
  attach-stream) columns renamed 2 2 1 ;;
esac
echo OK
