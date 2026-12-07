Napraw błąd opisany niżej i dodaj test regresyjny, który oblewa bez poprawki i przechodzi z nią. Zmiany zostaw w drzewie roboczym, bez commita. Na koniec napisz krótko, co zmieniłeś i jak to sprawdziłeś.

## Błąd

`xqry -s S -m 1` na strumieniu 6400 Hz wypisywał wiersz i nie kończył się, aż ubił go `timeout`.

## Odtworzenie

Odtworzenie lokalne (`build/Debug`, x86-64), plan syntetyczny:

```
DECLARE a INTEGER STREAM src, 1/4000 TEXTFILE 'data.txt'
SELECT a STREAM out FROM src
```

`data.txt` = `seq 1 50`, serwer `xretractor p.rql -k -r -n repro`, klient `timeout 10 xqry -x repro ...`:

| takt | wywołanie | kod | wierszy | czas |
|---|---|---|---|---|
| 1/4000 | `-s out -m 1` | 124 (timeout) | 1 | 10,01 s |
| 1/4000 | `-s out -m 5` | 124 (timeout) | 5 | 10,01 s |
| 1/4000 | `-j -s out -m 1` | 0 | 3 (schema, record, end) | 0,08 s |
| 1/100 | `-s out -m 1` | 0 | 1 | 0,05 s |
| 1/100 | `-s out -m 5` | 0 | 5 | 0,08 s |
| 1/100 + `-f` | `-s out -m 1` | 0 | 1 | 2,32 s |

Wiersze są poprawne i jest ich dokładnie N; wisi samo zakończenie. Ostatni wiersz tabeli pokazuje, że poniżej 1 kHz zakończenie też jest wyścigiem, nie gwarancją: przy serwerze bez zegara (`-f`) klient skończył się dopiero po 2,3 s.
