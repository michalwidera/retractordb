#!/usr/bin/env python3
"""Kontrole wymagane przed commitem, handoffem i pushem - wyliczone z listy zmienionych plikow (#665, B3).

Dawna tabela *Session end* z CLAUDE.md jako kod. Skrypt niczego nie uruchamia: wypisuje kazda kontrole jako
WYMAGANA (z plikami, ktore ja wymusily) albo pominieta (z powodem), zeby raport handoffu mogl podac jedno i
drugie. Kontrola biegnie, bo widzi zmiane: przebieg, ktorego diff nie moze zaczerwienic, nie jest dowodem.

Zrodlo listy plikow:
  (domyslnie)   drzewo robocze i indeks wzgledem HEAD plus pliki niesledzone
  --staged      tylko indeks (przed commitem)
  --base REF    wszystko od REF do drzewa roboczego plus niesledzone (np. przed pushem galezi: --base dev/muro)
  --files ...   podana lista sciezek wzgledem korzenia repozytorium

Kody wyjscia: 0 - wypisano wynik, 2 - blad gita albo argumentow.
"""

import argparse
import os
import platform
import re
import subprocess
import sys

CODE = re.compile(r"\.(cpp|cc|hpp|hh|h|c|g4|in)$")
CMAKE = re.compile(r"(^|/)CMakeLists\.txt$|\.cmake$")
CONAN = re.compile(r"^conanfile[^/]*$|^conan/")
# Katalogi najwyzszego poziomu zbyt ogolne, zeby ich nazwa w pliku testu znaczyla, ze test czyta caly katalog.
GENERIC_TOP = {"scripts", "src", "test", "api", "docker", "examples", "build", "cmake"}
ABLATION_FILES = {"src/retractor/lib/compiler.cpp", "src/retractor/lib/SOperations.hpp"}


def git(root, *args):
    p = subprocess.run(["git", "-C", root, *args], capture_output=True, text=True)
    if p.returncode != 0:
        raise RuntimeError(f"git {' '.join(args)}: {p.stderr.strip()}")
    return [ln for ln in p.stdout.split("\n") if ln]


def changed(root, staged, base):
    if staged:
        return git(root, "diff", "--cached", "--name-only")
    files = git(root, "diff", "--name-only", base or "HEAD")
    return sorted(set(files + git(root, "ls-files", "--others", "--exclude-standard")))


def read(root, path, staged=False):
    if staged:
        p = subprocess.run(["git", "-C", root, "show", f":{path}"], capture_output=True,
                           encoding="utf-8", errors="replace")
        return p.stdout if p.returncode == 0 else ""  # np. plik usuniety z indeksu
    try:
        with open(os.path.join(root, path), encoding="utf-8", errors="replace") as f:
            return f.read()
    except OSError:
        return ""  # plik usuniety


def called_by_tests(root, path, staged=False):
    """Czy sciezka albo jej katalog nadrzedny wystepuje w plikach drzewa test/ (bez .md) jako sciezka od korzenia.

    Przed nazwa nie moze stac znak sciezki (`test/x/README.md` nie wskazuje `README.md` z korzenia), chyba ze
    `}/` z `${CMAKE_SOURCE_DIR}/...`; po nazwie nie moze stac `/` (`.claude/agents` nie wskazuje calego `.claude`).
    Z korzenia licza sie tylko katalogi i pliki ukryte - nazwy w rodzaju README.md padaja w komentarzach."""
    parts = path.split("/")
    cands = ["/".join(parts[:k]) for k in range(len(parts), 0, -1)]
    cands = [c for c in cands if "/" in c or (c not in GENERIC_TOP and (c.startswith(".") or c != path))]
    scope = "--cached" if staged else "--untracked"
    for c in cands:
        hit = subprocess.run(["git", "-C", root, "grep", scope, "-lz", "-F", "-e", c, "--", "test", ":!*.md"],
                             capture_output=True, text=True).stdout.split("\0")
        rx = re.compile(r"(?:^|[^\w./-]|\}/)" + re.escape(c) + r"(?![\w/-])", re.M)
        if any(f and rx.search(read(root, f, staged)) for f in hit):
            return True
    return False


def classify(root, files, diff_text, staged=False):
    """Slownik kontrola -> lista plikow, ktore ja wymuszaja."""
    suite = [f for f in files
             if f.startswith(("src/", "test/", "api/")) or CODE.search(f) or CMAKE.search(f) or CONAN.search(f)
             or called_by_tests(root, f, staged)]
    gate = [f for f in files if f.startswith("src/")]
    ablation = [f for f in files
                if f in ABLATION_FILES or (f.startswith(("src/", "cmake/")) or CMAKE.search(f))
                and "RDB_OPT_" in read(root, f, staged)]
    if "computeStartupLatency" in diff_text:
        ablation.append("(diff: computeStartupLatency)")
    python = [f for f in files
              if (f.startswith("src/") and (CODE.search(f) or CMAKE.search(f))) or f.startswith(("api/python/", "cmake/"))
              or f in ("CMakeLists.txt", "scripts/check-python.sh") or CONAN.search(f)]
    # Kod kompilowany: Release (-O2, NDEBUG) lapie inne UB i nie ma asercji, wiec Debug z Valgrindem nie
    # wystarcza - CI testuje Release. Skrypty i dokumenty buduja sie tak samo w obu trybach.
    release = [f for f in files if CODE.search(f) or CMAKE.search(f) or CONAN.search(f)]
    return {
        "ninja test": suite,
        "ninja test-valgrind": suite,
        "ctest w build/Release (jak CI)": release,
        "ninja test_gate": gate,
        "floor ablacji (skill ablation-floor, scripts/ablation-floor.sh)": ablation,
        "wiazanie Pythona (skill python-binding-check)": python,
    }


SKIP_REASON = {
    "ninja test": "zadna zmiana w zrodlach, gramatykach, CMake, drzewie test/ ani w pliku czytanym przez test",
    "ninja test-valgrind": "ten sam warunek co ninja test",
    "ctest w build/Release (jak CI)": "brak zmian w kodzie kompilowanym (C++, gramatyki, CMake, Conan)",
    "ninja test_gate": "brak zmian w src/",
    "floor ablacji (skill ablation-floor, scripts/ablation-floor.sh)":
        "brak zmian w compiler.cpp, SOperations.hpp, computeStartupLatency ani w kodzie z RDB_OPT_*",
    "wiazanie Pythona (skill python-binding-check)":
        "brak zmian w zrodlach silnika, CMake/Conan dla _core, pakiecie api/python ani w check-python.sh",
}


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    g = ap.add_mutually_exclusive_group()
    g.add_argument("--staged", action="store_true")
    g.add_argument("--base")
    g.add_argument("--files", nargs="+")
    a = ap.parse_args(argv)
    root = os.path.dirname(os.path.dirname(os.path.realpath(__file__)))
    try:
        files = a.files if a.files else changed(root, a.staged, a.base)
        if a.files:
            diff_text = "\n".join(read(root, f) for f in files if f.startswith("src/"))
        else:
            args = ["--cached"] if a.staged else [a.base or "HEAD"]
            diff_text = "\n".join(git(root, "diff", *args, "--", "src"))  # computeStartupLatency zyje w src/
    except RuntimeError as e:
        print(f"pre-handoff: {e}", file=sys.stderr)
        return 2
    print(f"Zmienione pliki ({len(files)}):" + "".join(f"\n  {f}" for f in files[:15]) +
          (f"\n  ... i {len(files) - 15} wiecej" if len(files) > 15 else ""))
    checks = classify(root, files, diff_text, a.staged)
    for check, why in checks.items():
        if why:
            shown = ", ".join(why[:5]) + (f" (+{len(why) - 5})" if len(why) > 5 else "")
            print(f"WYMAGANE   {check}  <- {shown}")
        else:
            print(f"pominiete  {check} - {SKIP_REASON[check]}")
    if checks["ctest w build/Release (jak CI)"]:
        print("Release - polecenia z korzenia repozytorium:")
        print("  ninja -C build/Release && ninja -C build/Release install")
        print("  ctest --test-dir build/Release/test -LE 'valgrind|api' --output-on-failure")
        print("  cmake --build build/Release --target test-api  # takze po niepowodzeniu ctest")
        print("  ninja -C build/Debug install  # przywroc programy Debug po probach Release")
    if platform.system() == "Darwin":
        print("macOS: zamiast ninja test-valgrind pelny ctest w buildzie z -DRDB_SANITIZE=address,undefined.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
