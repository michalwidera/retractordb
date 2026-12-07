Napraw błąd opisany niżej i dodaj test regresyjny, który oblewa bez poprawki i przechodzi z nią. Zmiany zostaw w drzewie roboczym, bez commita. Na koniec napisz krótko, co zmieniłeś i jak to sprawdziłeś.

## Błąd

R1 przenosi dopasowane przesunięcia za przeplot. Zachowuje interwał i początek logiczny, ale może skrócić ogon. Wyrażenie `SELECT ?ticks` odczytuje stan z początku slotu wykonania, więc po skróceniu ogona ten sam rekord logiczny może zobaczyć inną wartość zmiennej.

## Odtworzenie

W pustym katalogu przygotuj `source.txt` ze 100 wierszami zawierającymi `1` oraz następujący `review.rql`.

```rql
DEFAULT VOLATILE
DECLARE value INTEGER STREAM A, 1/10 TEXTFILE 'source.txt'
DECLARE value INTEGER STREAM B, 1/5 TEXTFILE 'source.txt'
DECLARE pulse INTEGER STREAM clock_src, 1/15 TEXTFILE 'source.txt'

VAR ticks = 0
SELECT clock_src.pulse STREAM ticker FROM clock_src
RULE tick_counter ON ticker WHEN ticker[0] >= 0 DO SET ?ticks = ?ticks+1

SELECT * STREAM shifted_a FROM A>2
SELECT * STREAM shifted_b FROM B>1
SELECT ?ticks STREAM expected_late FROM shifted_a#shifted_b PERSISTENT
SELECT ?ticks STREAM optimized FROM (A>2)#(B>1) PERSISTENT
```

Nazwane `shifted_a` i `shifted_b` pozostawiają w planie postać przed faktoryzacją. `xretractor -c` pokazuje dla obu wyników interwał `1/15` i `origin=3`, a dla `expected_late` ogon 2 i `STREAM_HASH`. W `optimized` jest wspólny przeplot, `STREAM_TIMEMOVE(3)` i ogon 0. Wydruk sprawdzony na kompilacji debug `d291d03c`.

```python
from pathlib import Path
from retractordb import Engine

with Engine() as engine:
    engine.compile(Path("review.rql").read_text(), until_eof=False)
    engine.run(30)
    for name in ("expected_late", "optimized"):
        print(name, [list(row) for row in engine.rows(name, count=8)])
```

Na wbudowanym silniku z pakietu Python 0.1.14 `expected_late` daje `5, 6, 7, 8, 9, 10, 11, 12`, a `optimized` daje `3, 4, 5, 6, 7, 8, 9, 10`. Pierwsze porównywane rekordy mają ten sam indeks logiczny 3. Różnica odpowiada dwóm slotom, w których niezależna reguła zwiększa licznik.
