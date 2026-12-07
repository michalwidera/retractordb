#!/usr/bin/env python3
# PreToolUse (Bash): jeden build albo test naraz na maszynie (#665, B5, wariant a).
# Wszystkie katalogi build/<cfg> dziela ~/.local/bin i pule RDB_NAMESPACE, wiec dwa przebiegi naraz psuja sie
# nawzajem takze w roznych katalogach: w sesji #269 (2026-10-03) Debug rownolegle z Release testowal binarki
# Release, a w #374 ctest obok biegnacego `ninja test-valgrind` zderzyl sie w puli nazw. Tekst reguly nie
# wystarczyl, dlatego odmowa zapada tutaj: polecenie, ktore buduje, instaluje albo testuje, nie startuje, gdy
# u tego samego uzytkownika juz dziala ninja, ctest, cmake albo skrypt budowy/testu.
# Hook widzi tylko polecenia narzedzia Bash (sesja i jej subagenci); IDE ani terminala czlowieka nie zatrzyma,
# ale ich przebieg zauwazy i odmowi startu obok niego.
# Wejscie: JSON na stdin. Wyjscie: {} (bez decyzji) albo deny.
import json
import os
import sys

from cmdsplit import simple_commands

TOOLS = {"ninja", "ctest", "cmake"}
WRAPPERS = {"time", "nice", "nohup", "setsid", "timeout", "exec", "env", "stdbuf"}
SCRIPTS = {"buildrdb.sh", "ablation-floor.sh", "test-ci.sh", "check-python.sh", "macos-build.sh"}
# Wywolania tylko do odczytu - nic nie buduja i nie uruchamiaja testow.
READ_ONLY = {"ninja": {"-t", "--version", "-h", "--help", "-n"},
             "ctest": {"-N", "--show-only", "--version", "--help", "--print-labels"},
             "cmake": {"--version", "--help", "-E", "--system-information", "-P", "--find-package"}}


def launches(cmd: str) -> bool:
    try:
        cmds = simple_commands(cmd)
    except ValueError:
        return False
    for words in cmds:
        while words and os.path.basename(words[0]) in WRAPPERS:
            words = words[1:]
            while words and (words[0].startswith("-") or words[0][:1].isdigit() or "=" in words[0]):
                words = words[1:]  # opcje, czas dla timeout, przypisania dla env
        if not words:
            continue
        name = os.path.basename(words[0])
        if name in ("bash", "sh", "python3") and len(words) > 1:
            name = os.path.basename(words[1])
        if name in SCRIPTS:
            return True
        if name in TOOLS and not any(w.split("=")[0] in READ_ONLY[name] for w in words[1:]):
            return True
    return False


def running() -> str:
    """Opis pierwszego biegnacego procesu budowy/testu tego uzytkownika albo pusty napis.

    Przodkowie hooka sie nie licza (pod ctest samotest ma za przodka sam ctest)."""
    uid, skip, pid = os.getuid(), set(), os.getpid()
    while pid > 1 and pid not in skip:
        skip.add(pid)
        try:
            with open(f"/proc/{pid}/stat", encoding="ascii", errors="replace") as f:
                pid = int(f.read().rsplit(")", 1)[1].split()[1])
        except (OSError, ValueError, IndexError):
            break
    for pid in os.listdir("/proc"):
        if not pid.isdigit() or int(pid) in skip:
            continue
        try:
            if os.stat(f"/proc/{pid}").st_uid != uid:
                continue
            with open(f"/proc/{pid}/cmdline", "rb") as f:
                args = [a.decode("utf-8", "replace") for a in f.read().split(b"\0") if a]
        except OSError:
            continue
        if not args:
            continue
        names = [os.path.basename(a) for a in args[:2]]
        hit = names[0] in TOOLS and not any(a.split("=")[0] in READ_ONLY[names[0]] for a in args[1:])
        hit = hit or any(n in SCRIPTS for n in names)
        if hit:
            return f"PID {pid}: {' '.join(args)[:200]}"
    return ""


def main() -> int:
    try:
        data = json.load(sys.stdin)
    except ValueError:
        print("{}")
        return 0
    cmd = (data.get("tool_input") or {}).get("command") if data.get("tool_name") == "Bash" else None
    busy = running() if isinstance(cmd, str) and launches(cmd) else ""
    if not busy:
        print("{}")
        return 0
    reason = (f"Juz biegnie build/test ({busy}). Jeden build albo test naraz na maszynie: katalogi build dziela "
              "~/.local/bin i pule RDB_NAMESPACE. Poczekaj na jego koniec (powiadomienie o zadaniu w tle); "
              "jesli to proces czlowieka albo IDE, zapytaj czlowieka.")
    out = {"hookEventName": "PreToolUse", "permissionDecision": "deny", "permissionDecisionReason": reason}
    print(json.dumps({"hookSpecificOutput": out}))
    return 0


if __name__ == "__main__":
    sys.exit(main())
