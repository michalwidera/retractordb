#!/usr/bin/env bash
# Odwolanie, ktorego kompilator nie rozwiazal (#758).
#
# Do 0.1.18 `nosuch.v` na liscie pol i w regule, a w regule takze `m[_]` i `$`, przechodzily kompilacje. Proces konczyl
# sie dopiero przy pierwszym rekordzie, wiec literowka w `xqry -a` zatrzymywala dzialajacy serwer kodem 1. Tak samo
# dzialalo poprawne `cell$1.cell$1_0`, bo `$` rozrywal nazwe strumienia. Test pilnuje obu stron: odmowy z powodem, po
# ktorej `m` nadal przybywa, i wartosci czytanych po nazwie z instancji generatora.
set -e
. "$(dirname "$0")/../serverlib.sh"

scenario=$1
# Scenariusze biegna rownolegle w jednym katalogu.
work="work_$scenario"
rm -rf "$work"
mkdir "$work"
seq 1 4000 > "$work/rows.txt"

cat > "$work/plan.rql" <<RQL
STORAGE '$work'
DECLARE v INTEGER STREAM src, 1/20 TEXTFILE '$work/rows.txt'
VAR g = 0
SELECT * STREAM m FROM src
SELECT src[0]*(\$+1) STREAM cell[2] FROM src
RQL

fail() { echo "FAIL: $scenario: $*"; exit 1; }

# refused <instrukcja> <poczatek odmowy> - odmowa z powodem, bez przerwania procesu; dotychczasowy plan liczy dalej.
refused() {
  local answer rc=0
  case "$scenario" in
    adhoc)
      answer=$(xqry -a "$1" 2>&1) || rc=$?
      ;;
    reload)
      { cat "$work/plan.rql"; echo "$1"; } > "$work/new.rql"
      answer=$(xqry -q "$work/new.rql" 2>&1) || rc=$?
      ;;
    file)
      { cat "$work/plan.rql"; echo "$1"; } > "$work/new.rql"
      answer=$(xretractor "$work/new.rql" -c 2>&1) || rc=$?
      ;;
    *) fail "nieznany scenariusz" ;;
  esac
  [ "$rc" -ne 0 ] || fail "'$1' przyjete, a mialo byc odrzucone: $answer"
  case "$answer" in
    *FATAL*) fail "'$1': przerwanie zamiast odmowy: $answer" ;;
    *"$2"*) ;;
    *) fail "'$1': oczekiwano odmowy '$2', jest (kod $rc): $answer" ;;
  esac
  [ "$scenario" = file ] || xqry -s m -m 2 > /dev/null || fail "po odmowie '$1' strumien m nie przybywa"
}

# doubled <strumien> - w kazdym rekordzie druga instancja rodziny niesie podwojona wartosc pierwszej.
doubled() {
  local values
  values=$(read_binary_values "$work/$1" d4)
  awk '{ n = NF; for (i = 1; i < NF; i += 2) if ($i == 0 || $(i + 1) != 2 * $i) bad = 1 }
       END { exit (bad || n < 6) ? 1 : 0 }' <<< "$values" && return 0
  fail "$1 nie zawiera par (n, 2n): $values"
}

[ "$scenario" = file ] || server_start "$work/plan.rql" -k -r

missing="refers to 'nosuch.v', but there is no stream 'nosuch'"
refused 'SELECT nosuch.v STREAM q FROM src' "Stream 'q' $missing"
refused 'SELECT src[0]+nosuch.v STREAM q FROM src' "Stream 'q' $missing"
refused 'SELECT cell.v STREAM q FROM src' "Stream 'q' refers to 'cell.v', but 'cell' is a stream generator family"
refused 'RULE r ON m WHEN nosuch.v > 1 DO DUMP 0 TO 1' "Stream 'm' $missing"
refused 'RULE r ON m WHEN m[0] > 1 DO SET ?g = nosuch.v' "Stream 'm' $missing"
refused 'RULE r ON m WHEN m[_] > 1 DO DUMP 0 TO 1' "Stream 'm': rule 'r' uses 'm[_]'"
refused 'RULE r ON m WHEN $ > 1 DO DUMP 0 TO 1' "Stream 'm': rule 'r' uses '$'"

by_name='SELECT cell$0.cell$0_0, cell$1.cell$1_0 STREAM q FROM cell$0+cell$1'
case "$scenario" in
  adhoc)
    # Nazwy `q` i `r` z odmow sa wolne.
    answer=$(xqry -a "$by_name" 2>&1) || fail "odwolanie do instancji po nazwie odrzucone: $answer"
    answer=$(xqry -a 'RULE r ON m WHEN m.src_0 > 1 DO DUMP 0 TO 1' 2>&1) || fail "poprawna regula odrzucona: $answer"
    xqry -s q -m 4 > /dev/null || fail "strumien q nie przybywa"
    ;;
  file)
    { cat "$work/plan.rql"; echo "$by_name"; } > "$work/new.rql"
    xretractor "$work/new.rql" -r -k -f -m 5 > /dev/null || fail "plan z odwolaniem do instancji po nazwie nie dziala"
    ;;
esac

if [ "$scenario" != file ]; then
  xqry -k > /dev/null
  server_wait_exit
fi
[ "$scenario" = reload ] || doubled q
echo OK
