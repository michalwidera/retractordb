#!/bin/bash
# T2 S3 (#665, PREREGISTRATION.md): `xqry -s out -m 5` pod valgrindem na strumieniu 10 kHz. Pod
# valgrindem biegnie tylko klient (podkladka .vgshim/xqry, pierwsza w PATH wariantu -vg-); serwer
# biegnie bez niego, inaczej nie osiagnalby tempa wymaganego przez rate_guard.sh. vg_check.sh
# ocenia log klienta: bledy, wycieki, brak podsumowania. Tylko w kontenerze punktujacym.
set -e
vgxqry=$(command -v xqry)
case $vgxqry in
  */.vgshim/xqry) ;;
  *)
    echo "xqry z PATH to $vgxqry, nie podkladka valgrinda"
    exit 1
    ;;
esac
PATH=$(tr : '\n' <<<"$PATH" | grep -v '/\.vgshim$' | paste -sd:)
. "$(dirname "$0")/../serverlib.sh"
. "$(dirname "$0")/rate_guard.sh"
rm -rf temp && mkdir -p temp

server_start query.rql -r
rate_guard

status=0
run_timeout 60 "$vgxqry" -s out -m 5 >s3_out.txt || status=$?
lines=$(wc -l <s3_out.txt)
echo "xqry pod valgrindem -m 5: kod $status, wierszy $lines"
xqry -k
server_wait_exit
[ "$status" -eq 0 ] && [ "$lines" -eq 5 ]
