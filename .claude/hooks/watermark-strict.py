#!/usr/bin/env python3
# PostToolUse (Edit/Write/MultiEdit/NotebookEdit): plik zrodlowy sprawdzany scisle zaraz po edycji (#665, B1).
# Znak zerowej szerokosci albo cyrylicki sobowtor w identyfikatorze, literale, RQL czy gramatyce kompiluje sie
# i przechodzi przeglad jako zwykly tekst; skan przy commicie (scripts/hygiene-check.sh) jest za pozno, bo
# kod zdazyl juz zostac zbudowany i przetestowany. Ktore pliki sa kodem, mowi wzorzec SRC z hygiene-check.sh -
# czytany stamtad, zeby oba miejsca nie rozeszly sie. Proza (.md itd.) zostaje skanowi przy commicie.
# Wejscie: JSON na stdin. Wyjscie: kod 0 bez slowa albo kod 2 z komunikatem na stderr (trafia do modelu).
# Hook nie blokuje - plik jest juz zapisany; komunikat kaze zatrzymac prace i zglosic trafienie czlowiekowi.
import json
import os
import re
import subprocess
import sys

TOOLS = {"Edit", "Write", "MultiEdit", "NotebookEdit"}


def tell(msg: str) -> int:
    print(msg, file=sys.stderr)
    return 2


def src_pattern(root: str) -> str:
    with open(os.path.join(root, "scripts", "hygiene-check.sh"), encoding="utf-8") as f:
        for line in f:
            m = re.match(r"^SRC='(.*)'$", line.rstrip("\n"))
            if m:
                return m.group(1)
    raise ValueError("brak SRC='...' w scripts/hygiene-check.sh")


def main() -> int:
    try:
        data = json.load(sys.stdin)
    except ValueError:
        return 0
    if data.get("tool_name") not in TOOLS:
        return 0
    inp = data.get("tool_input") or {}
    path = inp.get("file_path") or inp.get("notebook_path")
    if not isinstance(path, str) or not path:
        return 0
    root = os.environ.get("CLAUDE_PROJECT_DIR") or data.get("cwd") or os.getcwd()
    path = os.path.realpath(os.path.join(data.get("cwd") or root, path))
    root = os.path.realpath(root)
    if os.path.commonpath([root, path]) != root or not os.path.isfile(path):
        return 0
    rel = os.path.relpath(path, root)
    try:
        if not re.search(src_pattern(root), rel):
            return 0
    except (OSError, ValueError, re.error) as e:
        return tell(f"watermark-strict: {rel} NIE sprawdzony - wzorzec SRC nieczytelny ({e}).")

    wm = os.path.join(os.environ.get("WATERMARKS_REMOVER", os.path.expanduser("~/github/watermarks-remover")),
                      "service", "scripts", "inspect_text.py")
    if not os.path.isfile(wm):
        return tell(f"watermark-strict: {rel} NIE sprawdzony - brak {wm}. Plik nie jest uznany za czysty; "
                    "sprawdz go recznie (skill watermark-check) albo zglos czlowiekowi.")
    proc = subprocess.run([sys.executable, wm, "--aggressive", "--strip-emoji-glue", "--json", path],
                          capture_output=True, text=True, timeout=25)
    try:
        report = json.loads(proc.stdout)
    except ValueError:
        return tell(f"watermark-strict: {rel} NIE sprawdzony - blad narzedzia (kod {proc.returncode}): "
                    f"{proc.stderr.strip()[:300]}")
    hits = report.get("hits") or []
    if not hits:
        return 0
    with open(path, encoding="utf-8", errors="surrogateescape") as f:
        text = f.read()
    lines = []
    for h in hits:
        offs = h.get("sample_offsets") or []
        where = ", ".join(f"linia {text.count(chr(10), 0, o) + 1}" for o in offs) or "pozycja nieznana"
        lines.append(f"  {h.get('label', h.get('codepoint'))} x{h.get('count', '?')}: {where}")
    return tell(f"watermark-strict: TRAFIENIE w pliku zrodlowym {rel} (skan scisly):\n" + "\n".join(lines) +
                "\nZatrzymaj prace i zglos czlowiekowi plik, linie i codepoint. Nie czysc pliku przez --in-place; "
                "naprawa punktowa wedlug skilla watermark-check.")


if __name__ == "__main__":
    sys.exit(main())
