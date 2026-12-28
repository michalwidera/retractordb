---
name: python-binding-check
description: Przepis na lokalną kontrolę wiązania Pythona (#447) - trasa RDB_PYTHON=ON w build/Debug (ctest -L python) albo scripts/check-python.sh, co zapisać z wynikiem. Wywołaj, gdy scripts/pre-handoff.py wymaga kontroli wiązania Pythona.
---

# Python binding - przepis kontroli

Kontrola biegnie tylko lokalnie: workflowy `commit` i `manual-nightly-full` budują z `RDB_PYTHON=OFF` i nie dostają z jej powodu żadnego joba ani kroku (decyzja #447).

Venv: `scripts/python-venv.sh` (nanobind, NumPy, pytest), torch doinstalować osobno (CPU wystarcza).

**Trasa preferowana:** `build/Debug` skonfigurowany raz z `cmake -DRDB_PYTHON=ON -DPython_EXECUTABLE=<repo>/.venv-python/bin/python3 .`; wtedy `ninja test` obejmuje wpisy `python_stage` i `python_binding` (etykieta `python`). Ta trasa ma `RDB_HOST_INPUT=OFF` i pomija testy `Engine.push` (#718).

**Trasa `ON`, obowiązkowa po zmianie wejścia z hosta** (`module.cpp`, `src/embed/`, `facchost`, `api/python/retractordb/`, `test_push.py`), a zapasowa w pozostałych przypadkach: `scripts/check-python.sh --python .venv-python/bin/python3 --jobs 4` w osobnym `build/Check-Python` (pierwszy przebieg ok. 3 min, kolejne sekundy).

Na obu trasach `conftest.py` działa w trybie jawnym: brak NumPy lub torch, obcy `_core` albo obcy program w `PATH` oblewa przebieg zamiast pomijać testy. Do raportu: rewizja, katalog budowy, interpreter, podsumowanie pytest z pominiętymi testami i ich powodami, czas.
