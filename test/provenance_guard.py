#!/usr/bin/env python3
"""Straznik pochodzenia testow integracyjnych (#665, etap A2).

Testy integracyjne wolaja `xretractor`, `xqry` i `xtrdb` GOLA NAZWA, czyli binarke
ZAINSTALOWANA, i biegna na KOPII drzewa `test/` zrobionej przy konfiguracji
(test/IntegrationTest/CMakeLists.txt, test/CMakeLists.txt). Oba wybory sa celowe, ale
oba po cichu testuja cos innego niz biezace zrodla:

  - floor ablacji bez prefiksu PATH sprawdzal binarke Debug z ~/.local/bin zamiast
    konfiguracji all-off (#328);
  - kopia Release w ~/.local/bin wywracala testy markerow INFO (service_idle), a objaw
    wygladal jak regresja silnika;
  - zmieniony `.rql`, `.sh` albo plik danych w `test/IntegrationTest/` nie trafia do kopii
    bez `cmake .`.

Ten skrypt jest oprawa FIXTURES_SETUP `it_provenance`, ktorej wymaga kazdy test z makra
`add_test` drzewa IntegrationTest. Gdy odmawia, CTest nie uruchamia testow integracyjnych
(Not Run) - nieaktualnego przebiegu nie da sie pomylic z wynikiem. Testujesz drzewo, ktore
zainstalowales; to dotyczy takze wariantow -vg- (decyzja 2026-12-07).

Kontrole:

  1. programy - kazdy program rozwiazany przez PATH tego procesu jest bajtowo rowny celowi
     tego drzewa. CTest daje straznikowi to samo ENVIRONMENT_MODIFICATION co testom
     (katalog instalacji dopisany na koniec PATH), wiec straznik widzi ich PATH.
  2. kopia test/IntegrationTest/ - tresc i bity wykonywalnosci zrodel tego katalogu zgadzaja
     sie z manifestem zapisanym przy konfiguracji, w chwili kopiowania. Porownanie kopii ze zrodlem
     nie wystarcza: testy nadpisuja i kasuja wlasne kopie (pomiar 2026-12-07 po pelnym
     `ninja test`: piec plikow, m.in. sledzony issue96_no_substrat_reduction/out-compile.txt),
     wiec od drugiego przebiegu bylby to falszywy alarm. Pliki wybiera ta sama funkcja co
     w rule_guards.py: widoczne dla gita (sledzone i niesledzone nieignorowane), bez
     CMakeLists.txt, ktorych konfiguracja nie kopiuje. Tylko ten katalog: testy z oprawa
     czytaja wylacznie jego kopie (pozostale pliki `test/` - `valgrind.supp`, ten skrypt -
     wolaja ze zrodel), a manifest calego `test/` zatrzymywal je do `cmake .` po kazdej
     zmianie testu jednostkowego (#665, A5).

Samotest idzie pierwszy: straznik, ktory nie umie oblac, niczego nie pilnuje.

Uzycie:
  provenance_guard.py --write-manifest <katalog zrodel> <manifest>
  provenance_guard.py <katalog zrodel> <manifest> <program>=<cel> [...]
"""

from __future__ import annotations

import hashlib
import os
import shutil
import sys
import tempfile
from pathlib import Path

# Bez __pycache__ w test/: test/CMakeLists.txt dodaje kazdy podkatalog przez
# add_subdirectory, wiec katalog bajtkodu zatrzymalby konfiguracje.
sys.dont_write_bytecode = True
from rule_guards import list_files  # noqa: E402

TREE = "test/IntegrationTest/"


def digest(path: Path) -> str:
    executable_bits = path.stat().st_mode & 0o111
    return f"{hashlib.sha256(path.read_bytes()).hexdigest()}:{executable_bits:03o}"


def test_sources(root: Path) -> dict[str, str]:
    return {
        p: digest(root / p)
        for p in list_files(root)
        if p.startswith(TREE) and Path(p).name != "CMakeLists.txt"
    }


def write_manifest(root: Path, manifest: Path) -> None:
    lines = [f"{h}  {p}\n" for p, h in sorted(test_sources(root).items())]
    manifest.write_text("".join(lines), encoding="utf-8")


def read_manifest(manifest: Path) -> dict[str, str]:
    entries = {}
    for line in manifest.read_text(encoding="utf-8").splitlines():
        h, p = line.split("  ", 1)
        entries[p] = h
    return entries


def check_copy(recorded: dict[str, str], current: dict[str, str]) -> list[str]:
    fix = "uruchom `cmake .` i `ninja` w katalogu buildu"
    problems = [f"{p}: zmieniony po konfiguracji - kopia w buildzie jest stara; {fix}"
                for p in sorted(recorded.keys() & current.keys()) if recorded[p] != current[p]]
    problems += [f"{p}: dodany po konfiguracji - nie ma go w kopii; {fix}"
                 for p in sorted(current.keys() - recorded.keys())]
    problems += [f"{p}: usuniety po konfiguracji - kopia nadal go ma; {fix}"
                 for p in sorted(recorded.keys() - current.keys())]
    return problems


def check_program(name: str, target: Path, path_env: str) -> list[str]:
    resolved = shutil.which(name, path=path_env)
    if resolved is None:
        return [f"{name}: brak w PATH testow - uruchom `ninja install`"]
    if not target.is_file():
        return [f"{name}: cel {target} nie istnieje - uruchom `ninja`"]
    if Path(resolved).read_bytes() != target.read_bytes():
        return [f"{name}: PATH testow wskazuje {resolved}, a ta binarka rozni sie od celu {target}; "
                "uruchom `ninja install`, a dla floor ablacji poprzedz ctest prefiksem PATH z katalogami "
                "programow wariantu all-off (skill ablation-floor)"]
    return []


def selftest() -> list[str]:
    failures = []

    def expect(label: str, problems: list[str], should_fail: bool) -> None:
        if bool(problems) != should_fail:
            failures.append(f"samotest {label}: oczekiwano {'odmowy' if should_fail else 'zgody'}, "
                            f"jest {problems or 'zgoda'}")

    base = {"test/a.rql": "1", "test/b.sh": "2"}
    expect("kopia/bez zmian", check_copy(base, dict(base)), False)
    expect("kopia/zmieniony", check_copy(base, {**base, "test/a.rql": "9"}), True)
    expect("kopia/dodany", check_copy(base, {**base, "test/c.txt": "3"}), True)
    expect("kopia/usuniety", check_copy(base, {"test/a.rql": "1"}), True)

    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        target = work / "target"
        target.write_bytes(b"silnik A")
        same, other, empty = work / "same", work / "other", work / "empty"
        for d in (same, other, empty):
            d.mkdir()
        for d, content in ((same, b"silnik A"), (other, b"silnik B")):
            prog = d / "xretractor"
            prog.write_bytes(content)
            prog.chmod(0o755)
        expect("program/zgodny", check_program("xretractor", target, str(same)), False)
        expect("program/inny pierwszy w PATH",
               check_program("xretractor", target, os.pathsep.join((str(other), str(same)))), True)
        expect("program/zgodny pierwszy w PATH",
               check_program("xretractor", target, os.pathsep.join((str(same), str(other)))), False)
        expect("program/brak w PATH", check_program("xretractor", target, str(empty)), True)
        expect("program/brak celu", check_program("xretractor", work / "nie-ma", str(same)), True)

        root = work / "repo"
        it_dir, unit_dir = root / "test" / "IntegrationTest" / "x", root / "test" / "UnitTest"
        it_dir.mkdir(parents=True)
        unit_dir.mkdir(parents=True)
        (it_dir / "data.txt").write_text("1\n")
        (it_dir / "CMakeLists.txt").write_text("add_test()\n")
        (unit_dir / "test_x.cpp").write_text("1\n")
        manifest = work / "manifest"
        write_manifest(root, manifest)
        expect("manifest/zapis i odczyt", check_copy(read_manifest(manifest), test_sources(root)), False)
        if "test/IntegrationTest/x/CMakeLists.txt" in read_manifest(manifest):
            failures.append("samotest manifest: CMakeLists.txt w manifescie, a konfiguracja go nie kopiuje")
        (unit_dir / "test_x.cpp").write_text("2\n")
        expect("manifest/zmiana poza IntegrationTest", check_copy(read_manifest(manifest), test_sources(root)), False)
        fixture = it_dir / "data.txt"
        mode = fixture.stat().st_mode
        fixture.chmod(mode ^ 0o100)
        expect("manifest/zmiana bitu wykonywalnosci", check_copy(read_manifest(manifest), test_sources(root)), True)
        fixture.chmod(mode)
        (it_dir / "data.txt").write_text("2\n")
        expect("manifest/zmiana na dysku", check_copy(read_manifest(manifest), test_sources(root)), True)
    return failures


def main(argv: list[str]) -> int:
    if len(argv) == 3 and argv[0] == "--write-manifest":
        write_manifest(Path(argv[1]).resolve(), Path(argv[2]))
        return 0
    if len(argv) < 3 or any("=" not in a for a in argv[2:]):
        print("\n".join(__doc__.strip().splitlines()[-3:]), file=sys.stderr)
        return 2

    failures = selftest()
    if failures:
        print("provenance_guard: SAMOTEST OBLANY - straznik nie odroznia stanu aktualnego od nieaktualnego:")
        print("\n".join(f"  {f}" for f in failures))
        return 1

    root, manifest = Path(argv[0]).resolve(), Path(argv[1])
    problems = []
    if not manifest.is_file():
        problems.append(f"{manifest}: brak manifestu kopii test/IntegrationTest/ - konfiguracja go nie zapisala "
                        "(brak python3 przy `cmake`?); uruchom `cmake .`")
    else:
        problems += check_copy(read_manifest(manifest), test_sources(root))
    path_env = os.environ.get("PATH", "")
    for arg in argv[2:]:
        name, target = arg.split("=", 1)
        problems += check_program(name, Path(target), path_env)

    if problems:
        print("provenance_guard: ODMOWA - testy integracyjne sprawdzalyby nie te binarki albo nie te dane:")
        print("\n".join(f"  {p}" for p in problems))
        return 1
    print(f"provenance_guard: samotest, kopia test/IntegrationTest/ i {len(argv) - 2} programy - zgodne z tym drzewem")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
