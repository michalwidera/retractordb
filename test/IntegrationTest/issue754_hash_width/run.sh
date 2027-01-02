#!/usr/bin/env bash
# Przeplot `#` strumieni o roznej liczbie pol (#754).
#
# Do 0.1.18 odmowe dawalo tylko `SELECT *`. Jawna lista pol konczyla kompilacje przerwaniem procesu, wiec jedno bledne
# zapytanie zatrzymywalo dzialajacy serwer kodem 1. Test pilnuje obu stron: odmowy z powodem i tego, ze `m` nadal przybywa.
set -e
. "$(dirname "$0")/../serverlib.sh"

scenario=$1
# Scenariusze biegna rownolegle w jednym katalogu.
work="work_$scenario"
rm -rf "$work"
mkdir "$work"
seq 1 4000 | awk '{ print $1, $1 }' > "$work/pairs.txt"
seq 1 4000 > "$work/rows.txt"

cat > "$work/sources.rql" <<RQL
STORAGE '$work'
DECLARE v INTEGER, w INTEGER STREAM src, 1/20 TEXTFILE '$work/pairs.txt'
DECLARE u INTEGER STREAM aux, 1/20 TEXTFILE '$work/rows.txt'
RQL
{ cat "$work/sources.rql"; echo "SELECT * STREAM m FROM src"; } > "$work/plan.rql"

fail() { echo "FAIL: $scenario: $*"; exit 1; }

# refused <kod> <odpowiedz> <opis skladowych> - odmowa z powodem, bez przerwania procesu.
refused() {
  [ "$1" -ne 0 ] || fail "przyjete, a mialo byc odrzucone: $2"
  case "$2" in
    *FATAL*) fail "przerwanie zamiast odmowy: $2" ;;
    *"Stream 'q' interleaves (#) $3; both sides of # must have the same number of fields"*) ;;
    *) fail "oczekiwano odmowy '$3', jest (kod $1): $2" ;;
  esac
}

# query <lista pol> <FROM> <opis skladowych>
query() {
  local rql="SELECT $1 STREAM q FROM $2" answer rc=0
  case "$scenario" in
    adhoc)
      answer=$(xqry -a "$rql" 2>&1) || rc=$?
      ;;
    reload)
      { cat "$work/sources.rql"; echo "$rql"; } > "$work/new.rql"
      answer=$(xqry -q "$work/new.rql" 2>&1) || rc=$?
      ;;
    file)
      { cat "$work/sources.rql"; echo "$rql"; } > "$work/new.rql"
      answer=$(xretractor "$work/new.rql" -c 2>&1) || rc=$?
      ;;
    *) fail "nieznany scenariusz" ;;
  esac
  refused "$rc" "$answer" "$3"
  [ "$scenario" = file ] || xqry -s m -m 2 > /dev/null || fail "po odmowie '$rql' strumien m nie przybywa"
}

[ "$scenario" = file ] || server_start "$work/plan.rql" -k -r

direct="'src' with 2 field(s) and 'aux' with 1"
query "*" "src#aux" "$direct"
query "src[0]" "src#aux" "$direct"
query "1" "src#aux" "$direct"
query "aux[_]" "src#aux" "$direct"
query "1" "aux#src" "'aux' with 1 field(s) and 'src' with 2"
query "1" "(src#aux)>1" "$direct"
query "1" "(src>1)#(aux>1)" "'STREAM_TIMEMOVE_1_src' with 2 field(s) and 'STREAM_TIMEMOVE_1_aux' with 1"
query "1" "(src+aux)#src" "'STREAM_ADD_src_aux' with 3 field(s) and 'src' with 2"

if [ "$scenario" != file ]; then
  if [ "$scenario" = adhoc ]; then
    # Nazwa z odmowy jest wolna, a przeplot o rownej liczbie pol nadal wchodzi.
    answer=$(xqry -a "SELECT 1 STREAM q FROM (src+aux)#(aux+src)" 2>&1) || fail "poprawny przeplot odrzucony: $answer"
    xqry -s q -m 2 > /dev/null || fail "strumien q nie przybywa"
  fi
  xqry -k > /dev/null
  server_wait_exit
fi
echo OK
