#!/usr/bin/env bash
# Zapytanie `z` oddaje te same wartosci sam na sam i obok `y`, ktore ma te sama liste SELECT i przestawiona sume (#766).
#
# Do 0.1.18 oba dostawaly obliczenie pierwszego z nich, a plan konczyl sie kodem 0. Kazdy przypadek ma wartosci wpisane na
# stale: porownanie dwoch przebiegow nie wykryloby bledu, ktory jest w obu.
set -e

work=work
rm -rf "$work"
mkdir "$work"
seq 1 20 > "$work/src.txt"
for x in a b c d; do seq "$(($(printf '%d' "'$x") - 96))01" "$(($(printf '%d' "'$x") - 96))20" > "$work/$x.txt"; done

cat > "$work/sources.rql" <<RQL
STORAGE '$work'
DECLARE v INTEGER STREAM src, 1/20 TEXTFILE '$work/src.txt'
DECLARE va INTEGER STREAM a, 1/20 TEXTFILE '$work/a.txt'
DECLARE vb INTEGER STREAM b, 1/20 TEXTFILE '$work/b.txt'
DECLARE vc INTEGER STREAM c, 1/20 TEXTFILE '$work/c.txt'
DECLARE vd INTEGER STREAM d, 1/20 TEXTFILE '$work/d.txt'
RQL

fail() { echo "FAIL: $*"; exit 1; }

# starts <strumien> <pierwsze wartosci> <opis>
starts() {
  local got
  got=$(od -An -v -td4 "$work/$1" | tr -s ' \n' ' ')
  case "$got" in
    " $2 "*) ;;
    *) fail "$3: strumien $1: oczekiwano poczatku '$2', jest:$got" ;;
  esac
}

# pair <lista SELECT> <FROM y> <FROM z> <wartosci y> <wartosci z>
pair() {
  local y="SELECT $1 STREAM y FROM $2" z="SELECT $1 STREAM z FROM $3" plan
  for plan in "$z" "$y"$'\n'"$z" "$z"$'\n'"$y"; do
    rm -f "$work"/y "$work"/y.* "$work"/z "$work"/z.*
    { cat "$work/sources.rql"; echo "$plan"; } > "$work/plan.rql"
    xretractor "$work/plan.rql" -r -k -f -m 12 > /dev/null || fail "plan nie dziala: $plan"
    starts z "$5" "$plan"
    case "$plan" in *"STREAM y"*) starts y "$4" "$plan" ;; esac
  done
}

for fields in 'src[0]' 'src.v' 'src[_]'; do
  pair "$fields" '(src>1)+(src>2)' '(src>2)+(src>1)' "2 3 4 5" "1 2 3 4"
  pair "$fields" '((src>1)+a)+(src>2)' '(src>2)+((src>1)+a)' "2 3 4 5" "1 2 3 4"
done
pair '*' '(a+b)#(c+d)' '(a+b)#(d+c)' "301 401 101 201 302 402" "401 301 101 201 402 302"
pair '*' 'a#((c+d)@(2,1))' 'a#((d+c)@(2,1))' "301 101 302 102" "401 101 402 102"
# Bez usterki: skladnik wprost w FROM i skladniki o roznych zrodlach.
pair 'src[0]' 'src+(src>1)' '(src>1)+src' "2 3 4 5" "2 3 4 5"
pair 'a[0], b[0]' 'a+b' 'b+a' "101 201 102 202" "101 201 102 202"
echo OK
