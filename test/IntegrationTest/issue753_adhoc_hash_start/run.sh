#!/usr/bin/env bash
# Przeplot `#` dolaczony ad hoc, ktorego skladowe zaczynaja sie w roznych chwilach (#753).
#
# Do 0.1.18 poczatek wyniku zalezal tylko od skladowej, z ktorej pochodzil pierwszy rekord. Druga mogla nie miec jeszcze
# poczatku (serwer konczyl sie kodem 1) albo zaczac za rekordem, ktorego wynik potrzebowal (NULL w wyniku, bez bledu).
#
# Kazde zapytanie ma wlasne przesuniecia: powtorzone podwyrazenie dzialaloby juz od poprzedniego dolaczenia i niczego by
# nie sprawdzalo.
set -e
. "$(dirname "$0")/../serverlib.sh"

scenario=$1
work="work_$scenario"
rm -rf "$work"
mkdir "$work"

# Wartosc wskazuje zrodlo (setki tysiecy) i rekord. Zadna nie jest zerem, a NULL zapisuje sie w pliku jako zero.
seq 100001 104000 > "$work/src.txt"
seq 200001 204000 > "$work/src2.txt"
seq 300001 304000 > "$work/src3.txt"
seq 400001 404000 > "$work/slow.txt"
cat > "$work/plan.rql" <<RQL
STORAGE '$work'
DECLARE v INTEGER STREAM src, 1/20 TEXTFILE '$work/src.txt'
DECLARE v INTEGER STREAM src2, 1/20 TEXTFILE '$work/src2.txt'
DECLARE v INTEGER STREAM src3, 1/7 TEXTFILE '$work/src3.txt'
DECLARE v INTEGER STREAM slow, 1/2 TEXTFILE '$work/slow.txt'
SELECT * STREAM m FROM src
RQL

fail() { echo "FAIL: $scenario: $*"; exit 1; }

names=()

# attach <nazwa> <FROM>
attach() {
  local answer
  answer=$(xqry -a "SELECT * STREAM $1 FROM $2" 2>&1) || fail "'$2' odrzucone: $answer"
  names+=("$1")
}

# check <nazwa> - rekordy kazdej z dwoch skladowych ida kolejno, bez NULL i bez luki.
check() {
  od -An -v -td4 "$work/$1" | tr -s ' ' '\n' | grep -v '^$' > "$work/$1.values"
  awk '
    $1 == 0 { print "NULL w rekordzie " NR; bad = 1; exit }
    {
      side = int($1 / 100000)
      if ((side in last) && $1 != last[side] + 1) { print "luka przed " $1 " w rekordzie " NR; bad = 1; exit }
      if (!(side in last)) sides++
      last[side] = $1
    }
    END { if (!bad && (sides != 2 || NR < 8)) { print "za malo danych: rekordow " NR ", skladowych " sides; bad = 1 } exit bad }
  ' "$work/$1.values" && return 0
  paste -s -d ' ' "$work/$1.values"
  fail "$1: przeplot nie jest ciagly"
}

server_start "$work/plan.rql" -k -r

# Dolaczamy dopiero wtedy, gdy os minela najwieksze przesuniecie szybkich zrodel. Zapytanie dolaczone w pierwszych slotach
# zaczyna od wlasnego poczatku logicznego, tak jak zapytanie z planu, i usterki nie pokazuje.
xqry -s m -m 25 > /dev/null || fail "m nie rusza"

case "$scenario" in
  equal)
    attach q1 "(src>1)#src2"
    attach q2 "src2#(src>2)"
    attach q3 "(src>3)#(src2>6)"
    attach q4 "(src2>7)#(src>4)"
    attach q5 "((src>5)#(src2>9))>1"
    wanted=20
    ;;
  rates)
    for shift in 1 2 3 4 5 6; do
      attach "a$shift" "(src3>$shift)#src"
      attach "b$shift" "src#(src3>$((shift + 6)))"
    done
    attach c1 "src#(slow>1)"
    attach c2 "(slow>2)#src"
    wanted=30
    ;;
  slow)
    for shift in 1 2 3 4 5 6; do
      attach "a$shift" "(src>$shift)#slow"
      sleep 0.07
    done
    wanted=30
    ;;
  *) fail "nieznany scenariusz" ;;
esac

# Czekamy na dane, ktore test bada, a nie przez ustalony czas: zapytania ruszaja w roznej kolejnosci.
for name in "${names[@]}"; do
  tries=0
  while [ ! -f "$work/$name" ] || [ "$(file_size "$work/$name")" -lt $((wanted * 4)) ]; do
    tries=$((tries + 1))
    [ "$tries" -lt 400 ] || fail "$name: za malo rekordow po 20 s"
    kill -0 "$_server_pid" 2> /dev/null || fail "serwer zakonczyl sie przed zebraniem danych"
    sleep 0.05
  done
done
xqry -s m -m 3 > /dev/null || fail "m nie przybywa"
xqry -k > /dev/null
server_wait_exit

for name in "${names[@]}"; do check "$name"; done
echo OK
