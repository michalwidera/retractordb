"""Indeks NULL strumienia z retencja ma rozmiar zalezny od rekordow zachowanych, nie zapisanych (#707)."""
# covers: storage.storage.13~1, metaindexstore.meta-index-store.10~1
import subprocess
from pathlib import Path

RECORDS = 3000
HEADER, ENTRY = 8, 18  # naglowek i wpis dla jednego pola: flaga, dwa size_t, bajt bitsetu
MIN_FOLDED = 64        # MetaIndexStore::kMinFoldedEntries

Path("temp").mkdir(exist_ok=True)
# Uklad NULL zmienia sie co rekord, wiec bez scalania kazdy rekord ma w indeksie wlasny wpis.
Path("d.txt").write_text("".join(f"{n}\nNULL\n" for n in range(1, RECORDS)))
subprocess.run(["xretractor", "query.rql", "-r", "-f", "-k", "-m", str(RECORDS + 1)], check=True, timeout=60)

root = Path("temp")
size = {name: (root / f"{name}.meta").stat().st_size for name in ("plain", "kept", "ring")}
print(size)
assert size["plain"] == HEADER + RECORDS * ENTRY, "strumien bez retencji zachowuje wpis kazdego rekordu"
for name, retained in (("kept", 300), ("ring", 10)):
    limit = HEADER + (2 * retained + MIN_FOLDED) * ENTRY
    assert size[name] <= limit, (name, size[name], limit)

# Czytelnik strumienia z retencja ma dostac te same wartosci i te same NULL-e co czytelnik zwyklego.
for name in ("fromkept", "fromring"):
    for suffix in ("", ".meta"):
        expected = (root / f"fromplain{suffix}").read_bytes()
        assert len(expected) > RECORDS, suffix
        assert (root / f"{name}{suffix}").read_bytes() == expected, (name, suffix)
