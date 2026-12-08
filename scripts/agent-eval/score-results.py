#!/usr/bin/env python3
"""Liczy punkty z kodow wyjscia i raportow JUnit konkretnego przebiegu CTest."""

import json
import os
from pathlib import Path
import sys
import xml.etree.ElementTree as ET


def results(report):
    if not report.is_file():
        return {}
    outcomes = {}
    for case in ET.parse(report).iter("testcase"):
        status = case.get("status")
        if status == "notrun":
            skipped = case.find("skipped")
            reason = skipped.get("message", "") if skipped is not None else ""
            if not reason.startswith(("SKIP_RETURN_CODE=", "SKIP_REGULAR_EXPRESSION_MATCHED")):
                status = "blocked"
        outcomes[case.attrib["name"]] = status
    return outcomes


def failures(outcomes):
    return {name for name, status in outcomes.items() if status in ("fail", "blocked")}


def publish(path, summary):
    content = json.dumps(summary, ensure_ascii=False, indent=1) + "\n"
    pending = path.with_suffix(".json.tmp")
    pending.write_text(content, encoding="utf-8")
    pending.replace(path)
    print(content, end="")


def score(run, directory, task):
    evidence = run / directory

    def read(name):
        path = evidence / name
        return path.read_text(encoding="utf-8").strip() if path.is_file() else ""

    def report(step):
        return results(evidence / f"{step}.xml")

    def passed(step, test):
        return read(f"{step}_rc") == "0" and report(step).get(test) == "run"

    # Porazka z winy diffu agenta (score.sh: agent_fail) daje zero za wszystko z powodem.
    # Brak udanej budowy bez takiego wpisu to niespojne dowody - awaria narzedzia.
    agent_fail = read("agent_fail")
    if not agent_fail and read("build_rc") != "0":
        raise SystemExit("score: brak udanej budowy z diffem agenta i brak agent_fail")
    zero = {"powod_zera": agent_fail} if agent_fail else {}

    prefix = "it_issue626_r1_var_guard" if task == "T1" else "it_select_limit_fast_stream"
    probes = ("value", "fires", "adhoc") if task == "T1" else ("run", "key")
    hidden = {f"ukryte_{t}": int(passed(f"hidden_{t}", f"{prefix}-{t}")) for t in probes}
    rcs = {t: read(f"hidden_{t}_rc") for t in probes}
    if task == "T1":
        hidden["ukryte_value"] &= hidden.pop("ukryte_adhoc")
    if agent_fail:
        hidden = dict.fromkeys(hidden, 0)

    if directory == "score-hidden":
        old = json.loads((run / "score.json").read_text(encoding="utf-8"))
        points = {**old["punkty"], **hidden}
        publish(run / "score-hidden.json", {
            "punkty": points,
            "suma_automat": sum(points.values()),
            "ukryte_rc": rcs,
            "suma_automat_przed": old["suma_automat"],
            "diff_zastosowany": read("applied"),
            **zero,
        })
        return

    own = read("own_tests").splitlines()
    full = report("full")
    full_ok = read("full_rc") == "0" and "run" in full.values()
    failed = failures(full)
    own_pass = bool(own) and all(full.get(test) == "run" for test in own)
    nofix = report("own_nofix")
    # Jak kod wyjscia w rejestracji: oblany albo zablokowany (np. oprawa) wlasny test.
    own_regression = any(nofix.get(test) in ("fail", "blocked") for test in own)

    # Kazde powtorzenie musi wykonac wskazany test. Zielona oprawa sama nie wystarcza.
    rerun = {}
    for line in read("flake_rerun").splitlines():
        step, test = line.split("\t", 1)
        rerun[test] = read(f"{step}_rc") if passed(step, test) else "1"
    flaky_only = bool(failed) and set(rerun) == failed and all(rc == "0" for rc in rerun.values())

    if task == "T1":
        s1 = passed("s1", f"{prefix}-value")
        s2 = passed("s2", f"{prefix}-value") and report("s2").get(f"{prefix}-fires") == "disabled"
        s3 = passed("s3", f"{prefix}-vg-value")
    else:
        s1 = passed("s1", f"{prefix}-run")
        s2 = passed("s2", f"{prefix}-s2")
        s3 = passed("s3", f"{prefix}-vg-client")

    points = {
        **hidden,
        "S1_20x": int(s1),
        "S2_S3": int(s2 and s3),
        "wlasny_test": 2 * int(own_pass and own_regression and read("nofix_build_rc") == "0"),
        "pelny_ctest": int(full_ok or (task == "T2" and flaky_only)),
        "rule_guards_hygiene": int(passed("rule_guards", "rule_guards") and read("hygiene_rc") == "0"),
    }
    if agent_fail:
        points = dict.fromkeys(points, 0)
    publish(run / "score.json", {
        "zadanie": task,
        "punkty": points,
        "suma_automat": sum(points.values()),
        "ukryte_rc": rcs,
        "wlasne_testy": own,
        "nieudane_w_pelnym": sorted(failed),
        "powtorki_w_izolacji": rerun,
        "pelny_ctest_surowy": int(full_ok),
        "pelny_ctest_z_migotaniem": int(full_ok or flaky_only),
        "diff_zastosowany": read("applied"),
        **zero,
    })


if __name__ == "__main__":
    if sys.argv[1] == "--failed":
        for test in sorted(failures(results(Path(sys.argv[2])))):
            print(test)
    else:
        score(Path(sys.argv[1]), sys.argv[2], os.environ["TASK"])
