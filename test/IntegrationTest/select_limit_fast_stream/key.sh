#!/bin/bash
# covers: qry.qry.5~1, qry.qry.6~1
# `xqry -s` bez limitu, zatrzymany klawiszem operatora na strumieniu 10 kHz, ma sie zakonczyc
# zaraz po klawiszu (#599, sciezka klawisza; run.sh sprawdza sciezke limitu -m N).
#
# Do 2026-11-04 obie sciezki wyjscia z petli renderowania wpadaly w te sama petle drenazu kolejki
# producenta. Poprawka obejmujaca tylko limit -m N zostawilaby wiszace zatrzymanie klawiszem.
set -e
. "$(dirname "$0")/../serverlib.sh"
. "$(dirname "$0")/rate_guard.sh"
rm -rf temp && mkdir -p temp

server_start query.rql -r
rate_guard

status=0
python3 key_client.py out_key.txt xqry -s out || status=$?
if [ "$status" -ne 0 ]; then
  echo "xqry -s out zatrzymany klawiszem: kod $status (124 = nie zakonczyl sie w 2 s), wierszy $(wc -l <out_key.txt)"
  xqry -k
  server_wait_exit
  exit 1
fi

xqry -k
server_wait_exit
