---
name: watermark-check
description: Recepty watermarks-remover - naprawa punktowa trafienia w kodzie i kontrolowane czyszczenie prozy ze znaków wodnych AI (niewidoczne Unicode, homoglify spacji, konfuzable), oraz czego nie wolno czyścić. Wywołaj, gdy hook watermark-strict.py albo scripts/hygiene-check.sh zgłosi trafienie.
---

# Watermark check - recepty

Tekst wchodzący do repozytorium - źródła, skrypty, `.md`, `.rql`, `.g4`, CMake, TOML/YAML, wiadomości commitów - nie ma znaków pochodzenia AI (niewidoczne Unicode, homoglify spacji); obrazy poza zakresem. Nie wklejaj do pliku źródłowego wyjścia modelu, przeglądarki ani czatu. Trafienie w kodzie: stop, zgłoś człowiekowi plik, linię i codepoint. Skan kodu po edycji robi hook `watermark-strict.py`, kontrolę przed commitem i pushem `scripts/hygiene-check.sh`. Lokalne skrypty, bez Docker/HTTP i bez warstwy B.

```bash
WM="${WATERMARKS_REMOVER:-$HOME/github/watermarks-remover}/service/scripts"
```

## Kod - naprawa punktowa (dopiero po zgłoszeniu człowiekowi)

Kandydat powstaje w osobnym pliku; `--in-place` na kodzie nigdy:

```bash
python3 "$WM/clean_text.py" "$f" --aggressive-homoglyphs --strip-emoji-glue -o "$f.fixed"
git diff --no-index -- "$f" "$f.fixed"     # zmienić się może tylko zgłoszony codepoint
python3 "$WM/inspect_text.py" --aggressive --strip-emoji-glue "$f.fixed"
cp -- "$f.fixed" "$f" && rm -- "$f.fixed" && git diff -- "$f"
```

Jeśli narzędzie zmieniło coś poza zgłoszonym codepointem, nie kopiuj kandydata - napraw ręcznie. Każdy `U+00A0` w kodzie jest defektem, nawet gdy raport nazywa go `informational`.

## Proza - kontrolowane czyszczenie

Najpierw obejrzyj trafienia (`inspect_text.py "$f"`). Celową spację typograficzną zachowuje `--no-normalize-spaces`; zostawiona `U+00A0` nadal blokuje commit, więc zgłoś ją człowiekowi.

```bash
python3 "$WM/clean_text.py" "$f" --in-place --stats
git diff -- "$f"            # tylko zamierzone codepointy, bez zmiany widocznej treści
python3 "$WM/inspect_text.py" "$f" && rm -- "$f.bak"
```

## Czego nie wolno czyścić

- Plików binarnych i fiksur (`test/**/*.dat`, `.meta`, `.shadow`, dane w `examples/`): testy porównują je bajtowo. Filtr `TEXT` w `scripts/hygiene-check.sh` istnieje z tego powodu - nie poszerzaj go `--force-text`.
- Fiksur testów i plików wygenerowanych przez ANTLR: przekaż przypadek człowiekowi.
- Ikony ostrzeżenia przed `**This is work in progress:**` w `README.md` (`U+FE0F`): celowa, skan domyślny jej nie zgłasza.
- Przykładu konfuzabli nie wklejaj jako znaku do reguły, komentarza ani testu - nazwij codepoint.
