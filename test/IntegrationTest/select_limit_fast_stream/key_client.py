"""Uruchamia klienta bez limitu elementow ze stdin na pseudoterminalu i po pierwszym wierszu
wyjscia naciska klawisz, jak operator konczacy podglad strumienia.

Klient ma sie zakonczyc w ciagu LIMIT_S od nacisniecia. Do 2026-11-04 (#599) po wyjsciu z petli
renderowania klawiszem klient wpadal w petle drenazu kolejki producenta i przy strumieniu
szybszym niz ~1 kHz nie konczyl sie wcale - ta sama przyczyna co przy limicie -m N, ale na
sciezce, ktorej test z limitem nie widzi.

Uzycie: python3 key_client.py <plik wyjscia> <polecenie klienta...>
Kod wyjscia: kod klienta, 124 gdy nie zakonczyl sie po klawiszu, 125 gdy nie wypisal ani
jednego wiersza przed klawiszem. Stdout klienta idzie do pliku, stderr do logu ctest.
"""

import os
import pty
import subprocess
import sys
import time

LIMIT_S = 2.0
FIRST_ROW_S = 5.0

outPath = sys.argv[1]
master, slave = pty.openpty()
try:
    with open(outPath, "wb") as out:
        proc = subprocess.Popen(sys.argv[2:], stdin=slave, stdout=out)
        deadline = time.monotonic() + FIRST_ROW_S
        while os.path.getsize(outPath) == 0 and proc.poll() is None and time.monotonic() < deadline:
            time.sleep(0.01)
        if proc.poll() is not None:
            print(f"klient zakonczyl sie przed klawiszem, kod {proc.returncode}")
            sys.exit(proc.returncode if proc.returncode != 0 else 125)
        if os.path.getsize(outPath) == 0:
            print(f"klient nie wypisal wiersza w ciagu {FIRST_ROW_S} s")
            proc.kill()
            proc.wait()
            sys.exit(125)
        os.write(master, b"q")
        pressed = time.monotonic()
        try:
            rc = proc.wait(timeout=LIMIT_S)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
            print(f"klient nie zakonczyl sie w ciagu {LIMIT_S} s od klawisza")
            sys.exit(124)
        print(f"klient zakonczyl sie {time.monotonic() - pressed:.3f} s po klawiszu, kod {rc}")
        sys.exit(rc)
finally:
    os.close(slave)
    os.close(master)
