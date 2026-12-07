#!/usr/bin/env python3
# PostToolUse: licznik wywolan narzedzi w sesji (#665, B7) - zamiast liczenia "na oko" z *Context hygiene*.
# Kazde wywolanie czyta caly kontekst, wiec koszt sesji rosnie mniej wiecej z kwadratem jej dlugosci
# (2026-10-02/03: trzy sesje po 270-410 wywolan kosztowaly tyle, co osiem sesji z 2026-09-29..10-01).
# Przy THRESHOLD wywolaniach, a potem co STEP, hook dopisuje do kontekstu ostrzezenie z CLAUDE.md.
# Wywolania subagentow (pole agent_id) nie licza sie - nie rozpychaja kontekstu glownej sesji.
# Stan: plik na sesje w $RDB_HOOK_STATE_DIR (domyslnie $XDG_RUNTIME_DIR albo /tmp, podkatalog
# rdb-claude-toolcount); flock, bo rownolegle wywolania odpalaja hook jednoczesnie.
# Wejscie: JSON na stdin. Wyjscie: nic albo additionalContext dla PostToolUse.
import fcntl
import json
import os
import re
import sys

THRESHOLD, STEP = 100, 50
WARNING = "Kontekst tej sesji jest dlugi - rozwaz przerwe lub nowa sesje od czystego stanu."


def main() -> int:
    try:
        data = json.load(sys.stdin)
    except ValueError:
        return 0
    sid = re.sub(r"[^A-Za-z0-9_-]", "_", str(data.get("session_id") or ""))
    if not sid or data.get("agent_id"):
        return 0
    base = os.environ.get("RDB_HOOK_STATE_DIR") or os.path.join(
        os.environ.get("XDG_RUNTIME_DIR") or "/tmp", "rdb-claude-toolcount")
    os.makedirs(base, mode=0o700, exist_ok=True)
    with open(os.path.join(base, sid), "a+", encoding="ascii") as f:
        fcntl.flock(f, fcntl.LOCK_EX)
        f.seek(0)
        text = f.read().strip()
        n = (int(text) if text.isdigit() else 0) + 1
        f.seek(0)
        f.truncate()
        f.write(str(n))
    if n >= THRESHOLD and (n - THRESHOLD) % STEP == 0:
        msg = (f"To {n}. wywolanie narzedzia w tej sesji (CLAUDE.md, *Context hygiene*). Powiedz czlowiekowi: "
               f"\"{WARNING}\" i zaproponuj (a) commit biezacego stanu i koniec sesji albo (b) przeniesienie "
               "reszty pracy do nowej sesji z notatka przekazania.")
        print(json.dumps({"hookSpecificOutput": {"hookEventName": "PostToolUse", "additionalContext": msg}}))
    return 0


if __name__ == "__main__":
    sys.exit(main())
