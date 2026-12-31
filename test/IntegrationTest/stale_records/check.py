"""Rekordy jednej sesji: bez NULL, z zakresu wartosci tej sesji, kolejne co do jednego.

Uzycie: check.py <plik danych> <plik .meta> <pierwsza wartosc> <ostatnia wartosc> <najmniej rekordow> [killed]

Zrodlo to TEXTFILE z kolejnymi liczbami, a kazda sesja ma wlasny zakres, wiec z samych danych widac,
z ktorej sesji pochodzi rekord. Format .meta czytamy niezaleznie od silnika: 8 B naglowka, potem wpisy
(flaga przerwy, liczba rekordow, szerokosc, bitset jednego pola).

`killed` oznacza sesje zabita SIGKILL. Silnik zapisuje rekord najpierw w danych, a potem w indeksie, wiec proces
zabity miedzy tymi zapisami zostawia w danych jeden rekord bez wpisu (#707, O3; #762). Wieksza roznica i indeks
dluzszy od danych to blad takze wtedy, a po zwyklym zakonczeniu bledem jest kazda roznica.
"""
import struct
import sys
from pathlib import Path

data_path, meta_path = Path(sys.argv[1]), Path(sys.argv[2])
first, last, at_least = (int(arg) for arg in sys.argv[3:6])
unindexed = 1 if sys.argv[6:] == ['killed'] else 0

for path in (data_path, meta_path):
    if not path.is_file():
        sys.exit(f'{path}: brak pliku')

values = [value for (value,) in struct.iter_unpack('=i', data_path.read_bytes())]
masks = []
for gap, count, width, mask in struct.iter_unpack('=BQQB', meta_path.read_bytes()[8:]):
    if gap or width != 1:
        sys.exit(f'{meta_path}: nieoczekiwany wpis gap={gap} width={width}')
    masks.extend([mask] * count)

errors = []
if len(values) < at_least:
    errors.append(f'{len(values)} rekordow, oczekiwano co najmniej {at_least}')
if not 0 <= len(values) - len(masks) <= unindexed:
    errors.append(f'{len(values)} rekordow w danych i {len(masks)} w indeksie')
if nulls := sum(1 for mask in masks if mask):
    errors.append(f'{nulls} z {len(masks)} rekordow to NULL')
if foreign := sum(1 for value, mask in zip(values, masks) if not mask and not first <= value <= last):
    errors.append(f'{foreign} z {len(values)} rekordow spoza zakresu sesji {first}..{last}')
if not errors:
    for index, (left, right) in enumerate(zip(values, values[1:])):
        if right != (left + 1 if left < last else first):
            errors.append(f'po rekordzie {index} ({left}) stoi {right}')
            break
if errors:
    sys.exit(f'{data_path}: ' + '; '.join(errors))
print(f'{data_path}: {len(values)} rekordow, {values[0]}..{values[-1]}')
