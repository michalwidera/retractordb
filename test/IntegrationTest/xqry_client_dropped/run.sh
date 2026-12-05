#!/bin/bash
# covers: qry.qry.19~1
# xqry odciety przez zywy serwer za powolny odbior ma to nazwac (#659, kierunek B).
#
# Serwer wypisuje klienta, ktorego kolejka odpowiedzi sie zapelnila, i kasuje jej nazwe. Do 2026-12-05
# klient rysowal potem zalegle wiersze, a po limicie ciszy meldowal "server did not answer within the
# timeout", choc serwer zyl. Teraz po ciszy pyta serwer (`hello`) i sprawdza nazwe swojej kolejki.
#
# A: `xqry -s` z jednorazowym zastojem petli renderowania (hak RDB_FAULT_RENDER_STALL_MS). Bez haka
#    zastoj czytelnika pochlania bufor potoku, zanim serwer zdazy odciac klienta.
# B: `xqry --jsonl --select` z czytelnikiem, ktory zasypia na 6 s. Wiersz JSON ma ~70 B, wiec potok
#    (64 KiB), kolejka SPSC i zapas serwera mieszcza ~3 s strumienia. Po zastoju cisza dluzsza niz
#    --idle-timeout ma dac kod `client_dropped`, a nie `idle_timeout`.
set -e
. "$(dirname "$0")/../serverlib.sh"
rm -rf temp && mkdir -p temp

server_start query.rql -r -k -g server.toml

# --- A: select ---
set +e
RDB_FAULT_RENDER_STALL_MS=5000 run_timeout 30 xqry -s out -m 1000000 --config client.toml </dev/null >out.txt 2>err.txt
status=$?
set -e
echo "A: xqry kod $status, wierszy $(wc -l <out.txt)"
if [ "$status" -eq 0 ] || [ "$status" -eq 124 ]; then
  echo "FAIL A: oczekiwano bledu odciecia, kod $status"
  cat err.txt
  exit 1
fi
grep -q 'out: server dropped this client: it did not keep up with the stream' err.txt || {
  echo "FAIL A: klient nie nazwal odciecia"
  cat err.txt
  exit 1
}

# --- B: JSONL ---
set +e
run_timeout 30 xqry --jsonl --select out -m 1000000 --idle-timeout 1000 --config client.toml </dev/null 2>err-jsonl.txt |
  python3 -c 'import sys, time; time.sleep(6); sys.stdout.write(sys.stdin.read())' >out.jsonl
status=${PIPESTATUS[0]}
set -e
echo "B: xqry kod $status, zdarzen $(wc -l <out.jsonl)"
last=$(tail -n 1 out.jsonl)
case "$last" in
  *'"event":"error"'*'"code":"client_dropped"'*) ;;
  *)
    echo "FAIL B: ostatnie zdarzenie nie jest bledem client_dropped: $last"
    cat err-jsonl.txt
    exit 1
    ;;
esac
if [ "$status" -ne 1 ]; then
  echo "FAIL B: kod $status zamiast 1"
  exit 1
fi

xqry -k
server_wait_exit
