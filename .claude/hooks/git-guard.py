#!/usr/bin/env python3
# PreToolUse (Bash): reguly gita z CLAUDE.md (*Commits, push and CI*) wymuszone kodem (#665, B2).
#   - `git commit` na `dev/muro` i `master` - odmowa (tam commituje tylko czlowiek);
#   - `git push` z celem `dev/muro` albo `master` - odmowa (tam pushuje tylko czlowiek, `master` dostaje zmiany
#     wylacznie przez pull request). O odmowie decyduje galaz docelowa, nie biezaca: push bez refspecu i `HEAD`
#     bez `:` ida do galezi o nazwie biezacej, `--all`, `--mirror` i refspec z `*` - zawsze odmowa (#669);
#   - `git stash` - odmowa poza `list` i `show` (w repozytorium bywa cudzy schowek, ktory `pop` zdejmie);
#   - przelaczenie na `master` (`git checkout master`, `git switch master`) - pytanie do czlowieka.
# Hook dotyczy tylko tego repozytorium (takze jego worktree): katalog polecenia wyznacza `cd X` przed `git`
# i `git -C X`. Repozytoria siostrzane maja wlasne zgody (np. rdb-experiment, rdb-binaries).
# Polecenia zagniezdzone (`bash -c "..."`, `$(...)`) nie sa rozbierane.
# Wejscie: JSON na stdin. Wyjscie: {} (bez decyzji) albo decyzja deny/ask.
import json
import os
import subprocess
import sys

from cmdsplit import simple_commands

PROTECTED = ("dev/muro", "master")
# Opcje globalne gita z argumentem w osobnym slowie.
GIT_OPTS_WITH_ARG = {"-C", "-c", "--git-dir", "--work-tree", "--namespace", "--exec-path"}
# Opcje `git push` z argumentem w osobnym slowie.
PUSH_OPTS_WITH_ARG = {"-o", "--push-option", "--repo", "--receive-pack", "--exec"}


def emit(decision: str = "", reason: str = "") -> int:
    if not decision:
        print("{}")
    else:
        out = {"hookEventName": "PreToolUse", "permissionDecision": decision, "permissionDecisionReason": reason}
        print(json.dumps({"hookSpecificOutput": out}))
    return 0


def git(d: str, *args: str) -> str:
    p = subprocess.run(["git", "-C", d, *args], capture_output=True, text=True, timeout=5)
    return p.stdout.strip() if p.returncode == 0 else ""


def common_dir(d: str) -> str:
    c = git(d, "rev-parse", "--path-format=absolute", "--git-common-dir")
    return os.path.realpath(c) if c else ""


def push_targets(args: list[str], branch: str) -> list[str]:
    """Galezie docelowe `git push`; "*" oznacza cel nieustalony albo wiele galezi naraz."""
    pos, repo_opt, k = [], False, 0
    while k < len(args):
        a = args[k]
        if a == "--":
            pos += args[k + 1:]
            break
        if a in ("--all", "--mirror", "--branches"):
            return ["*"]
        if a.startswith("--repo"):
            repo_opt = True
        if a.startswith("-"):
            k += 2 if a in PUSH_OPTS_WITH_ARG else 1
            continue
        pos.append(a)
        k += 1
    refspecs = pos if repo_opt else pos[1:]
    if not refspecs:
        return [branch or "*"]
    out = []
    for r in refspecs:
        r = r.removeprefix("+")
        src, colon, dst = r.partition(":")
        dst = dst if colon else (branch if src in ("HEAD", "@") else src)
        if "*" in dst:
            return ["*"]
        out.append(dst.removeprefix("refs/heads/"))
    return out


def check(cmd: str, cwd: str, project: str) -> tuple[str, str]:
    try:
        cmds = simple_commands(cmd)
    except ValueError:
        return "", ""
    own = common_dir(project)
    if not own:
        return "", ""
    d = cwd
    for seg in cmds:
        if seg[0] == "cd":
            target = seg[1] if len(seg) > 1 else os.path.expanduser("~")
            d = os.path.join(d, os.path.expanduser(target))
            continue
        if os.path.basename(seg[0]) != "git":
            continue
        gd, j = d, 1
        while j < len(seg) and seg[j].startswith("-"):
            if seg[j] == "-C" and j + 1 < len(seg):
                gd = os.path.join(gd, os.path.expanduser(seg[j + 1]))
            j += 2 if seg[j] in GIT_OPTS_WITH_ARG else 1
        if j >= len(seg):
            continue
        sub, args = seg[j], seg[j + 1:]
        if sub not in ("commit", "push", "stash", "checkout", "switch"):
            continue
        if not os.path.isdir(gd) or common_dir(gd) != own:
            continue
        if sub == "commit":
            branch = git(gd, "branch", "--show-current")
            if branch in PROTECTED:
                return "deny", (f"git commit na galezi {branch} jest zastrzezony dla czlowieka (CLAUDE.md, *Commits, "
                                "push and CI*). Oddaj diff do przegladu; commit wykonuje czlowiek.")
        elif sub == "push":
            branch = git(gd, "branch", "--show-current")
            for dst in push_targets(args, branch):
                if dst == "*":
                    return "deny", ("git push bez jednoznacznej galezi docelowej (--all, --mirror, refspec z *, "
                                    "odlaczony HEAD) moze trafic w master/dev/muro - zastrzezony dla czlowieka. "
                                    "Podaj galaz docelowa jawnie.")
                if dst in PROTECTED:
                    return "deny", (f"git push do {dst} jest zastrzezony dla czlowieka (CLAUDE.md, *Commits, push "
                                    "and CI*; master tylko przez pull request).")
        elif sub == "stash":
            if not args or args[0] not in ("list", "show"):
                return "deny", ("git stash poza `list`/`show` jest zabroniony: w repozytorium bywa cudzy schowek, "
                                "ktory `git stash pop` zdejmie. Zmiany odloz jako patch (git diff > plik) w scratchpadzie.")
        else:
            if "--" in args:
                continue  # przywrocenie plikow, nie przelaczenie galezi
            if "master" in (a for a in args if not a.startswith("-")):
                return "ask", "Przelaczenie na master tylko na wyrazna prosbe czlowieka (CLAUDE.md)."
    return "", ""


def main() -> int:
    try:
        data = json.load(sys.stdin)
    except ValueError:
        return emit()
    if data.get("tool_name") != "Bash":
        return emit()
    cmd = (data.get("tool_input") or {}).get("command")
    if not isinstance(cmd, str) or "git" not in cmd:
        return emit()
    project = os.environ.get("CLAUDE_PROJECT_DIR") or data.get("cwd") or os.getcwd()
    cwd = data.get("cwd") or project
    try:
        return emit(*check(cmd, cwd, project))
    except (OSError, subprocess.SubprocessError):
        return emit()


if __name__ == "__main__":
    sys.exit(main())
