"""`quitdrop` i `rox` usuwaja wszystkie pliki bazy, a nowa baza o tej nazwie zaczyna od zera (#707)."""
# covers: xtrdb.rox.flip~1, storage.storage.2~2
import os
import shutil
import subprocess
from pathlib import Path

failures = []


def check(condition, *details):
    if not condition:
        failures.append(" | ".join(str(detail) for detail in details))


def xtrdb(*commands):
    done = subprocess.run(["xtrdb", "-n"], input="\n".join((*commands, "")), capture_output=True, text=True, timeout=20)
    # Build Debug zbiera pokrycie: po przebudowie libgcov zglasza na stderr niezgodne pliki .gcda.
    err = [line for line in done.stderr.splitlines() if not line.startswith("libgcov profiling error")]
    check(done.returncode == 0 and not err, commands, "kod wyjscia", done.returncode, *err[:2])
    return done.stdout.splitlines()


def files():
    return sorted(path.name for path in Path(".").iterdir())


shutil.rmtree("work", ignore_errors=True)
Path("work").mkdir()
os.chdir("work")
Path("src.txt").write_text("1\n")

for tail, opened in (("", ["o", "o.desc", "o.meta", "o.meta.shadow", "o.shadow"]),
                     (" RETENTION 2 3", ["o.desc", "o.meta", "o.meta.shadow", "o_segment_0", "o_segment_0.shadow",
                                         "o_segment_1", "o_segment_1.shadow"])):
    schema = f"open o {{ INTEGER a{tail} }}"
    # Baza z nadpisanym rekordem 2: oba cienie istnieja. Nowa baza o tej nazwie ma przeczytac wlasne wartosci.
    fill = [schema, "size", *(line for n in (1, 2, 3) for line in (f"set a {n}", "append")), "list 3", "set a 9", "write 2"]
    fresh = ["0 Record(s)", "4 Byte(s) per record.", "{ a:1 }", "{ a:2 }", "{ a:3 }"]
    # `rox` przelacza usuwanie przy wyjsciu, a kazde `open` zaczyna od wylaczonego.
    for ending, kept in ((["quit"], True), (["quitdrop"], False), (["rox", "quit"], False), (["rox", "rox", "quit"], True),
                         (["rox", "rox", "rox"], False), (["rox", "open o", "quit"], None)):
        out = xtrdb(*fill, *ending)
        if kept is None:  # pierwszy magazyn mial wlaczone usuwanie, wiec drugie open nie ma czego otworzyc
            check(out == [*fresh, "open: no descriptor file for 'o' and no schema - use: open o { <schema> }"], ending, out)
        else:
            check(out == fresh, tail, ending, out)
        check(files() == (sorted([*opened, "src.txt"]) if kept else ["src.txt"]), tail, ending, files())
        for name in files():
            if name != "src.txt":
                Path(name).unlink()

assert not failures, f"\n{len(failures)} bledow\n" + "\n".join(failures)
print("PASS")
