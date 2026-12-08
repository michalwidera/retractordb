#!/usr/bin/env python3
"""Straznik odwzorowania jobow CircleCI w scripts/test-ci.sh (#665, etap A4).

`scripts/test-ci.sh` odtwarza joby z `.circleci/config.yml` w kontenerze, zeby czerwony CI dalo sie
zbadac lokalnie. Zrodlem prawdy jest config.yml, a kazdy profil skryptu jest jego recznym
odwzorowaniem - zmiana joba bez zmiany profilu daje lokalny przebieg, ktory sprawdza cos innego niz
CI, i nikt tego nie widzi. Przyklad sprzed tego straznika: katalog roboczy bramki przeniesiono pod
CMAKE_BINARY_DIR, a config.yml i test-ci.sh archiwizowaly dalej dwie rozne, nieistniejace sciezki.

Straznik rozwija joby z config.yml (komendy z parametrami, `when`/`unless`, parametry instancji
w workflow) i porownuje je z profilami:

  1. pokrycie - kazda instancja joba w kazdym workflow jest odwzorowana przez profil (PROFILES)
     albo stoi w NOT_MIRRORED z powodem; lista profili w skrypcie jest rowna PROFILES;
  2. executor - obraz, resource_class (limity --cpus/--memory) i katalog roboczy;
  3. kroki - nazwy krokow `run` w jobie i wywolania `step "..."` w profilu, w obie strony
     (kroki tylko dla CI, jak check-skipci, pomijane);
  4. polecenia - flagi `-D`, `-s build_type=`, `--build`, `--parallel N`, `-j N`, `--target`,
     `K6_BUILD_JOBS=` oraz cale wywolania `ctest`, w obie strony; `$(nproc)` z CI odpowiada
     default_ctest_jobs skryptu (nproc w kontenerze podaje rdzenie hosta, opis w test-ci.sh);
  5. srodowisko i artefakty - `environment` executora i joba oraz sciezki `store_artifacts` sa
     w profilu (w jedna strone: kod skryptu po stronie hosta jest wspolny dla profili).

Kod profilu to galaz `case "$profile"` w heredocu INSIDE i funkcje, ktore z niej wola (z
argumentami pozycyjnymi wstawionymi w miejsce `local x="$1"`), plus kod po stronie hosta; bloki
`if ... "$profile" = "inny" ...` sa pomijane. Zmienne profilu ($build_type, $work_dir, ...) sa
podstawione wartosciami z funkcji profile_* skryptu.

Samotest potwierdza zielony wynik: kilka zmian config.yml w pamieci, kazda musi dac nowy problem.
Biegnie po kontroli, bo na drzewie juz niezgodnym mutacja moze nie miec czego zepsuc.

Uzycie:
  ci_mirror_guard.py <katalog zrodel>
"""

from __future__ import annotations

import copy
import re
import sys
from pathlib import Path

try:
    import yaml
except ImportError:
    yaml = None

# profil -> instancje (workflow, nazwa instancji), ktore odwzorowuje.
PROFILES = {
    "commit": [("commit", "build-debug-ninja-mydocker")],
    "nightly-debug": [("manual-nightly-full", "build-debug-ninja-mydocker")],
    "nightly-sanitize": [("manual-nightly-full", "build-debug-sanitize-mydocker")],
    "release": [("manual-nightly-full", "build-release-ninja-mydocker")],
    "make-build": [("manual-make-build", "build-release")],
    "ablation-all-off": [("manual-nightly-full", "ablation-all-off"), ("manual-ablation", "ablation-all-off")],
    "ablation-probe-on": [("manual-nightly-full", "ablation-probe-on"), ("manual-ablation", "ablation-probe-on")],
    "gate": [("manual-nightly-full", "research-gate"), ("research-gate-only", "research-gate")],
}

# Instancje celowo bez profilu. Powody ARM i macOS stoja przy profile_image w test-ci.sh.
NOT_MIRRORED = {
    ("manual-arm", "build-ARM"): "executor machine arm64 - w dockerze na x86 tylko qemu",
    ("manual-make-build", "build-ARM"): "executor machine arm64 - w dockerze na x86 tylko qemu",
    ("manual-macos", "build-debug-macos"): "executor macOS - nie ma obrazu dockerowego",
    ("manual-ablation", "ablation-no-dedup"): "wariant jednoczynnikowy; profile ablacji to all-off i probe-on",
    ("manual-ablation", "ablation-no-share"): "wariant jednoczynnikowy; profile ablacji to all-off i probe-on",
    ("manual-ablation", "ablation-no-commutative"): "wariant jednoczynnikowy; profile ablacji to all-off i probe-on",
    ("manual-ablation", "ablation-no-factor"): "wariant jednoczynnikowy; profile ablacji to all-off i probe-on",
    ("manual-ablation", "ablation-no-simplify"): "wariant jednoczynnikowy; profile ablacji to all-off i probe-on",
}

# Komendy, ktore maja sens tylko w CI (pomijanie commita z [skipci], cache CircleCI).
CI_ONLY_COMMANDS = {"check-skipci", "ccache-restore"}
# resource_class -> (--cpus, --memory) kontenera.
RESOURCE_CLASSES = {"large": ("4", "8g")}

TOKEN_RE = re.compile(r"-D[A-Za-z0-9_]+=\S+|-s build_type=\S+|--build \w+|--parallel \d+|(?<!\S)-j \d+|"
                      r"--target \S+|K6_BUILD_JOBS=\d+")
CTEST_RE = re.compile(r"\bctest -j .*?--output-junit \S+")
PARAM_RE = re.compile(r"<<\s*parameters\.(\w+)\s*>>")


# ---------------------------------------------------------------- config.yml

def subst(text, params: dict) -> str:
    def one(m):
        v = params[m.group(1)]
        return ("true" if v else "false") if isinstance(v, bool) else str(v)
    return PARAM_RE.sub(one, str(text))


def defaults(spec: dict | None) -> dict:
    return {k: v.get("default") for k, v in ((spec or {}).get("parameters") or {}).items()}


def expand(steps: list, params: dict, commands: dict, out: dict) -> None:
    for step in steps or []:
        key, arg = (step, None) if isinstance(step, str) else next(iter(step.items()))
        if key in CI_ONLY_COMMANDS:
            continue
        if key in commands:
            inner = defaults(commands[key])
            inner.update({k: subst(v, params) for k, v in (arg or {}).items()})
            expand(commands[key]["steps"], inner, commands, out)
        elif key == "run":
            if isinstance(arg, str):
                arg = {"command": arg}
            command = subst(arg["command"], params)
            out["steps"].append(subst(arg.get("name", command.splitlines()[0]), params))
            out["commands"].append(command)
        elif key in ("when", "unless"):
            if (subst(arg["condition"], params).strip().lower() == "true") == (key == "when"):
                expand(arg["steps"], params, commands, out)
        elif key == "store_artifacts":
            out["artifacts"].append(subst(arg["path"], params))


def instances(cfg: dict) -> dict:
    """(workflow, nazwa instancji) -> rozwiniety job."""
    result = {}
    for wf_name, wf in cfg["workflows"].items():
        if not isinstance(wf, dict):
            continue
        for item in wf.get("jobs", []):
            job_name, args = (item, {}) if isinstance(item, str) else next(iter(item.items()))
            args = args or {}
            job = cfg["jobs"][job_name]
            params = defaults(job)
            params.update({k: v for k, v in args.items() if k not in ("name", "requires", "filters", "context")})
            executor = cfg["executors"].get(job.get("executor"), {})
            docker = (executor.get("docker") or [{}])[0]
            out = {"job": job_name, "steps": [], "commands": [], "artifacts": [],
                   "image": docker.get("image"), "resource_class": executor.get("resource_class"),
                   "working_directory": job.get("working_directory"),
                   "environment": {**(docker.get("environment") or {}), **(job.get("environment") or {})}}
            expand(job["steps"], params, cfg.get("commands", {}), out)
            result[(wf_name, args.get("name", job_name))] = out
    return result


# ---------------------------------------------------------------- test-ci.sh

class Script:
    def __init__(self, text: str):
        head, rest = text.split("<< 'INSIDE'", 1)
        inside, tail = rest.split("\nINSIDE\n", 1)
        self.host = head + tail
        self.vars = dict(re.findall(r'^(\w+)="([^"$]*)"$', self.host, re.M))
        self.names = re.search(r"^profile_names=\(([^)]*)\)", self.host, re.M).group(1).split()
        self.functions = {m.group(1): m.group(0) for m in re.finditer(r"^(\w+)\(\) \{\n.*?^\}$", inside, re.M | re.S)}
        case = inside.split('case "$profile" in', 1)[1]
        self.branches = {}
        for m in re.finditer(r"^    ([\w|-]+)\)\n(.*?)^        ;;$", case, re.M | re.S):
            for name in m.group(1).split("|"):
                self.branches[name] = m.group(2)

    def lookup(self, function: str, profile: str) -> str:
        body = re.search(rf"^{function}\(\) \{{\n(.*?)^\}}$", self.host, re.M | re.S).group(1)
        for pattern, value in re.findall(r"^\s*([\w|*-]+)\)\s*echo \"([^\"]*)\"", body, re.M):
            if pattern == "*" or profile in pattern.split("|"):
                return re.sub(r"\$(\w+)", lambda m: self.vars.get(m.group(1), m.group(0)), value)
        raise KeyError(f"{function}: brak wartosci dla profilu {profile}")

    def inside_code(self, profile: str) -> str:
        branch = only_profile(self.branches[profile], profile)
        parts, seen, queue = [branch], set(), [branch]
        while queue:
            text = queue.pop()
            for name, body in self.functions.items():
                for call in re.finditer(rf"^\s*{name}\b([^\n|]*)", text, re.M):
                    key = (name, call.group(1).strip())
                    if key in seen or call.start() == text.find(f"{name}() {{"):
                        continue
                    seen.add(key)
                    bound = bind_positional(body, call.group(1).split())
                    parts.append(bound)
                    queue.append(bound)
        return "\n".join(parts)


def only_profile(text: str, profile: str) -> str:
    """Usuwa bloki `if ... "$profile" = "x" ...; then ... fi` dla innych profili (i `!=` dla tego)."""
    lines, out, skip = text.splitlines(), [], None
    for line in lines:
        indent = len(line) - len(line.lstrip())
        if skip is not None:
            if indent == skip and line.strip() == "fi":
                skip = None
            continue
        m = re.search(r'^\s*if .*"\$profile" (!?=) "([\w-]+)"', line)
        if m and ((m.group(1) == "=") != (m.group(2) == profile)):
            skip = indent
            continue
        out.append(line)
    return "\n".join(out)


def bind_positional(body: str, args: list[str]) -> str:
    m = re.search(r"^\s*local ((?:\w+=\"\$\d\"\s*)+)$", body, re.M)
    if not m:
        return body
    for name, index in re.findall(r'(\w+)="\$(\d)"', m.group(1)):
        if int(index) <= len(args):
            body = re.sub(rf"\$\{{?{name}\}}?(?!\w)", args[int(index) - 1], body)
    return body


def normalize(text: str, binding: dict) -> str:
    for name, value in binding.items():
        text = re.sub(rf"\$\{{?{name}\}}?(?!\w)", lambda _: value, text)
    text = text.replace('"', "").replace("\\$", "$")
    return re.sub(r"[ \t]+", " ", text)


# ---------------------------------------------------------------- porownanie

def check(cfg: dict, script_text: str) -> list[str]:
    script = Script(script_text)
    jobs = instances(cfg)
    problems = []

    mirrored = {inst: p for p, insts in PROFILES.items() for inst in insts}
    for inst in jobs:
        if inst not in mirrored and inst not in NOT_MIRRORED:
            problems.append(f"{inst[0]}/{inst[1]}: instancja joba bez profilu w test-ci.sh - dodaj profil "
                            "albo wpisz ja do NOT_MIRRORED z powodem")
    for inst in list(mirrored) + list(NOT_MIRRORED):
        if inst not in jobs:
            problems.append(f"{inst[0]}/{inst[1]}: nie ma takiej instancji w config.yml - popraw PROFILES/NOT_MIRRORED")
    if sorted(script.names) != sorted(PROFILES):
        problems.append(f"profile_names w test-ci.sh {script.names} != PROFILES straznika {sorted(PROFILES)}")
    if sorted(script.branches) != sorted(PROFILES):
        problems.append(f"galezie case w test-ci.sh {sorted(script.branches)} != PROFILES straznika {sorted(PROFILES)}")

    for profile, insts in PROFILES.items():
        if profile not in script.names or profile not in script.branches:
            continue
        p = f"profil {profile}"
        binding = {"build_type": script.lookup("profile_build_type", profile),
                   "build_tool": script.lookup("profile_build_tool", profile),
                   "work_dir": script.lookup("profile_work_dir", profile),
                   "ctest_jobs": script.lookup("profile_ctest_jobs", profile)}
        m = re.search(r'^\s*ctest_args="(.*)"$', script.branches[profile], re.M)
        binding["ctest_args"] = m.group(1).replace("\\$", "$") if m else ""
        inside = normalize(script.inside_code(profile), binding)
        host = normalize(only_profile(script.host, profile), binding)
        script_steps = set(re.findall(r"^\s*step (.*?)\s*$", inside, re.M))
        script_tokens = set(TOKEN_RE.findall(inside))
        script_ctest = {" ".join(c.split()) for c in CTEST_RE.findall(inside)}

        for inst in insts:
            job = jobs.get(inst)
            if job is None:
                continue
            where = f"{p} <-> {inst[0]}/{inst[1]}"
            if not script.lookup("profile_job", profile).startswith(job["job"] + " "):
                problems.append(f"{where}: profile_job nie zaczyna sie od nazwy joba {job['job']}")
            if job["image"] != script.lookup("profile_image", profile):
                problems.append(f"{where}: obraz {job['image']} != {script.lookup('profile_image', profile)}")
            limits = RESOURCE_CLASSES.get(job["resource_class"])
            if limits is None:
                problems.append(f"{where}: resource_class {job['resource_class']} bez mapowania w RESOURCE_CLASSES")
            elif limits != (script.vars.get("default_cpus"), script.vars.get("default_memory")):
                problems.append(f"{where}: resource_class {job['resource_class']} = {limits}, a skrypt "
                                f"{script.vars.get('default_cpus')}/{script.vars.get('default_memory')}")
            user = script.lookup("profile_user", profile)
            if (job["working_directory"] or "").replace("~", f"/home/{user}") != binding["work_dir"]:
                problems.append(f"{where}: working_directory {job['working_directory']} (uzytkownik {user}) "
                                f"!= {binding['work_dir']}")

            ci_text = normalize("\n".join(job["commands"]), {})
            ci_text = ci_text.replace("$(nproc)", script.vars.get("default_ctest_jobs", "$(nproc)"))
            ci_steps = set(job["steps"])
            ci_tokens = set(TOKEN_RE.findall(ci_text))
            ci_ctest = {" ".join(c.split()) for c in CTEST_RE.findall(ci_text)}
            for kind, ci, local in (("krok", ci_steps, script_steps), ("polecenie", ci_tokens, script_tokens),
                                    ("ctest", ci_ctest, script_ctest)):
                for item in sorted(ci - local):
                    problems.append(f"{where}: {kind} w CI, brak w profilu: {item}")
                for item in sorted(local - ci):
                    problems.append(f"{where}: {kind} w profilu, brak w CI: {item}")
            for key, value in job["environment"].items():
                if f"{key}={value}" not in inside + host:
                    problems.append(f"{where}: srodowisko {key}={value} nieobecne w profilu")
            for path in job["artifacts"]:
                if f"{binding['work_dir']}/{path}" not in host:
                    problems.append(f"{where}: artefakt {path} nie jest kopiowany z kontenera")
    return problems


# ---------------------------------------------------------------- samotest

def selftest(cfg: dict, script_text: str) -> list[str]:
    base = set(check(cfg, script_text))

    def job_steps(c, name):
        return c["jobs"][name]["steps"]

    def run_step(c, job, name):
        return next(s["run"] for s in job_steps(c, job) if isinstance(s, dict) and "run" in s
                    and isinstance(s["run"], dict) and s["run"].get("name") == name)

    def m_new_instance(c):
        c["workflows"]["manual-nightly-full"]["jobs"].append({"build-release-ninja-mydocker": {"name": "nowy"}})

    def m_ctest_jobs(c):
        for s in job_steps(c, "build-debug-sanitize-mydocker"):
            if isinstance(s, dict) and "run-test" in s:
                s["run-test"]["ctest_jobs"] = "8"

    def m_drop_flag(c):
        r = run_step(c, "research-gate", "Configure Release tree (gate in strict mode)")
        r["command"] = r["command"].replace("-DRESEARCH_GATE_STRICT=ON", "")

    def m_artifact(c):
        for s in job_steps(c, "research-gate"):
            if isinstance(s, dict) and "store_artifacts" in s:
                s["store_artifacts"]["path"] += "-inna"

    def m_env(c):
        c["jobs"]["build-debug-sanitize-mydocker"]["environment"]["UBSAN_OPTIONS"] = "print_stacktrace=0"

    def m_image(c):
        c["executors"]["debian-mydocker"]["docker"][0]["image"] = "inny/obraz:latest"

    def m_new_step(c):
        job_steps(c, "build-release").append({"run": {"name": "Nowy krok", "command": "true"}})

    failures = []
    missing_branch = script_text.replace("    commit|nightly-debug|release)\n", "    nightly-debug|release)\n", 1)
    if not any("galezie case" in text for text in set(check(cfg, missing_branch)) - base):
        failures.append("brak galezi commit w case nie dal nowego problemu")
    for label, mutate in (("nowa instancja", m_new_instance), ("ctest_jobs", m_ctest_jobs),
                          ("usunieta flaga -D", m_drop_flag), ("sciezka artefaktu", m_artifact),
                          ("srodowisko", m_env), ("obraz", m_image), ("nowy krok", m_new_step)):
        mutated = copy.deepcopy(cfg)
        try:
            mutate(mutated)
            if not set(check(mutated, script_text)) - base:
                failures.append(f"{label}: zmiana config.yml nie dala nowego problemu")
        except Exception as e:  # noqa: BLE001 - samotest ma zglosic, nie przerwac
            failures.append(f"{label}: {type(e).__name__}: {e}")
    return failures


def main(argv: list[str]) -> int:
    if len(argv) != 1:
        print("\n".join(__doc__.strip().splitlines()[-2:]), file=sys.stderr)
        return 2
    if yaml is None:
        # 77 = SKIP w ctest (jawne "Skipped", nie zielony wynik). Straznik sprawdza wlasnosc repozytorium
        # niezalezna od platformy; rozstrzyga Linux, gdzie PyYAML przychodzi z conanem w ~/.venv. Na macOS
        # conan jest z brew i python3 z PATH yaml nie widzi (manual-macos, job 1340).
        print("ci_mirror_guard: brak modulu yaml (PyYAML przychodzi z conanem w ~/.venv) - NIESPRAWDZONY, SKIP")
        return 77
    root = Path(argv[0])
    cfg = yaml.safe_load((root / ".circleci/config.yml").read_text())
    script_text = (root / "scripts/test-ci.sh").read_text()

    problems = check(cfg, script_text)
    if problems:
        print("ci_mirror_guard: scripts/test-ci.sh nie odwzorowuje .circleci/config.yml (zrodlem prawdy jest "
              "config.yml - popraw profil albo liste w strazniku):")
        print("\n".join(f"  {p}" for p in problems))
        return 1
    failures = selftest(cfg, script_text)
    if failures:
        print("ci_mirror_guard: SAMOTEST OBLANY - straznik nie widzi zmian w config.yml:")
        print("\n".join(f"  {f}" for f in failures))
        return 1
    print(f"ci_mirror_guard: {len(PROFILES)} profili zgodnych z config.yml, "
          f"{len(NOT_MIRRORED)} instancji celowo bez profilu")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
