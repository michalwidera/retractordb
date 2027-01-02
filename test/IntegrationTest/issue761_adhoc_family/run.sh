#!/usr/bin/env bash
# Zapytanie ad hoc nad instancja dzialajacej rodziny generatora: `FROM ch[1]` (#761).
#
# Do 0.1.18 serwer odmawial `ch[1]`, choc plan z pliku je przyjmowal, bo rodziny szukal tylko w tekscie zapytania.
# Przy dwoch serwerach klient nie znajdowal wlasciciela, a gdy drugi serwer mial zwykly strumien `ch` - pytal jego.
set -e
. "$(dirname "$0")/../portable.sh"

LOCK_DIR="${TMPDIR:-/tmp}"
work=work
rm -rf "$work"
mkdir -p "$work/alfa" "$work/beta"

pid_alfa=""
pid_beta=""

fail() { echo "FAIL: $*"; exit 1; }

cleanup() {
  local status=$? server pid waited leftovers shm_status=0
  trap - EXIT INT TERM
  for server in alfa beta; do
    pid="pid_$server"
    pid="${!pid}"
    [ -n "$pid" ] || continue
    xqry --server "$server" -k > /dev/null 2>&1 || true
    waited=0
    while kill -0 "$pid" 2> /dev/null && [ "$waited" -lt 50 ]; do
      sleep 0.1
      waited=$((waited + 1))
    done
    kill -KILL "$pid" 2> /dev/null || true
    wait "$pid" 2> /dev/null || true
    rm -f "$LOCK_DIR/xretractor_service.$server.lock"
  done
  leftovers=$(shm_list 'alfa|beta') || shm_status=$?
  if [ "$shm_status" -ne 0 ]; then
    echo "POMINIETO: higiena IPC niesprawdzalna na tej platformie"
  elif [ -n "$leftovers" ]; then
    echo "higiena: zostaly obiekty IPC: $leftovers"
    status=1
  fi
  exit "$status"
}
trap cleanup EXIT INT TERM

# Rekord n zrodla to (2n-1, 2n), wiec ch$0 niesie liczby nieparzyste, a ch$1 parzyste.
seq 1 8000 | paste -d' ' - - > "$work/rows.txt"

cat > "$work/alfa.rql" <<RQL
STORAGE '$work/alfa'
DECLARE w INTEGER[2] STREAM w, 1/20 TEXTFILE '$work/rows.txt'
SELECT w[\$] STREAM ch[2] FROM w
RQL
cat > "$work/beta.rql" <<RQL
STORAGE '$work/beta'
DECLARE z INTEGER[2] STREAM z, 1/20 TEXTFILE '$work/rows.txt'
SELECT * STREAM ch FROM z
RQL

# start <serwer> - uruchamia plan i czeka, az serwer odpowie klientowi
start() {
  xretractor "$work/$1.rql" -k -r --name "$1" < /dev/null > "$work/$1.log" 2>&1 &
  eval "pid_$1=$!"
  xqry --server "$1" -l -w > /dev/null || fail "serwer $1 nie wstal: $(cat "$work/$1.log")"
}

accepted() {
  local answer
  answer=$(xqry -a "$1" 2>&1) || fail "'$1' odrzucone: $answer"
}

# refused <zapytanie> <odmowa> - odmowa z powodem, a rodziny nadal przybywa
refused() {
  local answer rc=0
  answer=$(xqry -a "$1" 2>&1) || rc=$?
  [ "$rc" -ne 0 ] || fail "'$1' przyjete, a mialo byc odrzucone"
  case "$answer" in
    *"$2"*) ;;
    *) fail "'$1': oczekiwano odmowy '$2', jest (kod $rc): $answer" ;;
  esac
  xqry --server alfa -s 'ch$1' -m 2 > /dev/null || fail "po odmowie '$1' strumien ch\$1 nie przybywa"
}

# same <wzorzec> <strumien> - strumien dolaczony po wzorcu niesie te same rekordy instancji ch$1
same() {
  local by_name by_index
  by_name=$(read_binary_values "$work/alfa/$1" d4)
  by_index=$(read_binary_values "$work/alfa/$2" d4)
  python3 - "$by_name" "$by_index" <<'PY' || fail "$2 rozni sie od $1: '$by_index' wobec '$by_name'"
import sys

name, index = ([int(v) for v in arg.split()] for arg in sys.argv[1:])
assert len(index) >= 6 and index[0] in name
# Serwer mogl skonczyc miedzy zapisem obu strumieni, wiec koniec moze sie roznic o rekord.
tail = name[name.index(index[0]):]
assert abs(len(tail) - len(index)) <= 1
assert all(a == b for a, b in zip(tail, index))
assert all(v == index[0] + 2 * i for i, v in enumerate(index)) and index[0] % 2 == 0
PY
}

start alfa
accepted 'SELECT * STREAM one_name FROM ch$1'
accepted 'SELECT * STREAM one_index FROM ch[1]'
accepted 'SELECT * STREAM one_sum FROM ch[0+1]'
refused 'SELECT * STREAM q FROM ch[7]' "Stream 'q' references 'ch[7]' outside the range 0..1"
refused 'SELECT * STREAM q FROM w[1]' "Stream 'q' references 'w[1]' but 'w' is not a stream generator"

# Drugi serwer ma zwykly strumien `ch`, wiec sama nazwa bez indeksu nalezy do niego.
start beta
accepted 'SELECT * STREAM two_name FROM ch$1'
accepted 'SELECT * STREAM two_index FROM ch[1]'
accepted 'SELECT * STREAM two_sum FROM ch[0+1]'
refused 'SELECT * STREAM q FROM ch[7]' "Stream 'q' references 'ch[7]' outside the range 0..1"
refused 'SELECT * STREAM q FROM w[1]' "Stream 'q' references 'w[1]' but 'w' is not a stream generator"
refused 'SELECT * STREAM q FROM z[1]' "Stream 'q' references 'z[1]' but 'z' is not a stream generator"
refused 'SELECT * STREAM q FROM ch[1]+z' 'crosses a server boundary (ch[1]@alfa, z@beta)'

# Nazwa `q` z odmow jest wolna. Ostatni dolaczony strumien ma dostac tyle rekordow, ile wymaga same().
accepted 'SELECT * STREAM q FROM ch[1]'
xqry --server alfa -s q -m 8 > /dev/null || fail "strumien q nie przybywa"

xqry --server alfa -k > /dev/null
wait "$pid_alfa" || fail "serwer alfa zakonczyl sie bledem: $(cat "$work/alfa.log")"
for stream in one_index one_sum; do same one_name "$stream"; done
for stream in two_index two_sum q; do same two_name "$stream"; done
echo OK
