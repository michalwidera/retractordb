#!/usr/bin/env bash
# Odwolanie do pola, ktorego w rekordzie FROM nie ma albo ktore okno lub reduktor zmieszaly z innymi (#764).
#
# Do 0.1.18 takie zapytanie bylo przyjmowane. Czytalo pole innego strumienia albo slot spoza rekordu, a wtedy proces
# konczyl sie kodem 1 przy pierwszym rekordzie - takze dzialajacy serwer po `xqry -a`. Test pilnuje obu stron: odmowy
# z powodem, po ktorej `m` nadal przybywa, i wartosci odwolan, ktore maja dzialac jak dotad.
set -e
. "$(dirname "$0")/../serverlib.sh"

scenario=$1
# Scenariusze biegna rownolegle w jednym katalogu.
work="work_$scenario"
rm -rf "$work"
mkdir "$work"
awk 'BEGIN { for (i = 1; i <= 2000; i++) print 10 * (2 * i - 1), 20 * i }' > "$work/src.txt"
seq 4 2003 > "$work/aux.txt"

cat > "$work/plan.rql" <<RQL
STORAGE '$work'
DECLARE v INTEGER, w INTEGER STREAM src, 1/20 TEXTFILE '$work/src.txt'
DECLARE u INTEGER STREAM aux, 1/20 TEXTFILE '$work/aux.txt'
SELECT * STREAM m FROM src
RQL

fail() { echo "FAIL: $scenario: $*"; exit 1; }

# refused <instrukcja> <fragment odmowy> - odmowa z powodem, bez przerwania procesu; dotychczasowy plan liczy dalej.
refused() {
  local answer rc=0
  if [ "$scenario" = adhoc ]; then
    answer=$(xqry -a "$1" 2>&1) || rc=$?
  else
    { cat "$work/plan.rql"; echo "$1"; } > "$work/new.rql"
    answer=$(xretractor "$work/new.rql" -c 2>&1) || rc=$?
  fi
  [ "$rc" -ne 0 ] || fail "'$1' przyjete, a mialo byc odrzucone: $answer"
  case "$answer" in
    *FATAL*) fail "'$1': przerwanie zamiast odmowy: $answer" ;;
    *"$2"*) ;;
    *) fail "'$1': oczekiwano odmowy '$2', jest (kod $rc): $answer" ;;
  esac
  [ "$scenario" = file ] || xqry -s m -m 2 > /dev/null || fail "po odmowie '$1' strumien m nie przybywa"
}

# values <instrukcja ze strumieniem q> <pierwsze wartosci>
values() {
  local got
  rm -f "$work/q" "$work/q".*
  { cat "$work/plan.rql"; echo "$1"; } > "$work/new.rql"
  xretractor "$work/new.rql" -r -k -f -m 12 > /dev/null || fail "'$1' nie dziala"
  got=$(od -An -v -td4 "$work/q" | tr -s ' \n' ' ')
  case "$got" in
    " $2 "*) ;;
    *) fail "'$1': oczekiwano poczatku '$2', jest:$got" ;;
  esac
}

[ "$scenario" = file ] || server_start "$work/plan.rql" -k -r

mixed="contributes no contiguous block of fields to its FROM clause"
refused 'SELECT aux[0] STREAM q FROM SUMC(src+aux)' "Stream 'q' uses 'aux[0]', but 'aux' $mixed"
refused 'SELECT aux.u STREAM q FROM SUMC(src+aux)' "Stream 'q' uses 'aux.u', but 'aux' $mixed"
refused 'SELECT aux[0] STREAM q FROM (src+aux)@(1,2)' "Stream 'q' uses 'aux[0]', but 'aux' $mixed"
refused 'SELECT src[0] STREAM q FROM (src+aux)@(1,3)' "Stream 'q' uses 'src[0]', but 'src' $mixed"
refused 'SELECT src[_] STREAM q FROM (src+aux)@(1,3)' "Stream 'q' uses 'src[_]', but 'src' $mixed"
refused 'SELECT src.* STREAM q FROM (src+aux)@(1,3)' "Stream 'q' uses 'src.*', but 'src' $mixed"
refused 'SELECT src.w STREAM q FROM SUMC(src)' "so 'src.w' is out of range"
refused 'SELECT w STREAM q FROM SUMC(src)' "so 'w' is out of range"

if [ "$scenario" = file ]; then
  values 'SELECT src[_] STREAM q FROM src@(1,3)' "30 20 10 40 30 20"
  values 'SELECT src[0], aux[0] STREAM q FROM (src+aux)>1' "10 4 30 5 50 6"
  values 'SELECT src[1], aux[0] STREAM q FROM (src@(1,2))+(aux@(1,2))' "20 5 30 5 40 6"
  values 'SELECT q[0] STREAM q FROM (src+aux)@(1,3)' "4 30 40"
else
  # Nazwa `q` z odmow jest wolna.
  answer=$(xqry -a 'SELECT q[0] STREAM q FROM SUMC(src+aux)' 2>&1) || fail "nazwa wlasna zapytania odrzucona: $answer"
  xqry -s q -m 4 > /dev/null || fail "strumien q nie przybywa"
  xqry -k > /dev/null
  server_wait_exit
fi
echo OK
