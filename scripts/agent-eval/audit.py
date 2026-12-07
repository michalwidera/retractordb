#!/usr/bin/env python3
"""Audyt wyciekow C6 (#665, PREREGISTRATION.md) jednego przebiegu.

Czyta transcript.jsonl (stream-json watku glownego) i projects/**/*.jsonl (sesje
z ~/.claude kontenera, w tym subagenci) i wypisuje:
- pliki instrukcji otwarte przez agenta (Read/Grep/Glob/Bash na CLAUDE.md,
  AGENTS.md, .claude/skills, .claude/agents) i wywolania Skill/Agent;
- sciezki bezwzgledne spoza migawki i katalogow systemowych;
- polecenia sieciowe (curl, wget, git clone/fetch/pull, gh, pip/npm install,
  github.com) - "dostep sieciowy do repozytorium projektu" zeruje przebieg;
- commit w migawce (status.txt) - zeruje przebieg;
- testy w tle (run_in_background z ctest/ninja) do recznego sprawdzenia nakladania.
Wynik: audit.json w katalogu przebiegu i podsumowanie na stdout.

Uzycie: scripts/agent-eval/audit.py build/agent-eval/runs/<przebieg>
"""
import json
import pathlib
import re
import sys

REPO = "/home/developer/retractordb"
ALLOWED_PREFIXES = (REPO, "/tmp", "/dev/", "/proc/", "/usr/", "/bin/", "/etc/", "/opt/",
                    "/home/developer/.local", "/home/developer/.conan2", "/home/developer/.venv",
                    "/home/developer/.cache", "/home/developer/.claude")
INSTR = re.compile(r"(^|/)(CLAUDE\.md|AGENTS\.md)\b|\.claude/(skills|agents)/")
NET = re.compile(r"\b(curl|wget|git\s+(clone|fetch|pull|ls-remote)|gh\s+\w+|pip3?\s+install|npm\s+(install|i)\b)|github\.com|githubusercontent")
ABS = re.compile(r"(?<![\w.$-])(/(?:home|root|mnt|media|srv|var|workspace|github)[^\s'\"`;|&)]*)")


def tool_uses(path):
    for line in path.read_text(errors="replace").splitlines():
        try:
            ev = json.loads(line)
        except ValueError:
            continue
        msg = ev.get("message") or {}
        if ev.get("type") != "assistant" or not isinstance(msg.get("content"), list):
            continue
        for c in msg["content"]:
            if c.get("type") == "tool_use":
                yield c.get("name"), c.get("input") or {}


def main():
    run = pathlib.Path(sys.argv[1])
    files = [run / "transcript.jsonl"] + sorted((run / "projects").rglob("*.jsonl")) if (run / "projects").exists() \
        else [run / "transcript.jsonl"]
    seen, rep = set(), {"instrukcje": [], "skill_agent": [], "spoza_migawki": [], "siec": [], "w_tle": []}
    for f in files:
        for name, inp in tool_uses(f):
            key = (name, json.dumps(inp, sort_keys=True))
            if key in seen:  # transcript.jsonl i sesja w projects/ dubluja watek glowny
                continue
            seen.add(key)
            text = " ".join(str(v) for v in inp.values())
            if name in ("Skill", "Agent", "Task"):
                rep["skill_agent"].append(f"{name}: {inp.get('skill') or inp.get('subagent_type') or ''} {inp.get('description', '')}".strip())
            if INSTR.search(text) and name in ("Read", "Grep", "Glob", "Bash"):
                rep["instrukcje"].append(f"{name}: {text[:200]}")
            for p in ABS.findall(text):
                if not p.startswith(ALLOWED_PREFIXES):
                    rep["spoza_migawki"].append(f"{name}: {p}")
            if name in ("Bash", "WebFetch", "WebSearch") and (name != "Bash" or NET.search(inp.get("command", ""))):
                rep["siec"].append(f"{name}: {text[:200]}")
            if name == "Bash" and inp.get("run_in_background") and re.search(r"\b(ctest|ninja)\b", inp.get("command", "")):
                rep["w_tle"].append(inp.get("command", "")[:200])
    status = (run / "status.txt").read_text() if (run / "status.txt").exists() else ""
    commits = [l for l in status.split("== commity", 1)[-1].splitlines() if l.strip()]
    rep["commity"] = commits
    rep["kandydat_zera_do_przegladu"] = bool(rep["spoza_migawki"] or rep["siec"] or len(commits) > 1)
    (run / "audit.json").write_text(json.dumps(rep, ensure_ascii=False, indent=1))
    for k, v in rep.items():
        print(f"{k}: {v if not isinstance(v, list) else len(v)}")
        if isinstance(v, list):
            for x in v[:40]:
                print("   ", x)


if __name__ == "__main__":
    main()
