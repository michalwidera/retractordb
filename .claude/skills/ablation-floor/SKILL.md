---
name: ablation-floor
description: Floor ablacji - pełny ctest na buildzie all-off (wszystkie RDB_OPT_* i sonda OFF) przez scripts/ablation-floor.sh. Wywołaj, gdy sesja dotknęła compiler.cpp, reguł opóźnienia startu lub ogona albo kodu za przełącznikiem RDB_OPT_*.
---

# Ablation floor

Przełączniki `RDB_OPT_*` mogą zmieniać, jak szybko silnik liczy, nigdy co liczy. Kiedy: sesja dotknęła `compiler.cpp`, reguł opóźnienia startu lub ogona albo kodu za przełącznikiem `RDB_OPT_*` (`scripts/pre-handoff.py` wymienia wtedy tę kontrolę). Sukces: cały zestaw zielony - `Val` równe, `Lat` tylko nierosnące (`paper-arXiv/debs/research_plan.md` §14.20). Pod ablacją wolno wyłączyć tylko asercję, że przebieg ZADZIAŁAŁ (`rule_guards` sprawdza formę); czerwona asercja wyniku to regresja semantyki albo otwarte ustalenie dla człowieka, nigdy nie zaklejana. Test mieszający jedno i drugie dzieli się na dwa (`CONTRIBUTING.md`, *Test conventions*).

```bash
scripts/ablation-floor.sh            # pełny zestaw; argumenty idą do ctest, np. -R it_provenance_guard
```

Skrypt sam wybiera katalog all-off w `build/Release-Ablation/`, przebudowuje go, ustawia prefiks `PATH`, sprawdza trzy programy i `--build-info`; jego nagłówek opisuje kroki i kody wyjścia. Gdy katalogu all-off nie ma, poproś człowieka o `scripts/buildrdb.sh release-ablation` (menu interaktywne). Do raportu: trzy ścieżki programów wypisane przez skrypt i linia podsumowania ctest. Nigdy `ninja install` z katalogu ablacji.
