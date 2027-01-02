#!/usr/bin/env python3
"""Uruchamia test, trzymajac zamek wspolny dla wszystkich drzew budowy uzytkownika.

    python3 machine_lock.py <polecenie testu> [argumenty...]

Czesc testow uzywa nazw globalnych maszyny: instancji bezimiennej, uslugi, nazw alfa i beta albo
magistrali bez przestrzeni nazw. RUN_SERIAL daje im wylacznosc tylko w jednym przebiegu ctest, a dwa
drzewa budowy testowane obok siebie to dwa przebiegi (#746). Zamek szereguje takie testy miedzy
przebiegami; testy z puli przestrzeni nazw go nie biora, bo maja nazwy wlasne dla drzewa.

Czekanie wlicza sie do TIMEOUT testu, dlatego jest wypisywane. Pliku zamka nikt nie kasuje: nastepny
przebieg zalozylby nowy i-wezel i obok starego posiadacza zajal "ten sam" zamek. Zamek trzyma tylko ten
proces (deskryptor nie przechodzi na polecenie), wiec serwer zostawiony przez test nie blokuje
nastepnych. fcntl.flock, a nie flock(1), bo macOS nie ma tego programu.

Kod wyjscia: kod polecenia, takze 77 (Skipped); 128 + numer sygnalu, ktory je zakonczyl; 2 - zle uzycie.
"""
import fcntl
import os
import subprocess
import sys
import time

# /tmp, a nie TMPDIR: TMPDIR jest osobny dla drzewa, a zamek ma byc wspolny.
LOCK_PATH = f"/tmp/rdb_test_global_names.{os.getuid()}.lock"


def main() -> int:
    if len(sys.argv) < 2:
        print("usage: machine_lock.py <command> [args...]", file=sys.stderr)
        return 2
    descriptor = os.open(LOCK_PATH, os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW, 0o600)
    try:
        fcntl.flock(descriptor, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        started = time.monotonic()
        print(f"machine_lock: {LOCK_PATH} zajety przez test innego przebiegu, czekam", flush=True)
        fcntl.flock(descriptor, fcntl.LOCK_EX)
        print(f"machine_lock: zamek zajety po {time.monotonic() - started:.1f} s", flush=True)
    code = subprocess.run(sys.argv[1:], check=False).returncode
    if code < 0:
        print(f"machine_lock: polecenie zakonczyl sygnal {-code}", flush=True)
        return 128 - code
    return code


if __name__ == "__main__":
    sys.exit(main())
