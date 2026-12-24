"""Indeks .meta, ktory opisuje inna liczbe rekordow niz plik danych: xtrdb ostrzega i nie przyjmuje zapisu (#707)."""
# covers: storage.storage.14~1, storage.storage.12~2
import shutil
import struct
import subprocess
import sys
from pathlib import Path

INDEX_IN_RAM = sys.argv[1] == "1"  # RDB_MEMORY_INDEX_IN_RAM: strumien w pamieci nie ma pliku .meta (#711)
RECORDS, RECORD_SIZE = 40, 4
HEADER, ENTRY = 8, 18  # naglowek i wpis dla jednego pola: flaga, dwa size_t, bajt bitsetu
STREAMS = {"g": "g", "s": "s", "r": "r_segment_3"}  # strumien -> plik z ostatnim rekordem
PLAN = """STORAGE 'temp'
DECLARE d INTEGER STREAM src, 1/100 TEXTFILE 'd.txt'
SELECT src[0] STREAM g FROM src
SELECT src[0] STREAM s FROM src STORAGE DIRECT
SELECT src[0] STREAM r FROM src RETENTION 10 2
SELECT src[0] STREAM v FROM src VOLATILE
"""

root, recorded = Path("temp"), Path("recorded")
failures = []


def check(condition, *details):
    if not condition:
        failures.append(" | ".join(str(detail) for detail in details))


def xtrdb(*commands):
    script = "\n".join(["storage temp", *commands, "quit", ""])
    done = subprocess.run(["xtrdb", "-n"], input=script, capture_output=True, text=True, timeout=20)
    check(done.returncode == 0, "kod wyjscia", done.returncode, commands)
    # Build Debug zbiera pokrycie: po przebudowie libgcov zglasza na stderr niezgodne pliki .gcda.
    err = [line for line in done.stderr.splitlines() if not line.startswith("libgcov profiling error")]
    return done.stdout, "\n".join(err)


def restore():
    shutil.rmtree(root, ignore_errors=True)
    shutil.copytree(recorded, root)


def described(meta):
    """Liczba rekordow opisanych przez .meta, policzona niezaleznie od silnika."""
    entries = struct.iter_unpack("=BQQB", meta.read_bytes()[HEADER:])
    return sum(count for gap, count, _, _ in entries if not gap)


def expect_warning(case, name, data, index):
    """Ostrzezenie podaje obie liczby, zapis czeka na purge, a sam odczyt niczego nie zmienia."""
    files = {file.name: file.read_bytes() for file in root.iterdir()}
    out, err = xtrdb(f"open {name}", "size", "append", "status", "write 0", "status")
    check(f"{data} record(s)" in err and f"describes {index}" in err, case, "brak ostrzezenia z obiema liczbami", err)
    check(f"{data} Record(s)" in out, case, "size", out)
    check(out.count("purge") >= 1 and "stored" not in out, case, "zapis przyjety", out)
    for file, content in files.items():
        check((root / file).exists() and (root / file).read_bytes() == content, case, "zmieniony plik", file)
    # Drugie otwarcie: po pierwszym brak pliku .meta moze juz byc pustym plikiem.
    _, err = xtrdb(f"open {name}")
    check(f"describes {index}" in err, case, "drugie otwarcie nie ostrzega", err)

    out, err = xtrdb(f"open {name}", "purge", "append", "status", "size")
    check("stored" in out and "1 Record(s)" in out, case, "purge nie odblokowal zapisu", out)
    out, err = xtrdb(f"open {name}", "size", "append", "status")
    check(err == "" and "1 Record(s)" in out and "stored" in out, case, "magazyn po purge", out, err)


# Uklad NULL: co trzeci rekord.
Path("d.txt").write_text("".join(("NULL" if n % 3 == 0 else str(n)) + "\n" for n in range(1, RECORDS + 21)))
Path("query.rql").write_text(PLAN)
for directory in (root, recorded):
    shutil.rmtree(directory, ignore_errors=True)
root.mkdir()
subprocess.run(["xretractor", "query.rql", "-r", "-f", "-k", "-m", str(RECORDS + 1)], check=True, timeout=60)
root.rename(recorded)

for name, tail in STREAMS.items():
    restore()
    meta, last = root / f"{name}.meta", root / tail
    assert described(meta) == RECORDS, (name, described(meta))
    good, err = xtrdb(f"open {name}", "size", "rlist 20", "append", "status")
    check(err == "" and "stored" in good, name, "zgodny magazyn", good, err)

    restore()
    meta.unlink()
    expect_warning(f"{name}: brak .meta", name, RECORDS, 0)

    restore()
    meta.write_bytes(b"")
    expect_warning(f"{name}: pusty .meta", name, RECORDS, 0)

    restore()
    meta.write_bytes(meta.read_bytes()[:-10 * ENTRY])
    expect_warning(f"{name}: .meta bez 10 wpisow", name, RECORDS, described(meta))

    restore()
    last.write_bytes(last.read_bytes()[:-4 * RECORD_SIZE])
    expect_warning(f"{name}: dane bez 4 rekordow", name, RECORDS - 4, RECORDS)

# Dane oproznione poza silnikiem: indeks opisuje rekordy, ktorych nie ma, ale open go nie kasuje.
restore()
(root / "g").write_bytes(b"")
expect_warning("g: puste dane", "g", 0, RECORDS)

# Strumien VOLATILE nigdy nie ma danych na dysku, wiec nie ma o czym ostrzegac.
restore()
if INDEX_IN_RAM:
    out, err = xtrdb("open v", "size", "meta", "append", "status")
    check(err == "", "v: ostrzezenie", err)
    check("0 Record(s)" in out and "meta file not found" in out and "stored" in out, "v: indeks albo zapis", out)
    check(not (root / "v.meta").exists(), "v: powstal .meta")
else:  # Indeks zostaje do odczytu.
    before = (root / "v.meta").read_bytes()
    out, err = xtrdb("open v", "size", "meta", "append", "status")
    check(err == "", "v: ostrzezenie", err)
    check(f"total records: {RECORDS}\n" in out and "stored" not in out, "v: indeks albo zapis", out)
    check((root / "v.meta").read_bytes() == before, "v: open zmienil .meta")
    out, _ = xtrdb("open v", "purge", "append", "status")
    check("stored" in out, "v: purge nie odblokowal zapisu", out)

# `xtrdb -s` nie otwiera magazynu: kod 0 i nic poza stdout, jak dotad.
restore()
(root / "g.meta").unlink()
done = subprocess.run(["xtrdb", "-n", "-s", "temp/g"], capture_output=True, text=True, timeout=20)
check(done.returncode == 0 and "warning" not in done.stderr and f"Records: {RECORDS}" in done.stdout, "-s", done)

assert not failures, "\n" + "\n".join(failures)
print("PASS")
