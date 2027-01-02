#!/usr/bin/env bash
# Dwie definicje strumienia o jednej nazwie (#763).
#
# Do 0.1.18 plan przechodzil z kodem 0, a dzialala tylko jedna z definicji. `xqry -a` z nazwa dzialajacego strumienia
# konczylo sie sukcesem, choc nowy strumien nie powstawal. Test pilnuje obu stron: odmowy z nazwa i tego, ze dzialajacy
# plan po odmowie liczy dalej te same wartosci.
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
RQL

low="SELECT src[0] STREAM m FROM src"
high="SELECT src[1] STREAM m FROM src"
declared="DECLARE a INTEGER STREAM m, 1/20 TEXTFILE '$work/rows.txt'"
declared_too="DECLARE b INTEGER STREAM m, 1/10 TEXTFILE '$work/rows.txt'"
reason="Stream 'm' is defined more than once in this plan; rename one of the definitions"

fail() { echo "FAIL: $scenario: $*"; exit 1; }

# plan <plik> <instrukcja...> - plan ze zrodlami testu i podanymi instrukcjami.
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

# values <strumien> <od> <do> - strumien ma co najmniej 2 rekordy, a kazda wartosc lezy w podanym zakresie.
values() {
  local list
  list=$(read_binary_values "$work/$1" d4)
  awk -v low="$2" -v high="$3" '
    { for (at = 1; at <= NF; at++) { rows++; if ($at < low || $at > high) bad = 1 } }
    END { exit (bad || rows < 2) ? 1 : 0 }' <<< "$list" && return 0
  fail "$1 ma wartosci spoza $2..$3 albo mniej niz 2 rekordy: $list"
}

case "$scenario" in
  file)
    check() {
      plan "$work/new.rql" "$@"
      rc=0
      answer=$(xretractor "$work/new.rql" -r -k -f -m 3 2>&1) || rc=$?
      refused "$rc" "$answer"
    }
    check "$low" "$high"
    check "$high" "$low"
    check "$low" "$low"
    check "$declared" "$high"
    check "$high" "$declared"
    check "$declared" "$declared_too"
    check "$declared_too" "$declared"
    # Powtorzona dyrektywa nie jest strumieniem, a `m[2]` obok `m` nie powtarza zadnej nazwy.
    plan "$work/new.rql" "STORAGE '$work'" "$low" 'SELECT src[$] STREAM m[2] FROM src'
    xretractor "$work/new.rql" -r -k -f -m 4 > /dev/null || fail "plan bez powtorzonej nazwy nie dziala"
    values m 1 4000
    values 'm$1' 10001 14000
    ;;

  reload)
    plan "$work/plan.rql" "$low"
    server_start "$work/plan.rql" -k -r
    for second in "$high" "$declared"; do
      plan "$work/new.rql" "$low" "$second"
      rc=0
      answer=$(xqry -q "$work/new.rql" 2>&1) || rc=$?
      refused "$rc" "$answer"
      xqry -s m -m 2 > /dev/null || fail "po odmowie strumien m nie przybywa"
    done
    ;;

  attach)
    plan "$work/plan.rql" "$low"
    server_start "$work/plan.rql" -k -r
    reason="Rejected: stream 'm' already exists in this instance"
    for second in "$high" "$declared"; do
      rc=0
      answer=$(xqry -a "$second" 2>&1) || rc=$?
      refused "$rc" "$answer"
      xqry -s m -m 2 > /dev/null || fail "po odmowie strumien m nie przybywa"
    done
    # Rodzina tworzy `m$0` i `m$1`, wiec nazwa `m` jej nie dotyczy.
    answer=$(xqry -a 'SELECT src[$] STREAM m[2] FROM src' 2>&1) || fail "rodzina m[2] odrzucona: $answer"
    xqry -s 'm$1' -m 4 > /dev/null || fail 'strumien m$1 nie przybywa'
    ;;

  *) fail "nieznany scenariusz" ;;
esac

if [ "$scenario" != file ]; then
  xqry -k > /dev/null
  server_wait_exit
  # Dzialajacy plan ma po odmowach te same wartosci co przed nimi.
  values m 1 4000
fi
[ "$scenario" != attach ] || values 'm$1' 10001 14000
echo OK
