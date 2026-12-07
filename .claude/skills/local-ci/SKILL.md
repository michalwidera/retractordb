---
name: local-ci
description: Lokalne odtworzenie zadań CircleCI w Dockerze przez scripts/test-ci.sh - profile i cele ninja test-ci*, czego lokalny przebieg nie dowodzi o CI. Wywołaj przed uruchomieniem lokalnego CI i przy czytaniu jego wyników lub czasów.
---

# Lokalne CI

`ninja test-ci` odtwarza jedyny job, który CircleCI uruchamia po pushu; pozostałe profile, opcje (`--ccache-volume`, `--reset-build`) i odpowiadające im joby wypisuje `scripts/test-ci.sh --list` i nagłówek skryptu. Zgodność profili z `.circleci/config.yml` pilnuje `ci_mirror_guard`, a wyłączenia testów w profilu sanitizerów (#652, `it_packaging`) są opisane przy jobie w `config.yml`.

Czego lokalny przebieg nie dowodzi:
- **Czasów CI.** Lokalny profil startuje bez ccache albo z własnym wolumenem, niezależnym od cache CircleCI (który joby Debug/Release odtwarzają po gałęzi i rewizji), więc czasy budowy się nie przenoszą.
- **Wierności `test-ci-fast`.** Zachowuje `build/` między przebiegami - do sprawdzenia zmiany przed commitem, nie jako dowód świeżego buildu CI.

Czerwony `nightly-sanitize`: najpierw skopiowany katalog `sanitizer-logs` (ASan i LSan), potem `LastTest.log` (UBSan pisze na stderr) - powód przy jobie w `config.yml`.
