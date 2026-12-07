#!/usr/bin/env python3
# SessionStart: stan, od ktorego sesja zaczyna (#665, B6) - zamiast reguly "na starcie git status" w prozie.
#   - galaz i `git status --short` (sesja nie zaczyna nowego tematu na cudzych, niezacommitowanych zmianach);
#   - otwarte issue z etykieta [DEV:BRANCH_*]: dopoki choc jedno jest otwarte, master jest zamrozony,
#     a galezie poboczne startuja z galezi deweloperskiej epiku (CLAUDE.md, *Commits, push and CI*).
# Bez sieci albo bez `gh` stan zamrozenia jest "nie sprawdzono", nigdy "brak". RDB_HOOK_GH podmienia
# polecenie gh (samotest).
# Wejscie: JSON na stdin (nieuzywany). Wyjscie: additionalContext dla SessionStart.
import json
import os
import shlex
import subprocess
import sys

MAX_STATUS = 20


def run(args: list[str], cwd: str, timeout: float) -> tuple[int, str]:
    try:
        p = subprocess.run(args, cwd=cwd, capture_output=True, text=True, timeout=timeout)
    except (OSError, subprocess.SubprocessError):
        return -1, ""
    return p.returncode, p.stdout


def freeze(root: str) -> str:
    gh = shlex.split(os.environ.get("RDB_HOOK_GH", "gh"))
    rc, out = run(gh + ["label", "list", "--search", "DEV:BRANCH", "--json", "name", "--jq", ".[].name"], root, 5)
    if rc != 0:
        return "Zamrozenie master ([DEV:BRANCH_*]): NIE SPRAWDZONO (gh niedostepne albo brak sieci)."
    labels = [n for n in out.split("\n") if n.startswith("[DEV:BRANCH")]
    found = []
    for name in labels:
        rc, out = run(gh + ["issue", "list", "--state", "open", "--label", name, "--json", "number,title",
                            "--jq", '.[] | "#\\(.number) \\(.title)"'], root, 5)
        if rc != 0:
            return "Zamrozenie master ([DEV:BRANCH_*]): NIE SPRAWDZONO (blad gh issue list)."
        found += [f"{name} {line}" for line in out.split("\n") if line]
    if not found:
        return "Zamrozenie master: brak otwartych issue z etykieta [DEV:BRANCH_*]."
    return ("MASTER ZAMROZONY - otwarte issue z etykieta [DEV:BRANCH_*]: " + "; ".join(found) +
            ". Galezie poboczne startuja z galezi deweloperskiej epiku, nie z master.")


def main() -> int:
    root = os.environ.get("CLAUDE_PROJECT_DIR") or os.getcwd()
    _, branch = run(["git", "branch", "--show-current"], root, 5)
    rc, status = run(["git", "status", "--short"], root, 10)
    lines = [ln for ln in status.split("\n") if ln]
    if rc != 0:
        state = "git status: blad."
    elif not lines:
        state = "Drzewo robocze czyste."
    else:
        more = f"\n  ... i {len(lines) - MAX_STATUS} wiecej" if len(lines) > MAX_STATUS else ""
        state = (f"Drzewo robocze NIE jest czyste ({len(lines)} pozycji) - nie zaczynaj nowego tematu na tych "
                 "zmianach; ustal z czlowiekiem, czyje sa:\n  " + "\n  ".join(lines[:MAX_STATUS]) + more)
    msg = f"Galaz: {branch.strip() or '(odlaczony HEAD)'}. {state}\n{freeze(root)}"
    print(json.dumps({"hookSpecificOutput": {"hookEventName": "SessionStart", "additionalContext": msg}}))
    return 0


if __name__ == "__main__":
    sys.exit(main())
