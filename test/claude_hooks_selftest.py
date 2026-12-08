#!/usr/bin/env python3
"""Samotest hookow sesji agenta i scripts/pre-handoff.py (#665, etap B).

Hooki z `.claude/hooks` dzialaja tylko w sesjach agenta, nie w CI - ale ich logika jest kodem, ktory moze
zgnic tak samo jak proza, ktora zastapil. Ten test podaje kazdemu hookowi wejscie JSON w ksztalcie Claude
Code i sprawdza decyzje: przypadek czysty przechodzi, wstrzykniete naruszenie jest zatrzymane.

  claude_hooks_selftest.py <korzen repo>               B2 git-guard, B3 pre-handoff, B5 one-build-guard,
                                                       B6 session-context, B7 tool-count
  claude_hooks_selftest.py <korzen repo> --watermark   B1 watermark-strict; kod 77 (SKIP), gdy brak
                                                       watermarks-remover (tak jest w CI)

Kod 0 - wszystkie przypadki zgodne, 1 - rozbieznosc (lista na stdout).
"""

import json
import os
import shutil
import subprocess
import sys
import tempfile
import time

ROOT = os.path.realpath(sys.argv[1])
HOOKS = os.path.join(ROOT, ".claude/hooks")
PRE_HANDOFF = os.path.join(ROOT, "scripts/pre-handoff.py")
HYGIENE = os.path.join(ROOT, "scripts/hygiene-check.sh")
problems = []


def hook(name, payload, env=None):
    p = subprocess.run([sys.executable, os.path.join(HOOKS, name)], input=json.dumps(payload),
                       capture_output=True, text=True, env={**os.environ, **(env or {})}, timeout=60)
    return p.returncode, p.stdout, p.stderr


def expect(label, ok, detail=""):
    if not ok:
        problems.append(f"{label}: {detail}")


def decision(out):
    try:
        return json.loads(out).get("hookSpecificOutput", {}).get("permissionDecision", "")
    except ValueError:
        return "BLAD:" + out[:100]


def sh(cwd, *cmd):
    subprocess.run(cmd, cwd=cwd, check=True, capture_output=True)


def repo(path, branch):
    os.makedirs(path)
    sh(path, "git", "init", "-q", "-b", branch)
    sh(path, "git", "-c", "user.name=t", "-c", "user.email=t@t", "commit", "-q", "--allow-empty", "-m", "0")


# ---------------------------------------------------------------- B2 git-guard
def test_git_guard(tmp):
    proj, other = os.path.join(tmp, "proj"), os.path.join(tmp, "other")
    repo(proj, "dev/muro")
    repo(other, "dev/muro")  # inne repozytorium - hook sie nie wtraca
    env = {"CLAUDE_PROJECT_DIR": proj}

    def run(cmd, cwd=proj):
        return decision(hook("git-guard.py", {"tool_name": "Bash", "tool_input": {"command": cmd}, "cwd": cwd},
                             env)[1])

    cases = [
        ("git commit -m x", proj, "deny"),
        ("git push", proj, "deny"),
        ("git push origin", proj, "deny"),
        ("git push origin HEAD", proj, "deny"),
        ("git push origin dev/muro", proj, "deny"),
        ("git push --all origin", proj, "deny"),
        ("git push origin 'refs/heads/*:refs/heads/*'", proj, "deny"),
        ("git push origin --delete master", proj, "deny"),
        ("git push -u origin fix/x:refs/heads/fix/x", proj, ""),  # #669: rozstrzyga jawny cel
        ("git push -o ci.skip origin HEAD:fix/x", proj, ""),
        ("git push origin dev/muro:fix/x", proj, ""),
        (f"cd {proj} && git commit -am x", tmp, "deny"),
        (f"git -C {proj} commit -m x", tmp, "deny"),
        ("FOO=1 git commit -m x", proj, "deny"),
        ("git commit -m x", other, ""),
        (f"cd {other} && git commit -m x", proj, ""),
        ("git stash", proj, "deny"),
        ("git stash pop", proj, "deny"),
        ("git stash list", proj, ""),
        ("git stash show -p", proj, ""),
        ("git checkout master", proj, "ask"),
        ("git switch master", proj, "ask"),
        ("git checkout master -- plik.txt", proj, ""),
        ("git log --oneline -3 && git status", proj, ""),
        ('echo "git commit -m x"', proj, ""),
    ]
    for cmd, cwd, want in cases:
        got = run(cmd, cwd)
        expect(f"git-guard [{cmd}] cwd={os.path.basename(cwd)}", got == want, f"oczekiwano {want!r}, jest {got!r}")
    sh(proj, "git", "switch", "-q", "-c", "feature")
    for cmd, want in [("git commit -m x", ""), ("git push origin feature", "deny"), ("git push", "deny"),
                      ("git push origin feature:", "deny"), ("git push origin HEAD", "deny"),
                      ("git push origin HEAD:refs/heads/feature", ""), ("git push --delete origin feature", ""),
                      ("git push origin master", "deny"),
                      ("git push origin HEAD:master", "deny"), ("git push origin +HEAD:refs/heads/dev/muro", "deny")]:
        got = run(cmd)
        expect(f"git-guard na feature [{cmd}]", got == want, f"oczekiwano {want!r}, jest {got!r}")


# ---------------------------------------------------------------- B5 one-build-guard
def test_one_build_guard():
    def run(cmd):
        return decision(hook("one-build-guard.py", {"tool_name": "Bash", "tool_input": {"command": cmd}})[1])

    # Polecenia tylko do odczytu nie sa przebiegiem - bez decyzji niezaleznie od stanu maszyny.
    for cmd in ("ctest -N", "ninja -t targets all", "grep ctest CMakeLists.txt", "cmake --version",
                "git log --grep ninja", "ctest --show-only=json-v1"):
        got = run(cmd)
        expect(f"one-build-guard (odczyt) [{cmd}]", got == "", f"oczekiwano braku decyzji, jest {got!r}")
    # Biegnacy proces o nazwie ninja: kazde polecenie budowy/testu dostaje odmowe.
    fake = subprocess.Popen(["bash", "-c", "exec -a ninja sleep 60"])
    try:
        # Czekanie, az `ps` pokaze proces jako ninja (to samo zrodlo co hook - na Darwinie nie ma /proc);
        # inaczej opis tego, co widac (CI ARM 2026-12-07: hook nie widzial procesu, przyczyna nieustalona).
        seen, deadline = "", time.time() + 5
        while time.time() < deadline:
            p = subprocess.run(["ps", "-ww", "-o", "uid=,args=", "-p", str(fake.pid)], capture_output=True, text=True)
            seen = p.stdout.strip() or f"(ps: kod {p.returncode})"
            if seen.split()[:2] == [str(os.getuid()), "ninja"]:
                break
            time.sleep(0.05)
        else:
            expect("one-build-guard: falszywy proces ninja", False,
                   f"pid {fake.pid} ps={seen!r} uid={os.getuid()} poll={fake.poll()}")
        for cmd in ("ninja", "cd build/Debug && ninja test", "timeout 600 ctest -R x", "bash scripts/buildrdb.sh debug",
                    "cmake --build build/Debug", "env A=1 nice -n 5 ctest", "scripts/" + "ablation-floor.sh -R x"):
            got = run(cmd)
            expect(f"one-build-guard (zajete) [{cmd}]", got == "deny", f"oczekiwano 'deny', jest {got!r}")
    finally:
        fake.kill()
        fake.wait()


# ---------------------------------------------------------------- B6 session-context
def test_session_context(tmp):
    proj = os.path.join(tmp, "ctx")
    repo(proj, "feature-x")
    fake = os.path.join(tmp, "fake_gh.py")
    with open(fake, "w", encoding="ascii") as f:
        f.write("import os, sys\n"
                "mode = os.environ['FAKE_GH']\n"
                "if mode == 'fail': sys.exit(1)\n"
                "if sys.argv[1] == 'label': print('[DEV:BRANCH_WHEELS]' if mode == 'frozen' else '')\n"
                "elif mode == 'frozen': print('#445 epik')\n")
    gh = f"{sys.executable} {fake}"

    def run(mode):
        out = hook("session-context.py", {}, {"CLAUDE_PROJECT_DIR": proj, "RDB_HOOK_GH": gh, "FAKE_GH": mode})[1]
        try:
            return json.loads(out)["hookSpecificOutput"]["additionalContext"]
        except (ValueError, KeyError):
            return "BLAD:" + out[:100]

    ctx = run("none")
    expect("session-context czyste", "feature-x" in ctx and "czyste" in ctx and "brak otwartych" in ctx, ctx)
    expect("session-context zamrozenie", "MASTER ZAMROZONY" in run("frozen") and "#445" in run("frozen"),
           run("frozen"))
    expect("session-context bez gh", "NIE SPRAWDZONO" in run("fail"), run("fail"))
    with open(os.path.join(proj, "brudny.txt"), "w", encoding="ascii") as f:
        f.write("x\n")
    ctx = run("none")
    expect("session-context brudne drzewo", "NIE jest czyste" in ctx and "brudny.txt" in ctx, ctx)


# ---------------------------------------------------------------- B7 tool-count
def test_tool_count(tmp):
    env = {"RDB_HOOK_STATE_DIR": os.path.join(tmp, "count")}
    warned = []
    for n in range(1, 151):
        out = hook("tool-count.py", {"session_id": "s1", "tool_name": "Read"}, env)[1]
        if out.strip():
            warned.append(n)
        if n == 50:  # wywolanie subagenta nie liczy sie
            hook("tool-count.py", {"session_id": "s1", "agent_id": "a1", "tool_name": "Read"}, env)
    expect("tool-count progi", warned == [100, 150], f"ostrzezenia przy {warned}, oczekiwano [100, 150]")
    out = hook("tool-count.py", {"session_id": "s2", "tool_name": "Read"}, env)[1]
    expect("tool-count osobna sesja", out.strip() == "", out)


# ---------------------------------------------------------------- B3 pre-handoff
def test_pre_handoff(tmp):
    def report(*files):
        p = subprocess.run([sys.executable, PRE_HANDOFF, "--files", *files], capture_output=True, text=True, check=True)
        return p.stdout.splitlines()

    def required(*files):
        return {ln.split("  <-")[0].removeprefix("WYMAGANE").strip()[:12] for ln in report(*files)
                if ln.startswith("WYMAGANE")}

    suite = {"ninja test", "ninja test-v"}
    cases = [
        (["README.md"], set()),
        (["src/retractor/lib/compiler.cpp"], suite | {"ctest w buil", "ninja test_g", "floor ablacj", "wiazanie Pyt"}),
        (["src/embed/engine.cc"], suite | {"ctest w buil", "ninja test_g", "wiazanie Pyt"}),
        (["test/CMakeLists.txt"], suite | {"ctest w buil"}),
        (["test/UnitTest/test_expeval.cpp"], suite | {"ctest w buil"}),
        (["api/python/retractordb/__init__.py"], suite | {"wiazanie Pyt"}),
        ([".circleci/config.yml"], suite),
        ([".claude/hooks/git-guard.py"], suite),
        (["scripts/hygiene-check.sh"], suite),
        # Sciezka sklejona: literal w tym pliku sam bylby "odwolaniem z test/" i zmienialby wynik.
        (["scripts/" + "check-python.sh"], {"wiazanie Pyt"}),
    ]
    for files, want in cases:
        got = required(*files)
        expect(f"pre-handoff {files}", got == want, f"oczekiwano {sorted(want)}, jest {sorted(got)}")

    release = report("src/embed/engine.cc")
    expect("pre-handoff Release - zestaw jak w CI",
           any("ctest --test-dir build/Release/test -LE 'valgrind|api'" in ln for ln in release))
    expect("pre-handoff Release - API budowane i uruchamiane osobno",
           any("cmake --build build/Release --target test-api" in ln for ln in release))

    proj = os.path.join(tmp, "handoff")
    repo(proj, "topic")
    for subdir in ("scripts", "src", "test"):
        os.mkdir(os.path.join(proj, subdir))
    script = shutil.copy(PRE_HANDOFF, os.path.join(proj, "scripts"))
    helper = os.path.join(proj, "scripts", "example.sh")
    engine = os.path.join(proj, "src", "example.cpp")
    test = os.path.join(proj, "test", "example.sh")
    with open(helper, "w", encoding="utf-8") as f:
        f.write("echo changed\n")
    with open(engine, "w", encoding="utf-8") as f:
        f.write("#if RDB_OPT_EXAMPLE\nint value;\n#endif\n")
    with open(test, "w", encoding="utf-8") as f:
        f.write("bash scripts/example.sh\n")
    sh(proj, "git", "add", "src", "test", "scripts/example.sh")
    for path in (engine, test):
        with open(path, "w", encoding="utf-8") as f:
            f.write("\n")

    p = subprocess.run([sys.executable, script, "--staged"], capture_output=True, text=True, check=True)
    lines = p.stdout.splitlines()
    expect("pre-handoff --staged ablacja", any(ln.startswith("WYMAGANE   floor ablacji") for ln in lines), p.stdout)
    expect("pre-handoff --staged odwolywanie z testu",
           any(ln.startswith("WYMAGANE   ninja test  <-") and "scripts/example.sh" in ln for ln in lines), p.stdout)


# ---------------------------------------------------------------- B1 watermark-strict
def test_watermark(tmp):
    wm = os.path.join(os.environ.get("WATERMARKS_REMOVER", os.path.expanduser("~/github/watermarks-remover")),
                      "service", "scripts", "inspect_text.py")
    if not os.path.isfile(wm):
        print(f"SKIP: brak {wm}")
        sys.exit(77)
    proj = os.path.join(tmp, "wm")
    os.makedirs(os.path.join(proj, "scripts"))
    shutil.copy(HYGIENE, os.path.join(proj, "scripts"))
    env = {"CLAUDE_PROJECT_DIR": proj}

    def run(name, text, extra=None):
        path = os.path.join(proj, name)
        with open(path, "w", encoding="utf-8") as f:
            f.write(text)
        return hook("watermark-strict.py", {"tool_name": "Edit", "tool_input": {"file_path": path}, "cwd": proj},
                    {**env, **(extra or {})})

    rc, _, err = run("ok.cpp", "int a = 1; // komentarz z ą\n")
    expect("watermark czysty .cpp", rc == 0, err)
    rc, _, err = run("zw.cpp", "int a = 1;\nint b" + chr(0x200B) + " = 2;\n")
    expect("watermark U+200B w .cpp", rc == 2 and "U+200B" in err and "linia 2" in err, err)
    rc, _, err = run("cy.rql", "SELECT " + chr(0x0430) + " STREAM s FROM t\n")
    expect("watermark cyrylica w .rql", rc == 2 and "U+0430" in err and "linia 1" in err, err)
    rc, _, err = run("doc.md", "tekst" + chr(0x200B) + "\n")
    expect("watermark proza poza zakresem", rc == 0, err)
    rc, _, err = run("zw2.cpp", "int a;\n", {"WATERMARKS_REMOVER": os.path.join(tmp, "brak")})
    expect("watermark brak narzedzia", rc == 2 and "NIE sprawdzony" in err, err)


# ---------------------------------------------------------------- rejestracja w settings.json
def test_registration():
    """Kazdy hook z .claude/hooks jest wpiety w .claude/settings.json - wpis usuniety wylacza hook po cichu."""
    with open(os.path.join(ROOT, ".claude/settings.json"), encoding="utf-8") as f:
        hooks = json.load(f).get("hooks", {})
    commands = " ".join(h.get("command", "") for groups in hooks.values() for g in groups for h in g.get("hooks", []))
    for name in sorted(os.listdir(HOOKS)):
        if name.endswith((".py", ".sh")) and name != "cmdsplit.py":  # cmdsplit.py to modul, nie hook
            expect(f"rejestracja {name}", f"/.claude/hooks/{name}" in commands, "brak w .claude/settings.json")


def main():
    with tempfile.TemporaryDirectory() as tmp:
        if "--watermark" in sys.argv[2:]:
            test_watermark(tmp)
        else:
            test_registration()
            test_git_guard(tmp)
            test_one_build_guard()
            test_session_context(tmp)
            test_tool_count(tmp)
            test_pre_handoff(tmp)
    for p in problems:
        print("BLAD", p)
    print("OK" if not problems else f"{len(problems)} rozbieznosci")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
