#!/bin/bash
# covers: qry.qry.20~1, qry.kill-combination.1~1
# Kod wyjscia `xqry -k` mowi, czy serwer potwierdzil zatrzymanie (#707).
#
# Do 0.1.16 klient pomijal wynik komendy `kill`: przy serwerze zawieszonym albo zabitym wypisywal `server not
# found` i konczyl sie ZEREM, wiec skrypt uznawal zatrzymanie za udane. `xqry -s X -k -m N` mialo dwie usterki:
# to samo zero przy milczacym serwerze i blad petli odbioru, gdy dane doszly, a serwera juz nie bylo.
#
# A: serwer zabity SIGKILL; obiekty IPC zostaja, wiec nikt nie odpowie.
# B: serwer zamrozony SIGSTOP.
# C: `-s -k -m 2`, serwer zamrozony po dostarczeniu danych.
# D: `-s -k -m 2`, serwer zamkniety po dostarczeniu danych.
# E: `-k` z innym poleceniem. Do 0.1.16 klient wykonywal tylko jedno z dwoch, np. `-k -a "..."` zatrzymywalo
#    serwer bez dodania zapytania i konczylo sie zerem.
#
# W C i D klient ma jednorazowy zastoj petli renderowania (hak RDB_FAULT_RENDER_STALL_MS), zeby `kill` wyszedl
# dopiero po zmianie stanu serwera.
set -e
. "$(dirname "$0")/../serverlib.sh"

etimedout=$(errno_value ETIMEDOUT)
rm -rf temp && mkdir -p temp

# Test, ktory padnie przy zamrozonym serwerze, nie moze zostawic go zamrozonego: server_cleanup czekaloby wtedy
# na odpowiedz na `kill`. Kod testu trzeba przekazac dalej, bo server_cleanup konczy test kodem zastanym w `$?`.
# Bez `set +e` niezerowy kod przerywa pulapke przed server_cleanup: serwer zostaje, trzyma wyjscie testu az do
# limitu ctest i odbiera polecenia nastepnego testu w tej samej przestrzeni nazw.
thaw_and_cleanup() {
  local status=$?
  set +e
  [ -z "$_server_pid" ] || kill -CONT "$_server_pid" 2>/dev/null
  (exit "$status")
  server_cleanup
}
trap thaw_and_cleanup EXIT INT TERM

# expect <nazwa> <oczekiwany kod> <kod> <plik stderr>
expect() {
  echo "$1: kod $3"
  [ "$3" -eq "$2" ] && return 0
  echo "FAIL $1: kod $3 zamiast $2"
  cat "$4"
  exit 1
}

# expect_text <nazwa> <tekst> <plik stderr>
expect_text() {
  grep -qF -- "$2" "$3" && return 0
  echo "FAIL $1: brak '$2' na stderr"
  cat "$3"
  exit 1
}

# Zamraza serwer i czeka, az jadro go zatrzyma. Zaraz po starcie watek glowny bywa w wywolaniu nieprzerywalnym
# (stan D): SIGSTOP czeka wtedy na jego koniec, a watek komend odpowiada jeszcze na `kill`.
freeze_server() {
  local i=0 state=""
  kill -STOP "$_server_pid"
  while [ "$i" -lt 100 ]; do
    if [ -r "/proc/$_server_pid/stat" ]; then
      state=$(sed 's/.*) //' "/proc/$_server_pid/stat")
    else
      state=$(ps -o stat= -p "$_server_pid")
    fi
    case "$state" in T*) return 0 ;; esac
    sleep 0.05
    i=$((i + 1))
  done
  echo "serwer $_server_pid nie zatrzymal sie po SIGSTOP w ciagu 5 s, stan: $state"
  exit 1
}

# start_client <nazwa> - klient z zastojem 2,5 s; wraca, gdy klient jest zapisany do strumienia i dane doszly.
start_client() {
  RDB_FAULT_RENDER_STALL_MS=2500 xqry -s num -k -m 2 -r </dev/null >"$1.out" 2>"$1.err" &
  client=$!
  local i=0
  until [ -n "$(shm_list "^brcdbr.*[^0-9]$client\$" || true)" ]; do
    if [ "$i" -ge 100 ]; then
      echo "klient $client nie zapisal sie do strumienia w ciagu 10 s"
      cat "$1.err"
      exit 1
    fi
    sleep 0.1
    i=$((i + 1))
  done
  sleep 0.5
}

# --- E: odmowa przed kontaktem z serwerem, wiec serwer dziala dalej ---
server_start query.rql -k -r
refused() {
  local rc=0
  run_timeout 20 xqry "$@" </dev/null >refused.out 2>refused.err || rc=$?
  expect "E ($*)" "$(errno_value EINVAL)" "$rc" refused.err
  expect_text "E ($*)" "xqry: --kill works alone or with --select and --elimitqry" refused.err
}
refused -k -a "SELECT src[0] STREAM adhoc FROM src"
refused -k -m 2 -a "SELECT src[0] STREAM adhoc FROM src"
refused -k -d
refused -k -t num
refused -k -v
refused -k --horizon
refused -k --reset query.rql
refused -k --hello
refused -k -b
refused -k -s num
refused -k -m 2
xqry -d >streams.out
if grep -q adhoc streams.out; then
  echo "FAIL E: odmowione polecenie dodalo strumien"
  exit 1
fi

# --- A: serwer zabity ---
# Kazdy serwer na maszynie usuwa przy wyjsciu obiekty IPC zabitych instancji (sweepAbandonedResources), takze serwer
# testu, ktory biegnie obok. Gdy zdazy przed klientem, klient mowi o braku obiektow, a nie o braku odpowiedzi.
# Taka proba niczego nie rozstrzyga, wiec trzeba ja powtorzyc.
for attempt in 1 2 3 4 5; do
  [ "$attempt" -eq 1 ] || server_start query.rql -k -r
  kill -KILL "$_server_pid"
  server_wait_status >/dev/null
  rc=0
  xqry -k --config short.toml >killed.out 2>killed.err || rc=$?
  if [ "$rc" -eq "$etimedout" ] || [ -n "$(shm_list "\.$RDB_NAMESPACE\$")" ]; then break; fi
done
expect A "$etimedout" "$rc" killed.err
expect_text A "xqry: server did not answer within the timeout" killed.err

# --- B: serwer zamrozony; start sprzata obiekty IPC po zabitym ---
server_start query.rql -k -r
freeze_server
rc=0
xqry -k --config short.toml >stopped.out 2>stopped.err || rc=$?
kill -CONT "$_server_pid"
expect B "$etimedout" "$rc" stopped.err
expect_text B "xqry: server did not answer within the timeout" stopped.err
# Zalegle polecenie czeka w kolejce, wiec odmrozony serwer konczy prace. Kod mowi tylko o braku potwierdzenia.
server_wait_exit

# --- C: dane doszly, serwer zamrozony ---
server_start query.rql -k -r
start_client silent
freeze_server
rc=0
wait "$client" || rc=$?
kill -CONT "$_server_pid"
expect C "$etimedout" "$rc" silent.err
expect_text C "xqry: num: server did not answer within the timeout" silent.err
test "$(grep -c '^[0-9]' silent.out)" -eq 2
server_wait_exit

# --- D: dane doszly, serwera juz nie ma ---
server_start query.rql -k -r
start_client gone
xqry -k
server_wait_exit
rc=0
wait "$client" || rc=$?
expect D 0 "$rc" gone.err
test "$(grep -c '^[0-9]' gone.out)" -eq 2
