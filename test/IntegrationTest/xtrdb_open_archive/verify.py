"""Archiwum ROTATION w xtrdb: te same rekordy i NULL-e co przed rotacja, bez zmiany plikow (#707)."""
# covers: storage.storage.15~1, storagepaths.storage-paths.3~2, storagerotation.parse-archive-name.1~1
import shutil
import subprocess
from pathlib import Path

RECORDS = 40
PLAN = """STORAGE 'temp'
DECLARE d INTEGER STREAM src, 1/100 TEXTFILE 'd.txt'
SELECT src[0] STREAM g FROM src
SELECT src[0] STREAM s FROM src STORAGE DIRECT
SELECT src[0] STREAM r FROM src RETENTION 10 2
SELECT src[0] STREAM v FROM src VOLATILE
"""
root = Path("temp")
failures = []


def check(condition, *details):
    if not condition:
        failures.append(" | ".join(str(detail) for detail in details))


def xtrdb(*commands, last="quit"):
    script = "\n".join(["storage temp", *commands, last, ""])
    done = subprocess.run(["xtrdb", "-n"], input=script, capture_output=True, text=True, timeout=20)
    check(done.returncode == 0, "kod wyjscia", done.returncode, commands)
    # Build Debug zbiera pokrycie: po przebudowie libgcov zglasza na stderr niezgodne pliki .gcda.
    err = [line for line in done.stderr.splitlines() if not line.startswith("libgcov profiling error")]
    return done.stdout, "\n".join(err)


def engine(rql):
    Path("query.rql").write_text(rql)
    subprocess.run(["xretractor", "query.rql", "-r", "-f", "-k", "-m", str(RECORDS + 1)], check=True, timeout=60)


def files():
    return {file.name: file.read_bytes() for file in root.iterdir()}


def view(name):
    """Rekordy i indeks; `meta` bez pierwszego wiersza, bo ten podaje nazwe pliku."""
    out, err = xtrdb(f"open {name}", "size", "rlist 20", "meta")
    return [line for line in out.splitlines() if not line.startswith("meta: ")], err


Path("d.txt").write_text("".join(("NULL" if n % 3 == 0 else str(n)) + "\n" for n in range(1, RECORDS + 21)))
shutil.rmtree(root, ignore_errors=True)
root.mkdir()
engine(PLAN)

# Nadpisanie tworzy oba cienie (.shadow, .meta.shadow): rekord 24 mial wartosc 25, a dostaje NULL i odwrotnie.
for name in ("g", "s", "r"):
    out, _ = xtrdb(f"open {name}", "read 23", "write 24", "read 21", "write 26")
    check("error" not in out, name, "nadpisanie", out)
expected = {name: view(name) for name in ("g", "s", "r")}
for name, (lines, err) in expected.items():
    assert f"{RECORDS} Record(s)" in lines and any("null" in line for line in lines) and err == "", (name, lines, err)
    assert f"{{ {name}_0:null }}" in lines, lines

# Pierwszy start z ROTATION archiwizuje zastane pliki pod .old0, a zamkniecie sesji swoje pod .old1.
engine("ROTATION 'temp/counter'\n" + PLAN)
for file in ("g.old0", "g.shadow.old0", "g.meta.old0", "g.meta.shadow.old0", "r_segment_2.shadow.old0", "g.old1"):
    assert (root / file).exists(), (file, sorted(files()))
rotated = files()

for name, before in expected.items():
    check(view(f"{name}.old0") == before, name, "archiwum rozni sie od magazynu sprzed rotacji", view(f"{name}.old0"), before)
    lines, err = view(f"{name}.old1")
    check(f"{RECORDS} Record(s)" in lines and err == "", name, ".old1", lines, err)
    out, _ = xtrdb(f"open {name}.old0", "append", "status", "write 24", "status", "purge", "rox", "metaraw", "size")
    check("stored" not in out and out.count("read-only") >= 4, name, "archiwum przyjelo zapis", out)
    check(f"{RECORDS} Record(s)" in out and "entries: " in out, name, "po odmowach", out)
    xtrdb(f"open {name}.old0", last="quitdrop")
check(files() == rotated, "xtrdb zmienil katalog z archiwami", sorted(files().keys() ^ rotated.keys()),
      [file for file in rotated if files().get(file) != rotated[file]])

# Archiwum, ktorego nie ma: numer bez plikow, strumien VOLATILE, zrodlo deklarowane, brak deskryptora.
for name in ("g.old77", "s.old77", "r.old77", "v.old0", "src.old0", "nothing.old0"):
    before = files()
    out, _ = xtrdb(f"open {name}", "size")
    check("open: " in out and "unconnected" in out, name, "open nie odmowil", out)
    check(files() == before, name, "open utworzyl pliki", sorted(files().keys() - before.keys()))
    for file in files().keys() - before.keys():
        (root / file).unlink()

# Archiwum bez indeksu i z urwanym rekordem na koncu: ostrzezenie, pelne rekordy, zadnej naprawy na dysku.
(root / "g.meta.old0").unlink()
with (root / "g.old0").open("ab") as data:
    data.write(b"\1\2")
before = files()
lines, err = view("g.old0")
check(f"{RECORDS} record(s)" in err and "describes 0" in err and "purge" not in err, "archiwum bez .meta", err)
check(f"{RECORDS} Record(s)" in lines, "archiwum z urwanym rekordem", lines)
check(files() == before, "odczyt zmienil uszkodzone archiwum")

# Archiwum to tylko .old<cyfry> na koncu nazwy; inna nazwa z tym napisem to zwykly magazyn.
xtrdb("open x.older { INTEGER a }", "append")
check({"x.older", "x.older.desc", "x.older.meta"} <= files().keys(), "x.older", sorted(files()))

assert not failures, "\n" + "\n".join(failures)
print("PASS")
