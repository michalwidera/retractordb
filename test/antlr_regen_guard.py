#!/usr/bin/env python3
"""Straznik plikow wygenerowanych przez ANTLR (#665, etap A3).

Parsery `src/rdb/lib/.antlr/` (z DESC.g4) i `src/retractor/lib/.antlr/` (z RQL.g4) sa w repozytorium
i nikt ich nie regeneruje przy buildzie - robia to tylko cele `ninja descgrammar` i `ninja rqlgrammar`.
Reczna poprawka w wygenerowanym pliku kompiluje sie i przechodzi testy, a znika przy nastepnej
regeneracji; gramatyka zmieniona bez regeneracji nie dziala wcale. Oba bledy sa ciche.

Straznik uruchamia ANTLR tym samym poleceniem co cele regeneracji (ta sama Java i ten sam jar
z Conana), ale do katalogu tymczasowego, i porownuje wynik bajtowo z `.antlr/`:

  1. kazdy plik wygenerowany jest w `.antlr/` i ma identyczna tresc;
  2. w `.antlr/` nie ma plikow, ktorych generator nie tworzy, poza recznymi (MANUAL ponizej):
     `.antlr/CMakeLists.txt` zbiera `*.cpp` przez GLOB, wiec osierocony plik trafilby do kompilacji.

Zmiana wersji ANTLR w conanfile.py tez oblewa (naglowek "Generated ... by ANTLR 4.x" w kazdym
pliku): parser trzeba wtedy wygenerowac na nowo i zatwierdzic razem ze zmiana wersji.

Samotest idzie pierwszy: straznik, ktory nie umie oblac, niczego nie pilnuje.

Uzycie:
  antlr_regen_guard.py <java> <antlr-complete.jar> <gramatyka.g4> [...]
"""

from __future__ import annotations

import difflib
import subprocess
import sys
import tempfile
from pathlib import Path

# Pliki .antlr/ pisane recznie, nie przez generator.
MANUAL = {".clang-tidy", ".gitignore", "CMakeLists.txt"}
DIFF_LINES = 20


def compare(generated: dict[str, bytes], committed: Path) -> list[str]:
    if not generated:
        return [f"{committed}: ANTLR nic nie wygenerowal - porownanie niczego by nie sprawdzilo"]
    problems = []
    for name, data in sorted(generated.items()):
        path = committed / name
        if not path.is_file():
            problems.append(f"{path}: brak pliku, ktory generator tworzy")
            continue
        have = path.read_bytes()
        if have == data:
            continue
        diff = list(difflib.unified_diff(have.decode("utf-8", "replace").splitlines(),
                                         data.decode("utf-8", "replace").splitlines(),
                                         f"{path} (w repozytorium)", f"{name} (z gramatyki)", lineterm=""))
        problems.append(f"{path}: rozni sie od wyniku generatora\n" +
                        "\n".join(f"      {line}" for line in diff[:DIFF_LINES]) +
                        (f"\n      ... ({len(diff) - DIFF_LINES} linii diffu wiecej)" if len(diff) > DIFF_LINES else ""))
    for path in sorted(committed.iterdir()):
        if path.is_file() and path.name not in generated and path.name not in MANUAL:
            problems.append(f"{path}: plik spoza generatora i spoza listy recznych ({', '.join(sorted(MANUAL))})")
    return problems


def regenerate(java: str, jar: str, grammar: Path) -> tuple[dict[str, bytes], str]:
    with tempfile.TemporaryDirectory(prefix="antlr_regen_") as out:
        cmd = [java, "-classpath", jar, "org.antlr.v4.Tool", "-o", out, "-lib", ".antlr",
               "-encoding", "UTF-8", "-Dlanguage=Cpp", "-listener", grammar.name]
        try:
            run = subprocess.run(cmd, cwd=grammar.parent, capture_output=True, text=True)
        except OSError as e:
            return {}, f"nie da sie uruchomic {java}: {e}"
        if run.returncode != 0:
            return {}, f"ANTLR zwrocil {run.returncode}:\n{run.stdout}{run.stderr}"
        return {p.name: p.read_bytes() for p in Path(out).iterdir() if p.is_file()}, ""


def selftest() -> list[str]:
    failures = []
    gen = {"XParser.cpp": b"a\nb\n", "XParser.h": b"h\n"}
    with tempfile.TemporaryDirectory() as d:
        root = Path(d)
        for name, data in gen.items():
            (root / name).write_bytes(data)
        (root / "CMakeLists.txt").write_bytes(b"")
        cases = [("zgodne", lambda: None, 0),
                 ("reczna edycja", lambda: (root / "XParser.cpp").write_bytes(b"a\nB\n"), 1),
                 ("osierocony plik", lambda: (root / "Old.cpp").write_bytes(b""), 2),
                 ("brak pliku", lambda: (root / "XParser.h").unlink(), 3)]
        for label, mutate, want in cases:
            mutate()
            got = len(compare(gen, root))
            if got != want:
                failures.append(f"{label}: {got} problemow, oczekiwano {want}")
        if len(compare({}, root)) != 1:
            failures.append("pusty wynik generatora nie oblewa")
    return failures


def main(argv: list[str]) -> int:
    if len(argv) < 3:
        print("\n".join(__doc__.strip().splitlines()[-2:]), file=sys.stderr)
        return 2

    failures = selftest()
    if failures:
        print("antlr_regen_guard: SAMOTEST OBLANY - straznik nie odroznia zgodnego .antlr/ od zmienionego:")
        print("\n".join(f"  {f}" for f in failures))
        return 1

    java, jar = argv[0], argv[1]
    failed = False
    for arg in argv[2:]:
        grammar = Path(arg).resolve()
        generated, error = regenerate(java, jar, grammar)
        if error:
            failed = True
            print(f"antlr_regen_guard: {grammar.name} - generator nie dal wyniku, .antlr/ NIESPRAWDZONY:\n  {error}")
            continue
        problems = compare(generated, grammar.parent / ".antlr")
        if problems:
            failed = True
            print(f"antlr_regen_guard: {grammar.name} - .antlr/ nie jest wynikiem gramatyki. Nie edytuj "
                  f"plikow wygenerowanych recznie; zmien {grammar.name} i uruchom "
                  f"`ninja {grammar.stem.lower()}grammar` w katalogu build:")
            print("\n".join(f"  {p}" for p in problems))
        else:
            print(f"antlr_regen_guard: {grammar.name} - {len(generated)} plikow zgodnych z .antlr/")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
