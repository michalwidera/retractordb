#!/usr/bin/env python3
"""Czy kandydat do wylaczenia z kopii -valgrind testow jednostkowych zabiera pokrycie src/ (#665 A6).

Kopia `ut_<x>-valgrind` sprawdza kod, nie testy: przypadek moze z niej wypasc
(`RDB_UT_VALGRIND_SKIP` albo `RDB_UT_VALGRIND_FILTER_<x>` w
`test/UnitTest/CMakeLists.txt`), gdy suma wierszy src/ pokrytych przez wszystkie
kopie -valgrind sie bez niego nie zmniejsza. Ten skrypt mierzy te sume dwa razy w
build/Coverage (ENABLE_COVERAGE=ON) - raz dla kopii takich, jakie sa, raz z
wylaczonym kandydatem - i wypisuje wiersze, ktore pokrywal tylko kandydat.

Stan odniesienia to kopie w postaci, w jakiej naprawde biegna pod Valgrindem (z ich
dzisiejszymi --gtest_filter, bez samego Valgrinda), a nie zwykle `ut_<x>`. Zwykly
test obejmuje tez przypadki juz wylaczone z kopii; ich pokrycie maskowaloby
kandydata, ktory jako jedyny pod Valgrindem pokrywa te same wiersze.

Uzycie (z dowolnego katalogu repozytorium):
  scripts/vg-coverage-diff.py [--build DIR] [--skip X ...] [WZORZEC ...]

  WZORZEC   przypadek gtest do wylaczenia (`Suite.case`, dozwolone `*` i `?`);
            musi trafic w co najmniej jeden przypadek, ktory dzis biegnie w kopii
  --skip X  cala binarka test_X (kandydat do RDB_UT_VALGRIND_SKIP)
  --build   katalog buildu z pokryciem (domyslnie build/Coverage)

Kod wyjscia: 0 - zbior pokrytych wierszy src/ sie nie zmniejszyl; 1 - kandydat byl
jedynym pokryciem wypisanych wierszy (zostaje w kopii); 2 - blad narzedzia albo
argumentu, w tym czerwony test i wzorzec, ktory w nic nie trafia.

Odczyt wyniku:
- wiersze, ktore w przebiegu z kandydatem przybyly, swiadcza o sciezce zaleznej od
  czasu; jeden wiersz w bus.cpp pojawia sie i znika miedzy przebiegami - to nie jest
  utracone pokrycie. Utrata w tym samym miejscu wymaga powtorzenia pomiaru;
- rowne pokrycie wierszy to nie rowne zachowanie pamieci: przypadek, ktorego
  alokacje rosna z rozmiarem testowanych danych, wart jest drugiego spojrzenia.

Skrypt buduje build/Coverage i uruchamia jego testy jednostkowe po kolei - tak jak
kazdy przebieg testow nie moze biec rownolegle z innym buildem ani testem na tej
maszynie. Testow integracyjnych -vg- nie obejmuje (inny pomiar, CONTRIBUTING.md).
"""

import argparse
import fnmatch
import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path

COPY_SUFFIX = "-valgrind"


def fail(message):
    print(f"vg-coverage-diff: {message}", file=sys.stderr)
    sys.exit(2)


def run(cmd, **kwargs):
    result = subprocess.run(cmd, capture_output=True, text=True, **kwargs)
    if result.returncode != 0:
        tail = "\n".join((result.stdout + result.stderr).splitlines()[-20:])
        fail(f"polecenie nie powiodlo sie ({result.returncode}): {' '.join(map(str, cmd))}\n{tail}")
    return result.stdout


def cache_value(cache, key):
    for line in cache.read_text().splitlines():
        if line.startswith(key + ":"):
            return line.split("=", 1)[1]
    return None


def check_build(repo, build):
    cache = build / "CMakeCache.txt"
    if not cache.is_file():
        fail(f"brak {cache} - zbuduj go: scripts/buildrdb.sh coverage")
    home = cache_value(cache, "CMAKE_HOME_DIRECTORY")
    if home is None or Path(home).resolve() != repo:
        fail(f"{build} zbudowano z {home}, a nie z {repo}")
    if (cache_value(cache, "ENABLE_COVERAGE") or "").upper() not in ("ON", "TRUE", "1"):
        fail(f"{build} nie ma ENABLE_COVERAGE=ON")


def valgrind_copies(build):
    """Kopie -valgrind jako (nazwa, binarka, argumenty po binarce, katalog roboczy)."""
    data = json.loads(
        run(["ctest", "--show-only=json-v1", "-L", "valgrind", "-R", f"^ut_.*{COPY_SUFFIX}$"], cwd=build)
    )
    unit_dir = (build / "test" / "UnitTest").resolve()
    copies = []
    for test in data["tests"]:
        # ctest dolacza do wyboru oprawy `-valgrind-setup`, ktorych kopie wymagaja.
        if not test["name"].endswith(COPY_SUFFIX):
            continue
        command = test.get("command", [])
        # Prefiks Valgrinda konczy sie na binarce z katalogu testow jednostkowych.
        index = next((i for i, arg in enumerate(command) if Path(arg).parent.resolve() == unit_dir), None)
        if index is None:
            fail(f"{test['name']}: nie znaleziono binarki testu w poleceniu {command}")
        props = {p["name"]: p["value"] for p in test.get("properties", [])}
        copies.append((test["name"], Path(command[index]), command[index + 1 :], Path(props["WORKING_DIRECTORY"])))
    if not copies:
        fail(f"w {build} nie ma zarejestrowanych kopii ut_*{COPY_SUFFIX} (brak Valgrinda przy konfiguracji?)")
    return copies


def copy_filter(args):
    """Filtr kopii z jej argumentow; argument inny niz --gtest_filter to sygnal, ze skrypt jest nieaktualny."""
    current = None
    for arg in args:
        if not arg.startswith("--gtest_filter="):
            fail(f"nieznany argument kopii -valgrind: {arg}")
        current = arg.split("=", 1)[1]
    return current


def with_exclusions(current, patterns):
    """Filtr gtest `POZ-NEG` z dopisanymi wykluczeniami."""
    if not patterns:
        return current
    positive, _, negative = (current or "").partition("-")
    negatives = [n for n in negative.split(":") if n] + patterns
    return f"{positive}-{':'.join(negatives)}"


def listed_cases(binary, current, workdir):
    cmd = [binary, "--gtest_list_tests"] + ([f"--gtest_filter={current}"] if current else [])
    cases, suite = [], ""
    # Inicjalizacja statyczna czesci binarek czyta pliki wzgledem katalogu roboczego.
    for line in run(cmd, cwd=workdir).splitlines():
        if not line.strip():
            continue
        if not line.startswith(" "):
            suite = line.split("#")[0].strip()
        else:
            cases.append(suite + line.split("#")[0].strip())
    return cases


def measure(repo, build, plan, label, scratch):
    """Pokryte wiersze src/ po przebiegu binarek z planu [(binarka, filtr, katalog)]."""
    for gcda in build.rglob("*.gcda"):
        gcda.unlink()
    for binary, current, workdir in plan:
        # To samo, co oprawa ut_<x>-valgrind-setup.
        for leftover in list(workdir.glob("*.meta")) + list(workdir.glob("*.desc")):
            leftover.unlink()
        cmd = [binary] + ([f"--gtest_filter={current}"] if current else [])
        print(f"  [{label}] {binary.name}" + (f" --gtest_filter={current}" if current else ""), flush=True)
        run(cmd, cwd=workdir)
    report = scratch / f"{label}.json"
    run(
        [
            "gcovr",
            "-r",
            repo,
            "--filter",
            f"{repo}/src/",
            "--merge-mode-functions=separate",
            "--json",
            report,
            build,
        ],
        cwd=repo,
    )
    covered = set()
    for entry in json.loads(report.read_text())["files"]:
        for line in entry["lines"]:
            if line["count"] > 0:
                covered.add((entry["file"], line["line_number"]))
    if not covered:
        fail(f"przebieg {label}: gcovr nie znalazl zadnego pokrytego wiersza src/")
    return covered


def ranges(numbers):
    numbers, out = sorted(numbers), []
    start = prev = numbers[0]
    for n in numbers[1:]:
        if n != prev + 1:
            out.append(f"{start}-{prev}" if start != prev else str(start))
            start = n
        prev = n
    out.append(f"{start}-{prev}" if start != prev else str(start))
    return ", ".join(out)


def print_lines(title, lines):
    print(f"{title}: {len(lines)}")
    by_file = {}
    for file, number in lines:
        by_file.setdefault(file, []).append(number)
    for file in sorted(by_file):
        print(f"  {file}: {ranges(by_file[file])}")


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("patterns", nargs="*", metavar="WZORZEC")
    parser.add_argument("--skip", action="append", default=[], metavar="X")
    parser.add_argument("--build", type=Path)
    options = parser.parse_args()
    if not options.patterns and not options.skip:
        fail("podaj kandydata: WZORZEC przypadku gtest albo --skip X")

    repo = Path(
        subprocess.run(
            ["git", "rev-parse", "--show-toplevel"], cwd=Path(__file__).parent, capture_output=True, text=True, check=True
        ).stdout.strip()
    ).resolve()
    build = (options.build or repo / "build" / "Coverage").resolve()
    check_build(repo, build)
    run(["ninja", "-C", build])

    copies = valgrind_copies(build)
    names = {binary.name.removeprefix("test_") for _, binary, _, _ in copies}
    for skipped in options.skip:
        if skipped not in names:
            fail(f"--skip {skipped}: nie ma kopii -valgrind binarki test_{skipped} (sa: {', '.join(sorted(names))})")

    baseline, candidate, hits = [], [], {p: 0 for p in options.patterns}
    for _, binary, args, workdir in copies:
        current = copy_filter(args)
        baseline.append((binary, current, workdir))
        if binary.name.removeprefix("test_") in options.skip:
            continue
        matched = [p for p in options.patterns if any(fnmatch.fnmatchcase(c, p) for c in listed_cases(binary, current, workdir))]
        for p in matched:
            hits[p] += 1
        candidate.append((binary, with_exclusions(current, matched), workdir))
    missing = [p for p, n in hits.items() if n == 0]
    if missing:
        fail(f"wzorzec nie trafia w zaden przypadek biegnacy dzis w kopii -valgrind: {', '.join(missing)}")

    with tempfile.TemporaryDirectory(prefix="vg-coverage-diff-") as tmp:
        scratch = Path(tmp)
        print(f"build: {build}")
        before = measure(repo, build, baseline, "kopie", scratch)
        after = measure(repo, build, candidate, "bez-kandydata", scratch)

    lost, gained = before - after, after - before
    print(f"pokryte wiersze src/: kopie {len(before)}, bez kandydata {len(after)}")
    if gained:
        print_lines("przybyle bez kandydata (sciezka zalezna od czasu - patrz naglowek skryptu)", gained)
    if lost:
        print_lines("utracone - kandydat byl jedynym pokryciem", lost)
        return 1
    print("bez utraty pokrycia: kandydat moze wypasc z kopii -valgrind (z uzasadnieniem w test/UnitTest/CMakeLists.txt)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
