#!/usr/bin/env python3
"""Straznicy regul repozytorium (#665, etap A1).

Reguly, ktore dotad staly tylko w prozie instrukcji dla agentow (`CLAUDE.md`, pliki pulapek),
a daja sie sprawdzic na samym tekscie drzewa. Kazda z nich psuje sie po cichu: kod sie kompiluje,
testy przechodza, a regula jest zlamana. Test biegnie w zwyklym `ninja test`, wiec takze w CI.

Kontrole:

  1. platforma - warunek `#if`/`#elif`/`#ifdef`/`#ifndef` w `src/` nie wybiera galezi po nazwie
     systemu (`__APPLE__`, `__linux__`, `_WIN32`, `__MACH__`); galaz wybiera `RDB_HAS_*`
     z generated/platformConfig.h. Wyjatek to kanarek: blok, ktorego jedyna trescia jest `#error`
     (oczekiwanie wobec systemu, nie wybor galezi).
  2. naglowki C - zaden plik C++ w `src/ test/ api/` nie dolacza naglowka C z waskiej listy
     (`<math.h>` zamiast `<cmath>` itd.). `signal.h` i `stdlib.h` sa poza lista celowo: daja
     `sigaction` i `setenv`, ktorych odpowiedniki C++ nie deklaruja.
  3. compare_files (zapadka) - porownanie wzorca w `test/` idzie przez `compare.sh`, ktory przy
     roznicy wypisuje diff; `cmake -E compare_files` mowi tylko, ze pliki sie roznia.
  4. przestarzale RQL (zapadka) - `DECLARE ... FILE` (#346) i postfiksowe `s.min`/`s.max`/
     `s.avg`/`s.sumc` w plikach `*.rql`. Nowe pliki musza uzywac BINFILE/TEXTFILE/DEVICE
     i MIN(s)/MAX(s)/AVG(s)/SUMC(s); migracja starych to #349.
  5. bez Haiku - zaden agent w `.claude/agents/` nie biegnie na modelu Haiku (decyzja 2026-10-04).
  6. ablacja - `DISABLED TRUE` w CMake testow stoi tylko pod `if(NOT RDB_OPT_...)` i niesie
     etykiety `expected_ablation_failure;requires_<przelacznik>`; wylaczyc wolno wylacznie asercje,
     ze przebieg ZADZIALAL. Wlasciwosc `WILL_FAIL` jest zakazana (notatka z 2026-07-26
     w optimizer_ablation/CMakeLists.txt).
  7. gramatyka - regula `function_call` w RQL.g4 nie uzywa `COMMA`: w trybie SLL `f(a, b)`
     w wielopozycyjnym SELECT parsuje sie jako `f(a)` i osobna pozycje `b`.
  8. nazwy funkcji - zadna nazwa kanoniczna ani skrot z kRqlFunctions nie jest literalem tokenu
     leksera: `MIN`, `MAX`, `AVG`, `SUMC` stoja przed `ID`, wiec taka nazwa nigdy nie dotarlaby
     do `function_call`.
  9. powloka przenosna (zapadka) - skrypt `*.sh` dziala pod Bash 3.2 i narzedziami BSD, czyli na macOS
     tak samo jak na Linuksie (#326). Trzy rodziny bledow, kazda cicha: na Linuksie zielono, na macOS
     skrypt gasnie w polowie. (a) Konstrukcje Basha 4+: `mapfile`, tablice asocjacyjne, `${x,,}`, `|&`
     i podobne. (b) `paste` bez operandu wejscia: czytanie stdin bez `-` to rozszerzenie GNU, BSD
     konczy sie bledem uzycia. (c) Pod `set -u` gole `"${a[@]}"` albo `"${a[*]}"` tablicy, ktora skrypt
     zaczyna pusta (`a=()`, `local -a a`): Bash 3.2 czyta pusta tablice jak zmienna niezdefiniowana.
     Dozwolone postaci to `${a[@]+"${a[@]}"}` i `${a[*]-}`; licznik `${#a[@]}`, wycinki i podstawienia
     wzorca sa bezpieczne. Zachowanie obu powlok zmierzono 2026-12-25 na zrodlach Apple: bash 3.2.57
     i `paste` z text_cmds. Kontrola jest tekstowa: nie widzi tablicy pustej dopiero w biegu
     (`a=($(polecenie))`, `read -a`) ani skryptu wczytanego przez `source` do skryptu z `set -u`.

Zapadka znaczy: lista wyjatkow ponizej moze tylko malec. Nowy plik z naruszeniem oblewa, a plik
z listy, ktory juz go nie ma, tez oblewa - z prosba o usuniecie go z listy. Inaczej lista
przestalaby cokolwiek mowic o stanie drzewa.

Listy z kontroli 4 ustalono 2026-12-07 wobec samego silnika: `xretractor -c --verbose` dla
kazdego sledzonego pliku `*.rql` (ostrzezenie `deprecatedFileWarnings`) i log ostrzezen
`exitSExpAgregate_proforma`. Wyrazenia regularne ponizej daja dokladnie te zbiory na plikach,
ktore silnik kompiluje (161 i 12). 10 plikow testow odmowy kompilator odrzuca, zanim dojdzie do
ostrzezenia; forme FILE potwierdzono w nich recznie.

Samotest idzie pierwszy, na danych w pamieci: straznik, ktory nie umie oblac, niczego nie pilnuje.

Uzycie: rule_guards.py <katalog zrodel>
"""

from __future__ import annotations

import os
import re
import subprocess
import sys
from pathlib import Path

# --- 1. platforma -------------------------------------------------------------------------------

OS_MACROS = ("__APPLE__", "__linux__", "_WIN32", "__MACH__")
OS_MACRO_RE = re.compile(r"\b(" + "|".join(OS_MACROS) + r")\b")
PP_RE = re.compile(r"^\s*#\s*(\w+)(.*)$")
CXX_SUFFIXES = (".cpp", ".hpp", ".cc", ".hh", ".h")


def check_platform(path: str, text: str) -> list[str]:
    lines = text.splitlines()
    problems = []
    for i, line in enumerate(lines):
        m = PP_RE.match(line)
        if not m or m.group(1) not in ("if", "elif", "ifdef", "ifndef"):
            continue
        if not OS_MACRO_RE.search(m.group(2).split("//")[0]):
            continue
        if is_canary(lines, i):
            continue
        problems.append(f"{path}:{i + 1}: galaz wybrana po nazwie systemu ({line.strip()}); "
                        "uzyj RDB_HAS_* z generated/platformConfig.h")
    return problems


def is_canary(lines: list[str], start: int) -> bool:
    """Blok od warunku do najblizszej dyrektywy tego samego poziomu zawiera tylko `#error`."""
    seen_error = False
    for line in lines[start + 1:]:
        stripped = line.strip()
        if not stripped or stripped.startswith("//"):
            continue
        m = PP_RE.match(line)
        if m and m.group(1) in ("else", "elif", "endif"):
            return seen_error
        if m and m.group(1) == "error":
            seen_error = True
            continue
        return False
    return False


# --- 2. naglowki C ------------------------------------------------------------------------------

C_HEADERS = ("assert", "ctype", "float", "limits", "math", "stddef", "stdint", "stdio", "string", "time",
             "inttypes")
C_HEADER_RE = re.compile(r"^\s*#\s*include\s*<(" + "|".join(C_HEADERS) + r")\.h>", re.MULTILINE)


def check_c_headers(path: str, text: str) -> list[str]:
    return [
        f"{path}:{text.count(chr(10), 0, m.start()) + 1}: <{m.group(1)}.h> zamiast <c{m.group(1)}>"
        for m in C_HEADER_RE.finditer(text)
    ]


# --- 3. compare_files (zapadka) -----------------------------------------------------------------

COMPARE_FILES_RE = re.compile(r"\bcompare_files\b")
COMPARE_FILES_ALLOWED = {
    "test/UnitTest/Data/test_dataModel/run_compare.sh",
    "test/UnitTest/Data/test_dataModel/run_compile.sh",
}


def uses_compare_files(text: str) -> bool:
    """Wywolanie poza komentarzem `#` (sh, cmake, py)."""
    return any(COMPARE_FILES_RE.search(line.split("#", 1)[0]) for line in text.splitlines())


# --- 4. przestarzale RQL (zapadka) --------------------------------------------------------------


def strip_rql(text: str) -> str:
    """Usuwa komentarze (`/* */` z zagniezdzaniem, `//`, wiersz zaczety od `#`) i tresc napisow.

    Napis zostaje jako pusty `''`, zeby slowo w sciezce albo w tekscie nie udawalo slowa kluczowego,
    a `FILE ''` nadal bylo rozpoznawalne.
    """
    lines = [line for line in text.splitlines() if not line.lstrip().startswith("#")]
    src = "\n".join(lines)
    out = []
    i, depth, n = 0, 0, len(src)
    while i < n:
        if src.startswith("/*", i):
            depth += 1
            i += 2
        elif depth and src.startswith("*/", i):
            depth -= 1
            i += 2
        elif depth:
            i += 1
        elif src.startswith("//", i):
            while i < n and src[i] != "\n":
                i += 1
        elif src[i] == "'":
            i += 1
            while i < n:
                if src.startswith("''", i):
                    i += 2
                elif src[i] == "'":
                    i += 1
                    break
                else:
                    i += 1
            out.append("''")
        else:
            out.append(src[i])
            i += 1
    return "".join(out)


STATEMENT_RE = re.compile(r"\b(DECLARE|declare|SELECT|select|RULE|rule|LET|let|VAR|var)\b")
DECLARE_FILE_RE = re.compile(r"\b(FILE|file)\s*''")
DECLARE_FILE = "DECLARE ... FILE"
POSTFIX = "notacja postfiksowa .min/.max/.avg/.sumc"
POSTFIX_RE = re.compile(r"[\w)\]]\s*\.\s*(MIN|min|MAX|max|AVG|avg|SUMC|sumc)\b")


def deprecated_rql(text: str) -> list[str]:
    code = strip_rql(text)
    found = []
    starts = [m for m in STATEMENT_RE.finditer(code)]
    for k, m in enumerate(starts):
        if m.group(1).lower() != "declare":
            continue
        end = starts[k + 1].start() if k + 1 < len(starts) else len(code)
        if DECLARE_FILE_RE.search(code, m.end(), end):
            found.append(DECLARE_FILE)
            break
    if POSTFIX_RE.search(code):
        found.append(POSTFIX)
    return found


# Stan 2026-12-07, zgodny z ostrzezeniami silnika. Lista tylko maleje (#349).
DECLARE_FILE_ALLOWED = set("""
test/IntegrationTest/Data/query-all.rql
test/IntegrationTest/Data/query-lnx.rql
test/IntegrationTest/Data/ut_example.rql
test/IntegrationTest/Pattern1/query.rql
test/IntegrationTest/Pattern2/query.rql
test/IntegrationTest/Pattern3/query-unfold.rql
test/IntegrationTest/Pattern6/query.rql
test/IntegrationTest/Pattern7/query.rql
test/IntegrationTest/adhoc_kept_ref/query.rql
test/IntegrationTest/adhoc_parse_error/plan.rql
test/IntegrationTest/adhoc_register_rollback/query.rql
test/IntegrationTest/adhoc_rule/plan.rql
test/IntegrationTest/agse1/query.rql
test/IntegrationTest/agse2/query.rql
test/IntegrationTest/agse3/query.rql
test/IntegrationTest/agse_array/query.rql
test/IntegrationTest/agse_volatile/query.rql
test/IntegrationTest/array_derived/query.rql
test/IntegrationTest/client_tty_keystroke_immunity/query.rql
test/IntegrationTest/consistency/query-consitency.rql
test/IntegrationTest/deinterleave_roundtrip/query.rql
test/IntegrationTest/dot_labels/query.rql
test/IntegrationTest/dsp/query.rql
test/IntegrationTest/ecg_qrs/query.rql
test/IntegrationTest/expr_corpus/own_byte.rql
test/IntegrationTest/expr_corpus/own_deep.rql
test/IntegrationTest/expr_corpus/own_double.rql
test/IntegrationTest/expr_corpus/own_float.rql
test/IntegrationTest/expr_corpus/own_int.rql
test/IntegrationTest/expr_corpus/own_mixed.rql
test/IntegrationTest/expr_corpus/own_rational.rql
test/IntegrationTest/expr_corpus/own_string.rql
test/IntegrationTest/expr_corpus/own_tail.rql
test/IntegrationTest/expr_corpus/own_uint.rql
test/IntegrationTest/expr_corpus/rehost_double.rql
test/IntegrationTest/expr_corpus/rehost_integer.rql
test/IntegrationTest/expr_result_types/query.rql
test/IntegrationTest/field_ref_outside_from/query.rql
test/IntegrationTest/field_ref_outside_from/reject.rql
test/IntegrationTest/field_ref_outside_from/reject_core1.rql
test/IntegrationTest/fncall_runtime_case/query.rql
test/IntegrationTest/generator_expanded_source/query.rql
test/IntegrationTest/hash_string/plan.rql
test/IntegrationTest/hash_string/query.rql
test/IntegrationTest/index_wildcard_mixed/query.rql
test/IntegrationTest/ipc_client_killed_reading/query.rql
test/IntegrationTest/issue113_meta_internal/query.rql
test/IntegrationTest/issue113_meta_xtrdb/query.rql
test/IntegrationTest/issue113_null_skip/query.rql
test/IntegrationTest/issue113_null_xqry/query.rql
test/IntegrationTest/issue121_isnull/query.rql
test/IntegrationTest/issue121_null_propagation/query.rql
test/IntegrationTest/issue128_numeric_to_string/query.rql
test/IntegrationTest/issue128_string_to_numeric/query.rql
test/IntegrationTest/issue167_dedup_cascaded/query.rql
test/IntegrationTest/issue167_dedup_field_names/query.rql
test/IntegrationTest/issue167_dedup_nonzero_offset/query.rql
test/IntegrationTest/issue167_dedup_positive/query.rql
test/IntegrationTest/issue167_triarg/query.rql
test/IntegrationTest/issue202_hash_shift_e2e/query.rql
test/IntegrationTest/issue202_hash_shift_factorization/matched.rql
test/IntegrationTest/issue202_hash_shift_factorization/unmatched.rql
test/IntegrationTest/issue202_hash_shift_factorization/zero.rql
test/IntegrationTest/issue227_join_alignment/query.rql
test/IntegrationTest/issue252_missing_stream/query.rql
test/IntegrationTest/issue31_doc/q-31.a.rql
test/IntegrationTest/issue31_doc/q-31.b.rql
test/IntegrationTest/issue31_doc/q-31.c.rql
test/IntegrationTest/issue31_doc/q-31.d.rql
test/IntegrationTest/issue56_timeshift/query-51.rql
test/IntegrationTest/issue61_tmpmem/query-61.rql
test/IntegrationTest/issue6_adhoc/query-6.rql
test/IntegrationTest/issue95_loopInCompile/brokenQuery.rql
test/IntegrationTest/issue96_no_substrat_reduction/queryNoSubstrat.rql
test/IntegrationTest/issue96_substrat_reference/queryWithSubstrats.rql
test/IntegrationTest/k19_boundaries/query.rql
test/IntegrationTest/k24_capacity/query.rql
test/IntegrationTest/k24h10_exact_tails/query.rql
test/IntegrationTest/lang_showcase/query.rql
test/IntegrationTest/multiserver_named/alfa.rql
test/IntegrationTest/multiserver_named/beta.rql
test/IntegrationTest/multiserver_routing/alfa.rql
test/IntegrationTest/multiserver_routing/beta.rql
test/IntegrationTest/multiserver_uniqueness/alfa.rql
test/IntegrationTest/multiserver_uniqueness/beta.rql
test/IntegrationTest/multiserver_uniqueness/delta.rql
test/IntegrationTest/multiserver_uniqueness/epsilon.rql
test/IntegrationTest/multiserver_uniqueness/gamma.rql
test/IntegrationTest/multiserver_uniqueness/historic.rql
test/IntegrationTest/multiserver_uniqueness/racea.rql
test/IntegrationTest/multiserver_uniqueness/raceb.rql
test/IntegrationTest/multiserver_uniqueness/rota.rql
test/IntegrationTest/multiserver_uniqueness/rotb.rql
test/IntegrationTest/multiserver_uniqueness/storea.rql
test/IntegrationTest/multiserver_uniqueness/storeb.rql
test/IntegrationTest/noclock_offline/query.rql
test/IntegrationTest/null_divide_by_zero/query.rql
test/IntegrationTest/operations/query.rql
test/IntegrationTest/optimizer_ablation/query.rql
test/IntegrationTest/r1_identity_nulls/query.rql
test/IntegrationTest/reducer_field_ref/query.rql
test/IntegrationTest/reducer_field_ref/reject.rql
test/IntegrationTest/reducer_float_max_avg_count/query.rql
test/IntegrationTest/replay_stability/query.rql
test/IntegrationTest/reset_memory_bucket/planA.rql
test/IntegrationTest/reset_memory_bucket/planB.rql
test/IntegrationTest/rotation_memory_desc/query.rql
test/IntegrationTest/rule_string_compare/query.rql
test/IntegrationTest/select_cse_commutative_add/query.rql
test/IntegrationTest/select_loop_failure/query.rql
test/IntegrationTest/self_ref_field_shape/query.rql
test/IntegrationTest/self_ref_simplify_synth/query.rql
test/IntegrationTest/self_ref_simplify_type/query.rql
test/IntegrationTest/service_delivery/named.rql
test/IntegrationTest/service_delivery/other.rql
test/IntegrationTest/service_delivery/plan.rql
test/IntegrationTest/service_reset/emptyvalue.rql
test/IntegrationTest/service_reset/plan1.rql
test/IntegrationTest/service_reset/plan2.rql
test/IntegrationTest/service_reset/system.rql
test/IntegrationTest/service_reset/zeroretention.rql
test/IntegrationTest/service_reset/zerostep.rql
test/IntegrationTest/service_reset_double/plan1.rql
test/IntegrationTest/service_reset_double/plan2.rql
test/IntegrationTest/service_reset_double/plan3.rql
test/IntegrationTest/service_reset_race/plan1.rql
test/IntegrationTest/service_reset_race/plan2.rql
test/IntegrationTest/show_handler_failure/query.rql
test/IntegrationTest/silent_arith_overflow/query.rql
test/IntegrationTest/simple_max/query.rql
test/IntegrationTest/stream_generator/manual.rql
test/IntegrationTest/stream_generator/query.rql
test/IntegrationTest/string_field_passthrough/query.rql
test/IntegrationTest/subquery/query.rql
test/IntegrationTest/synth_node_output_shape/query.rql
test/IntegrationTest/tty_keystroke_immunity/query.rql
test/IntegrationTest/wide_from_names/query.rql
test/IntegrationTest/window_aggregate/query.rql
test/IntegrationTest/xqry_array_row/query.rql
test/IntegrationTest/xqry_elem_limit/query.rql
test/IntegrationTest/xqry_server_silent/query.rql
test/IntegrationTest/xqrywait_first_row/query.rql
test/IntegrationTest/xtrdb_engine_guard/query.rql
test/IntegrationTest/zero_step_adhoc/query.rql
test/UnitTest/Data/test_compiler/ut_compiler.rql
test/UnitTest/Data/test_compiler/ut_multiline.rql
test/UnitTest/Data/test_crsMath/ut_crsmath.rql
test/UnitTest/Data/test_dataModel/ut_example_schema.rql
test/UnitTest/Data/test_dataModel/ut_rules_schema.rql
test/UnitTest/Data/test_qry/ut_example_schema.rql
test/research_gate/h9/rql/F9_R1_Q1.rql
test/research_gate/h9/rql/F9_R1_Q16.rql
test/research_gate/h9/rql/F9_R1_Q2.rql
test/research_gate/h9/rql/F9_R1_Q32.rql
test/research_gate/h9/rql/F9_R1_Q4.rql
test/research_gate/h9/rql/F9_R1_Q8.rql
test/research_gate/h9/rql/F9_R1_controls.rql
test/research_gate/h9/rql/F9_R2_Q1.rql
test/research_gate/h9/rql/F9_R2_Q16.rql
test/research_gate/h9/rql/F9_R2_Q2.rql
test/research_gate/h9/rql/F9_R2_Q32.rql
test/research_gate/h9/rql/F9_R2_Q4.rql
test/research_gate/h9/rql/F9_R2_Q8.rql
test/research_gate/h9/rql/F9_R2_controls.rql
test/research_gate/h9/rql/F9_X_Q1.rql
test/research_gate/h9/rql/F9_X_Q16.rql
test/research_gate/h9/rql/F9_X_Q2.rql
test/research_gate/h9/rql/F9_X_Q32.rql
test/research_gate/h9/rql/F9_X_Q4.rql
test/research_gate/h9/rql/F9_X_Q8.rql
test/research_gate/h9/rql/F9_X_controls.rql
""".split())

POSTFIX_ALLOWED = set("""
examples/rmpy/query9.rql
test/IntegrationTest/expr_corpus/own_rational.rql
test/IntegrationTest/issue95_loopInCompile/brokenQuery.rql
test/IntegrationTest/k19_boundaries/query.rql
test/IntegrationTest/reducer_float_max_avg_count/query.rql
test/IntegrationTest/replay_stability/query.rql
test/IntegrationTest/self_ref_simplify_synth/query.rql
test/IntegrationTest/silent_arith_overflow/query.rql
test/IntegrationTest/simple_max/query.rql
test/IntegrationTest/synth_node_output_shape/query.rql
test/UnitTest/Data/test_dataModel/ut_example_schema.rql
test/UnitTest/Data/test_qry/ut_example_schema.rql
""".split())


def ratchet(name: str, violators: set[str], allowed: set[str], hint: str) -> list[str]:
    problems = [f"{p}: {name} - {hint}" for p in sorted(violators - allowed)]
    problems += [f"{p}: juz bez naruszenia '{name}' - usun go z listy wyjatkow w rule_guards.py"
                 for p in sorted(allowed - violators)]
    return problems


# --- 5. bez Haiku -------------------------------------------------------------------------------

MODEL_RE = re.compile(r"^model:\s*(\S+)", re.MULTILINE)


def check_agent_model(path: str, text: str) -> list[str]:
    head = text.split("\n---", 1)[0] if text.startswith("---") else ""
    return [f"{path}: agent na modelu {m.group(1)} - Haiku wyeliminowany 2026-10-04"
            for m in MODEL_RE.finditer(head) if "haiku" in m.group(1).lower()]


# --- 6. ablacja ---------------------------------------------------------------------------------

IF_RE = re.compile(r"^\s*(if|elseif|else|endif)\s*\((.*)\)\s*$", re.IGNORECASE)
ABLATION_COND_RE = re.compile(r"^\s*NOT\s+RDB_OPT_\w+(\s+OR\s+NOT\s+RDB_OPT_\w+)*\s*$")
LABELS_RE = re.compile(r'"[^"]*\bexpected_ablation_failure\b[^"]*;requires_\w+[^"]*"|'
                       r'"[^"]*\brequires_\w+;[^"]*\bexpected_ablation_failure\b[^"]*"')


def cmake_code(text: str) -> list[str]:
    """Wiersze bez komentarzy `#` (CMake testow nie uzywa komentarzy nawiasowych)."""
    out = []
    for line in text.splitlines():
        code, quoted = [], False
        for ch in line:
            if ch == '"':
                quoted = not quoted
            elif ch == "#" and not quoted:
                break
            code.append(ch)
        out.append("".join(code))
    return out


def check_ablation(path: str, text: str) -> list[str]:
    lines = cmake_code(text)
    problems = []
    stack: list[str] = []
    for i, line in enumerate(lines):
        m = IF_RE.match(line)
        if m:
            kw = m.group(1).lower()
            if kw == "if":
                stack.append(m.group(2))
            elif kw in ("elseif", "else") and stack:
                stack[-1] = "" if kw == "else" else m.group(2)
            elif kw == "endif" and stack:
                stack.pop()
            continue
        if re.search(r"\bWILL_FAIL\b", line):
            problems.append(f"{path}:{i + 1}: WILL_FAIL zakazane - wynik pod ablacja nie jest "
                            "oczekiwana porazka; rozdziel ksztalt i wartosc (CONTRIBUTING.md)")
        if not re.search(r"\bDISABLED\s+(TRUE|ON|YES|1)\b", line, re.IGNORECASE):
            continue
        if not stack or not ABLATION_COND_RE.match(stack[-1]):
            problems.append(f"{path}:{i + 1}: DISABLED poza if(NOT RDB_OPT_...)")
        command = " ".join(lines[max(0, i - 4):i + 4])
        if not LABELS_RE.search(command):
            problems.append(f"{path}:{i + 1}: DISABLED bez etykiet "
                            "\"expected_ablation_failure;requires_<przelacznik>\"")
    return problems


# --- 7. gramatyka -------------------------------------------------------------------------------


def grammar_rule(grammar: str, name: str) -> str | None:
    code = "\n".join(line.split("//", 1)[0] for line in grammar.splitlines())
    m = re.search(r"^" + name + r"\s*:(.*?);", code, re.MULTILINE | re.DOTALL)
    return m.group(1) if m else None


def check_function_call(grammar: str) -> list[str]:
    body = grammar_rule(grammar, "function_call")
    if body is None:
        return ["RQL.g4: brak reguly function_call - straznik nie ma czego sprawdzic"]
    if re.search(r"\bCOMMA\b|','", body):
        return ["RQL.g4: COMMA w regule function_call - w trybie SLL f(a, b) w wielopozycyjnym SELECT "
                "parsuje sie jako f(a) i osobna pozycja b; uzyj COLON (src/include/rqlFunctions.hpp)"]
    return []


# --- 8. nazwy funkcji wobec leksera ---------------------------------------------------------------

FN_NAME_RE = re.compile(r'\.(canonical|alias)\s*=\s*"([^"]+)"')
LEXER_RULE_RE = re.compile(r"^(?:fragment\s+)?([A-Z][A-Za-z0-9_]*)\s*:(.*?);", re.MULTILINE | re.DOTALL)
LITERAL_RE = re.compile(r"'((?:[^'\\]|\\.)*)'")


def check_function_names(header: str, grammar: str) -> list[str]:
    names = [(m.group(1), m.group(2)) for m in FN_NAME_RE.finditer(header)]
    if not names:
        return ["rqlFunctions.hpp: brak nazw kRqlFunctions - straznik nie ma czego sprawdzic"]
    code = "\n".join(line.split("//", 1)[0] for line in grammar.splitlines())
    literals = {}
    for rule in LEXER_RULE_RE.finditer(code):
        for lit in LITERAL_RE.finditer(rule.group(2)):
            literals.setdefault(lit.group(1), rule.group(1))
    return [f"rqlFunctions.hpp: {field} \"{name}\" to literal tokenu leksera {literals[name]} - "
            "nigdy nie zaleksuje sie jako ID i nie dotrze do function_call"
            for field, name in names if name in literals]


# --- 9. powloka przenosna -----------------------------------------------------------------------

# Konstrukcje, ktorych Bash 3.2 nie zna. Szukane w szkielecie polecen (patrz shell_lines).
SHELL_BASH4_COMMANDS = (
    (re.compile(r"(?:^|[;&|(){}]|\b(?:then|do|else|time)\b)\s*(?:mapfile|readarray)\b"),
     "mapfile/readarray (Bash 4.0)"),
    (re.compile(r"\b(?:declare|local|typeset)\s+-[A-Za-z]*A[A-Za-z]*\b"), "tablica asocjacyjna (Bash 4.0)"),
    (re.compile(r"\b(?:declare|local|typeset)\s+-[A-Za-z]*n[A-Za-z]*\b"), "nameref (Bash 4.3)"),
    (re.compile(r"\|&"), "potok `|&` (Bash 4.0)"),
    (re.compile(r"&>>"), "przekierowanie `&>>` (Bash 4.0)"),
    (re.compile(r"(?:^|[;&|(){}]|\b(?:then|do|else)\b)\s*coproc\b"), "coproc (Bash 4.0)"),
    (re.compile(r";;&|;&"), "`;&` albo `;;&` w case (Bash 4.0)"),
    (re.compile(r"\[\[\s+-v\s"), "`[[ -v ]]` (Bash 4.2)"),
    (re.compile(r"\bwait\s+-[A-Za-z]*n\b"), "wait -n (Bash 4.3)"),
    (re.compile(r"\bshopt\s+-s\s[^;&|]*\b(?:globstar|lastpipe)\b"), "shopt globstar/lastpipe (Bash 4)"),
)
# Te same, ale w rozwinieciach - szukane w tresci wiersza, bo rozwiniecie stoi zwykle w napisie.
SHELL_BASH4_EXPANSIONS = (
    (re.compile(r"\$\{!?[A-Za-z_][A-Za-z_0-9]*(?:\[[^\]]*\])?(?:\^\^?|,,?)[^}]*\}"),
     "zmiana wielkosci liter `${x,,}` (Bash 4.0)"),
    (re.compile(r"\$\{[A-Za-z_][A-Za-z_0-9]*\[\s*-\d+\s*\]"), "ujemny indeks tablicy (Bash 4.3)"),
    (re.compile(r"\$\{[A-Za-z_][A-Za-z_0-9]*(?:\[[^\]]*\])?@[QEPAa]\}"), "`${x@Q}` (Bash 4.4)"),
    (re.compile(r"\$\{?(?:BASHPID|EPOCHSECONDS|EPOCHREALTIME|BASH_ARGV0)\b"), "zmienna z Basha 4+"),
    (re.compile(r"\bprintf\s+(?:-v\s+\S+\s+)?['\"][^'\"]*%\([^)]*\)T"), "printf `%(...)T` (Bash 4.2)"),
)
SHELL_NOUNSET_RE = re.compile(
    r"\bset\s+(?:-o\s+\w+\s+|[-+][A-Za-z]+\s+)*(?:-[A-Za-z]*u[A-Za-z]*\b|-o\s+nounset\b)")
# Slowa, ktore moga stac przed nazwa polecenia: slowa kluczowe i przypisania `X=1 polecenie`.
SHELL_COMMAND_PREFIX_RE = re.compile(r"^(?:if|then|elif|else|do|while|until|time|!|[A-Za-z_][A-Za-z_0-9]*=\S*)$")
SHELL_EMPTY_ARRAY_RE = re.compile(
    r"(?:^|[\s;(])(?:(?:local|declare|typeset|readonly)\s+(?:-[A-Za-z]+\s+)*)?([A-Za-z_][A-Za-z_0-9]*)=\(\s*\)")
SHELL_DECLARED_ARRAY_RE = re.compile(
    r"\b(?:local|declare|typeset)\s+-[A-Za-z]*a[A-Za-z]*\s+([A-Za-z_][A-Za-z_0-9 \t]*)(?=$|[;&|)])")
SHELL_COMMAND_SPLIT_RE = re.compile(r"\|\||&&|[|;&(){}`]|\$\(")
SHELL_HEREDOC_RE = re.compile(r"-?\s*(['\"]?)([A-Za-z_][A-Za-z_0-9]*)\1")


def shell_lines(text: str) -> list[tuple[int, str, str]]:
    """Wiersze skryptu jako (numer, tresc, szkielet).

    `tresc` to wiersz bez komentarza - w niej szuka sie rozwiniec. `szkielet` to ta sama tresc z napisami
    zamienionymi na `_`, ale z zachowanymi podstawieniami `$( )`: w nim szuka sie polecen, zeby
    `x="$(a | paste -s)"` bylo widac, a `echo "paste -s"` nie. Tresc dokumentu here z cytowanym
    ogranicznikiem (`<<'PY'`) nie jest powloka i jest pomijana; z niecytowanym ma pusty szkielet."""
    out = []
    stack: list = ["code"]  # konteksty: "code", "sq", "dq", "bt" oraz ["sub", glebokosc nawiasow] dla $( )
    heredoc = None  # (ogranicznik, czy tresc jest rozwijana przez powloke)
    for no, line in enumerate(text.split("\n"), 1):
        if heredoc is not None:
            delimiter, expands = heredoc
            if line.strip() == delimiter:
                heredoc = None
            elif expands:
                out.append((no, line, ""))
            continue
        raw, skeleton = [], []
        i, n = 0, len(line)
        while i < n:
            c, context = line[i], stack[-1]
            if context == "sq":
                if c == "'":
                    stack.pop()
                raw.append(c)
                skeleton.append("_")
                i += 1
            elif context == "dq":
                if c == "\\" and i + 1 < n:
                    raw.append(line[i:i + 2])
                    skeleton.append("__")
                    i += 2
                elif c == "$" and line[i + 1:i + 2] == "(":
                    stack.append(["sub", 1])
                    raw.append("$(")
                    skeleton.append("$(")
                    i += 2
                else:
                    if c == '"':
                        stack.pop()
                    elif c == "`":
                        stack.append("bt")
                    raw.append(c)
                    skeleton.append("`" if c == "`" else "_")
                    i += 1
            else:  # kod: poziom skryptu, wnetrze $( ) albo odwrotnych apostrofow
                if c == "\\" and i + 1 < n:
                    raw.append(line[i:i + 2])
                    skeleton.append(line[i:i + 2])
                    i += 2
                    continue
                if c == "#" and (i == 0 or line[i - 1] in " \t;|&("):
                    break
                if c == "<" and line[i + 1:i + 2] == "<" and line[i + 2:i + 3] != "<" and line[i - 1:i] != "<":
                    # `<<` w arytmetyce (( a << b )) to przesuniecie bitowe, nie dokument here.
                    so_far = "".join(skeleton)
                    found = SHELL_HEREDOC_RE.match(line, i + 2)
                    if found and so_far.count("((") <= so_far.count("))"):
                        heredoc = (found.group(2), not found.group(1))
                if c == "$" and line[i + 1:i + 2] == "(":
                    stack.append(["sub", 1])
                    raw.append("$(")
                    skeleton.append("$(")
                    i += 2
                    continue
                if c == "'":
                    stack.append("sq")
                    skeleton.append("_")
                elif c == '"':
                    stack.append("dq")
                    skeleton.append("_")
                elif c == "`":
                    if context == "bt":
                        stack.pop()
                    else:
                        stack.append("bt")
                    skeleton.append("`")
                else:
                    if isinstance(context, list):
                        if c == "(":
                            context[1] += 1
                        elif c == ")":
                            context[1] -= 1
                            if context[1] == 0:
                                stack.pop()
                    skeleton.append(c)
                raw.append(c)
                i += 1
        out.append((no, "".join(raw), "".join(skeleton)))
    return out


def paste_without_input(skeleton: str) -> bool:
    """Czy w wierszu stoi `paste` bez operandu wejscia. GNU czyta wtedy stdin, BSD konczy sie bledem uzycia."""
    # `<(polecenie)` i `>(polecenie)` to operandy: powloka podstawia w ich miejsce nazwe pliku.
    for command in SHELL_COMMAND_SPLIT_RE.split(re.sub(r"[<>]\(", " _ (", skeleton)):
        words = command.split()
        while words and SHELL_COMMAND_PREFIX_RE.match(words[0]):
            words.pop(0)
        if not words or words[0] != "paste":
            continue
        operands, skip = 0, False
        for word in words[1:]:
            if skip:
                skip = False
            elif re.match(r"\d*[<>]", word):  # przekierowanie nie jest operandem; `< plik` zabiera tez nazwe
                skip = word.rstrip("<>&").isdigit() or word in ("<", ">", ">>")
            elif word != "-" and word.startswith("-"):
                skip = word.endswith("d")  # `-d` z ogranicznikiem w nastepnym slowie
            else:
                operands += 1
        if not operands:
            return True
    return False


def shell_portability(text: str) -> list[str]:
    """Miejsca, w ktorych skrypt dziala pod Bash 4.4+ i GNU, a gasnie pod Bash 3.2 albo BSD: `wiersz: opis`."""
    lines = shell_lines(text)
    hits = []
    for no, raw, skeleton in lines:
        hits += [f"{no}: {label}" for regex, label in SHELL_BASH4_COMMANDS if regex.search(skeleton)]
        hits += [f"{no}: {label}" for regex, label in SHELL_BASH4_EXPANSIONS if regex.search(raw)]
        if paste_without_input(skeleton):
            hits.append(f"{no}: `paste` bez operandu wejscia - dopisz `-` (BSD paste nie czyta stdin sam)")
    if any(SHELL_NOUNSET_RE.search(skeleton) for _, _, skeleton in lines):
        empty = set()
        for _, _, skeleton in lines:
            empty.update(SHELL_EMPTY_ARRAY_RE.findall(skeleton))
            for names in SHELL_DECLARED_ARRAY_RE.findall(skeleton):
                empty.update(names.split())
        for no, raw, _ in lines:
            for name in sorted(empty):
                for found in re.finditer(r"\$\{" + name + r"\[[@*]\]\}", raw):
                    # Wnetrze straznika ${a[@]+"${a[@]}"} jest wlasnie ta dozwolona postacia.
                    if re.search(r"\$\{" + name + r"\[[@*]\]:?\+\"?$", raw[:found.start()]):
                        continue
                    hits.append(f"{no}: tablica `{name}` zaczyna pusta, a pod set -u jest rozwijana gola - "
                                f"uzyj ${{{name}[@]+\"${{{name}[@]}}\"}} albo ${{{name}[*]-}}")
    return hits


# Skrypty, ktore biegna tylko na Linuksie i dlatego wolno im wiecej: instalator przez apt-get, aparatura
# ewaluacji agentow w kontenerach, paczkowanie w Dockerze. W notebook-smoke.sh trafienie lezy w trybie
# kola, ktory sam odmawia pracy poza Linuksem.
SHELL_PORTABILITY_ALLOWED = set("""
docker/wheel/notebook-smoke.sh
math_proofs/install-lean.sh
scripts/agent-eval/T2/s3.sh
scripts/agent-eval/judge.sh
scripts/agent-eval/pilot.sh
scripts/agent-eval/score.sh
scripts/agent-eval/task.sh
scripts/release_package/package-portable.sh
""".split())


# --- przeglad drzewa ----------------------------------------------------------------------------

# Zbior plikow ten sam, co kopiuje do kontenera scripts/test-ci.sh: sledzone i niesledzone
# nieignorowane. Ignorowane katalogi robocze (build/, test/research_gate/h10/work/ z tysiacami
# wygenerowanych planow) nie sa trescia repozytorium. Bez gita - kontener lokalnego CI dostaje
# drzewo bez .git - zostaje przeglad katalogow, bo plikow ignorowanych tam juz nie ma.
SKIP_DIRS = {".git", ".lake", "__pycache__"}


def list_files(root: Path) -> list[str]:
    try:
        out = subprocess.run(["git", "-C", str(root), "ls-files", "-co", "--exclude-standard", "-z"],
                             capture_output=True, check=True).stdout
        return [p for p in out.decode("utf-8").split("\0") if p and (root / p).is_file()]
    except (OSError, subprocess.CalledProcessError):
        files = []
        for dirpath, dirnames, filenames in os.walk(root):
            rel_dir = Path(dirpath).relative_to(root)
            dirnames[:] = [d for d in dirnames
                           if d not in SKIP_DIRS and not (rel_dir == Path(".") and d.startswith("build"))]
            files += [(rel_dir / name).as_posix() for name in filenames]
        return files


def walk(root: Path, files: list[str], sub: str, suffixes: tuple[str, ...]) -> dict[str, str]:
    prefix = "" if sub == "." else sub.rstrip("/") + "/"
    return {
        p: (root / p).read_text(encoding="utf-8", errors="replace")
        for p in files
        if p.startswith(prefix) and "/.antlr/" not in p and (p.endswith(suffixes) or Path(p).name in suffixes)
    }


def run_checks(root: Path) -> list[str]:
    problems = []
    files = list_files(root)
    sources = walk(root, files, "src", CXX_SUFFIXES)
    if not sources:
        return [f"{root}: brak plikow C++ w src/ - przeglad drzewa niczego nie znalazl"]

    for path, text in sources.items():
        problems += check_platform(path, text)
    for sub in ("src", "test", "api"):
        for path, text in walk(root, files, sub, CXX_SUFFIXES).items():
            problems += check_c_headers(path, text)

    scripts = walk(root, files, "test", (".sh", ".py", ".cmake", "CMakeLists.txt"))
    problems += ratchet("cmake -E compare_files",
                        {p for p, t in scripts.items() if uses_compare_files(t) and p != "test/rule_guards.py"},
                        COMPARE_FILES_ALLOWED, "porownuj przez test/IntegrationTest/compare.sh")

    rql = walk(root, files, ".", (".rql",))
    found = {p: deprecated_rql(t) for p, t in rql.items()}
    problems += ratchet(DECLARE_FILE, {p for p, f in found.items() if DECLARE_FILE in f},
                        DECLARE_FILE_ALLOWED, "uzyj BINFILE / TEXTFILE / DEVICE (#346)")
    problems += ratchet(POSTFIX, {p for p, f in found.items() if POSTFIX in f},
                        POSTFIX_ALLOWED, "uzyj MIN(s) / MAX(s) / AVG(s) / SUMC(s)")

    for path, text in walk(root, files, ".claude/agents", (".md",)).items():
        problems += check_agent_model(path, text)

    for path, text in walk(root, files, "test", ("CMakeLists.txt",)).items():
        problems += check_ablation(path, text)

    grammar = (root / "src/retractor/lib/RQL.g4").read_text(encoding="utf-8")
    problems += check_function_call(grammar)
    problems += check_function_names((root / "src/include/rqlFunctions.hpp").read_text(encoding="utf-8"), grammar)

    found = {p: shell_portability(t) for p, t in walk(root, files, ".", (".sh",)).items()}
    violators = {p for p, hits in found.items() if hits}
    problems += [f"{p}:{hit}" for p in sorted(violators - SHELL_PORTABILITY_ALLOWED) for hit in found[p]]
    problems += ratchet("powloka przenosna", violators & SHELL_PORTABILITY_ALLOWED, SHELL_PORTABILITY_ALLOWED, "")
    return problems


# --- samotest -----------------------------------------------------------------------------------


def selftest() -> list[str]:
    failures = []

    def expect(label: str, problems: list[str], should_fail: bool) -> None:
        if bool(problems) != should_fail:
            failures.append(f"samotest {label}: oczekiwano {'naruszenia' if should_fail else 'czystego wyniku'}, "
                            f"jest {problems or 'czysto'}")

    expect("platforma/ifdef", check_platform("a.cpp", "#ifdef __APPLE__\nint x;\n#endif\n"), True)
    expect("platforma/elif", check_platform("a.cpp", "#if RDB_HAS_X\n#elif defined(_WIN32)\nint y;\n#endif\n"), True)
    expect("platforma/kanarek", check_platform("a.cpp", "#if defined(__linux__) && !RDB_HAS_X\n"
                                               "#error \"sonda\"\n#endif\n"), False)
    expect("platforma/RDB_HAS", check_platform("a.cpp", "#if RDB_HAS_X\nint z;\n#endif\n// __APPLE__\n"), False)

    expect("naglowki/math.h", check_c_headers("a.cpp", "#include <math.h>\n"), True)
    expect("naglowki/stdlib.h", check_c_headers("a.cpp", "#include <stdlib.h>\n#include <signal.h>\n"), False)
    expect("naglowki/cmath", check_c_headers("a.cpp", "#include <cmath>\n#include <sys/time.h>\n"), False)

    expect("compare_files/wywolanie", ratchet("c", {"new.sh"} if uses_compare_files(
        "cmake -E compare_files a b\n") else set(), set(), "h"), True)
    expect("compare_files/komentarz", [] if not uses_compare_files("# zamiast cmake -E compare_files\n")
           else ["trafienie w komentarzu"], False)
    expect("zapadka/martwy wyjatek", ratchet("c", set(), {"old.sh"}, "h"), True)
    expect("zapadka/znany wyjatek", ratchet("c", {"old.sh"}, {"old.sh"}, "h"), False)

    expect("rql/DECLARE FILE", deprecated_rql("DECLARE a INTEGER\nSTREAM s, 1 FILE 'x.dat'\n"), True)
    expect("rql/BINFILE", deprecated_rql("DECLARE a INTEGER STREAM s, 1 BINFILE 'FILE.dat'\n"
                                         "SELECT a STREAM t FROM s FILE 'out.dat'\n"), False)
    expect("rql/komentarz", deprecated_rql("/* DECLARE a INTEGER STREAM s, 1 FILE 'x' */\n"
                                           "# DECLARE a INTEGER STREAM s, 1 FILE 'x'\n"), False)
    expect("rql/postfiks", deprecated_rql("SELECT * STREAM t FROM s.max\n"), True)
    expect("rql/postfiks w nawiasie", deprecated_rql("SELECT * STREAM t FROM (a#b).sumc\n"), True)
    expect("rql/MAX(s)", deprecated_rql("SELECT * STREAM t FROM MAX(s)\nDECLARE a INTEGER STREAM s, 1 "
                                        "TEXTFILE 'data.min'\n"), False)

    expect("agent/haiku", check_agent_model("a.md", "---\nname: x\nmodel: haiku\n---\ntekst\n"), True)
    expect("agent/sonnet", check_agent_model("a.md", "---\nname: x\nmodel: sonnet\n---\nmodel: haiku\n"), False)

    good = ('if(NOT RDB_OPT_X)\n  set_tests_properties(\n    t PROPERTIES DISABLED TRUE LABELS\n'
            '    "expected_ablation_failure;requires_x")\nendif()\n')
    expect("ablacja/poprawne", check_ablation("CMakeLists.txt", good), False)
    expect("ablacja/alternatywa", check_ablation("CMakeLists.txt", good.replace(
        "NOT RDB_OPT_X", "NOT RDB_OPT_X OR NOT RDB_OPT_Y")), False)
    expect("ablacja/poza if", check_ablation("CMakeLists.txt", good.replace("if(NOT RDB_OPT_X)\n", "")
                                             .replace("endif()\n", "")), True)
    expect("ablacja/inny warunek", check_ablation("CMakeLists.txt", good.replace("NOT RDB_OPT_X", "APPLE")), True)
    expect("ablacja/bez etykiet", check_ablation("CMakeLists.txt", good.replace(
        '"expected_ablation_failure;requires_x"', '"slow"')), True)
    expect("ablacja/WILL_FAIL", check_ablation("CMakeLists.txt", "set_tests_properties(t PROPERTIES WILL_FAIL TRUE)\n"),
           True)
    expect("ablacja/WILL_FAIL w komentarzu", check_ablation("CMakeLists.txt", "# dawniej WILL_FAIL\n"), False)

    g_ok = "function_call : fn=ID '(' expression_factor ')'\n | fn=ID '(' expression_factor COLON int_const ')'\n ;\n"
    expect("gramatyka/COLON", check_function_call(g_ok), False)
    expect("gramatyka/COMMA", check_function_call(g_ok.replace("COLON", "COMMA")), True)
    expect("gramatyka/brak reguly", check_function_call("expression : term ;\n"), True)

    lexer = "MIN: 'MIN'|'min';\nINTEGER_T: 'INTEGER'|'INT';\nID: ([A-Za-z]) ([A-Za-z_$0-9])*;\n"
    expect("nazwy/min", check_function_names('{.canonical = "min"}', lexer), True)
    expect("nazwy/skrot INT", check_function_names('{.canonical = "to_integer", .alias = "INT"}', lexer), True)
    expect("nazwy/int", check_function_names('{.canonical = "to_integer", .alias = "int"}', lexer), False)
    expect("nazwy/pusta tabela", check_function_names("", lexer), True)

    sh = shell_portability
    expect("powloka/mapfile", sh("mapfile -t a < f\n"), True)
    expect("powloka/mapfile w komentarzu i napisie", sh("# mapfile -t a\necho \"mapfile\" readarray\n"), False)
    expect("powloka/cytowany here", sh("python3 - <<'PY'\nx = a |& b\nPY\n"), False)
    expect("powloka/kod po here", sh("python3 - <<'PY'\nx = 1\nPY\nmake |& tee log\n"), True)
    expect("powloka/declare -A", sh("declare -A m\n"), True)
    expect("powloka/declare -a", sh("declare -a m=(1 2)\nf() { local -r n=5; read -n 1 k; }\n"), False)
    expect("powloka/${x,,}", sh('y="${x,,}"\n'), True)
    expect("powloka/${x:-a,b}", sh('y="${x:-a,b}" z=${x//,/ }\n'), False)
    expect("powloka/;;&", sh("case $x in a) : ;;& b) : ;; esac\n"), True)
    expect("powloka/case", sh("case $x in a) : ;; b|c) : ;; esac\nmake 2>&1 | tee log\n"), False)
    expect("powloka/paste", sh('CP="$H:$(find "$L" -name \'*.jar\' | sort | paste -sd:)"\n'), True)
    expect("powloka/paste -", sh('CP="$H:$(find "$L" -name \'*.jar\' | sort | paste -sd: -)"\n'), False)
    expect("powloka/paste -d osobno", sh("sort f | paste -sd ';'\n"), True)
    expect("powloka/paste pliki", sh('paste -d: "$a" "$b" > out\necho "paste -sd:"\n'), False)
    expect("powloka/paste < plik", sh("paste -sd, < list.txt\n"), True)
    expect("powloka/paste <( )", sh("paste <(cut -f1 a) <(cut -f2 b)\npaste -d, - <(sort b) < a\n"), False)
    expect("powloka/paste w <( )", sh("diff <(sort a | paste -sd,) b\n"), True)
    bare = 'set -euo pipefail\na=()\ncmd "${a[@]}"\n'
    expect("powloka/tablica gola", sh(bare), True)
    expect("powloka/tablica bez set -u", sh(bare.replace("set -euo pipefail", "set -e")), False)
    expect("powloka/tablica niepusta", sh(bare.replace("a=()", "a=(x)")), False)
    expect("powloka/tablica straznik", sh(bare.replace('"${a[@]}"', '${a[@]+"${a[@]}"}')), False)
    expect("powloka/tablica [*]-", sh(bare.replace('cmd "${a[@]}"', 'echo "${a[*]-} ${#a[@]} ${a[@]:1}"')), False)
    expect("powloka/local -a", sh('set -u\nf() { local -a l; cmd "${l[@]}"; }\n'), True)
    expect("powloka/niecytowany here", sh("set -u\na=()\ncat <<EOF\n${a[*]}\nEOF\n"), True)
    return failures


def main() -> int:
    if len(sys.argv) != 2:
        print(__doc__.strip().splitlines()[-1], file=sys.stderr)
        return 2
    failures = selftest()
    if failures:
        print("rule_guards: SAMOTEST OBLANY - straznik nie odroznia naruszenia od stanu czystego:")
        print("\n".join(f"  {f}" for f in failures))
        return 1
    problems = run_checks(Path(sys.argv[1]).resolve())
    if problems:
        print(f"rule_guards: {len(problems)} naruszen regul repozytorium:")
        print("\n".join(f"  {p}" for p in problems))
        return 1
    print("rule_guards: samotest i 9 kontroli - OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
