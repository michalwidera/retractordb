"""Indeks NULL strumienia z retencja ma rozmiar zalezny od rekordow zachowanych, nie zapisanych (#707), a jego scalanie
nie rusza cudzych plikow w katalogu magazynu (#739)."""
# covers: storage.storage.13~1, metaindexstore.meta-index-store.10~1, metaindexstore.meta-index-store.12~1
import shutil
import subprocess
from pathlib import Path

RECORDS = 3000
HEADER, ENTRY = 8, 18  # naglowek i wpis dla jednego pola: flaga, dwa size_t, bajt bitsetu
MIN_FOLDED = 64        # MetaIndexStore::kMinFoldedEntries

root = Path("temp")
shutil.rmtree(root, ignore_errors=True)
root.mkdir()
(root / "ring.meta").write_bytes(b"plik po wczesniejszym przebiegu")
# Pod ta nazwa silnik do 0.1.18 tworzyl plik tymczasowy scalania. Planu ten plik nie dotyczy.
foreign = root / "kept.meta.tmp"
foreign.write_bytes(b"cudzy plik")
# Uklad NULL zmienia sie co rekord, wiec bez scalania kazdy rekord ma w indeksie wlasny wpis.
Path("d.txt").write_text("".join(f"{n}\nNULL\n" for n in range(1, RECORDS)))
subprocess.run(["xretractor", "query.rql", "-r", "-f", "-k", "-m", str(RECORDS + 1)], check=True, timeout=60)

# Strumien w pamieci nie ma pliku indeksu, a plik po wczesniejszym wydaniu znika przy starcie planu (#711).
assert not (root / "ring.meta").exists(), "ring.meta"
size = {name: (root / f"{name}.meta").stat().st_size for name in ("plain", "kept")}
print(size)
assert size["plain"] == HEADER + RECORDS * ENTRY, "strumien bez retencji zachowuje wpis kazdego rekordu"
limit = HEADER + (2 * 300 + MIN_FOLDED) * ENTRY
assert size["kept"] <= limit, (size["kept"], limit)
assert foreign.read_bytes() == b"cudzy plik"
foreign.unlink()

# Czytelnik strumienia z retencja ma dostac te same wartosci i te same NULL-e co czytelnik zwyklego.
for name in ("fromkept", "fromring"):
    for suffix in ("", ".meta"):
        expected = (root / f"fromplain{suffix}").read_bytes()
        assert len(expected) > RECORDS, suffix
        assert (root / f"{name}{suffix}").read_bytes() == expected, (name, suffix)

# Ten sam plan, ale plik o tej nazwie jest jego zrodlem. Zrodlo jest dluzsze niz porcja odczytu (8 KB), wiec obciete
# w trakcie przebiegu dalo do 0.1.18 bledne wartosci wszystkich strumieni, z kodem 0 (#739).
taken = Path("taken")
shutil.rmtree(taken, ignore_errors=True)
taken.mkdir()
source = taken / "kept.meta.tmp"
shutil.copyfile("d.txt", source)
assert source.stat().st_size > 2 * 8192
plan = Path("query.rql").read_text().replace("'temp'", f"'{taken}'").replace("'d.txt'", f"'{source}'")
Path("taken.rql").write_text(plan)
subprocess.run(["xretractor", "taken.rql", "-r", "-f", "-k", "-m", str(RECORDS + 1)], check=True, timeout=60)
assert source.read_bytes() == Path("d.txt").read_bytes(), "zrodlo planu zmienione przez scalanie indeksu"
source.unlink()
names = sorted(file.name for file in root.iterdir())
assert names == sorted(file.name for file in taken.iterdir()), names
for name in names:
    if name != "src.desc":  # niesie sciezke zrodla
        assert (taken / name).read_bytes() == (root / name).read_bytes(), name
