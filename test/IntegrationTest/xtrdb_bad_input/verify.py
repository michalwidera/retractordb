"""Bledne argumenty polecen xtrdb: komunikat, czytanie dalej, rekordy i bufor bez zmian (#707)."""
# covers: xtrdb.command.refused-argument~1, xtrdb.args.next-word~1, xtrdb.args.integer~1, xtrdb.args.field-value~1
# covers: xtrdb.args.refuse~1, xtrdb.position.flat~1, xtrdb.read.history~1, xtrdb.dropfile.closed-list~1, xtrdb.dropfile.remove-error~1
# covers: xtrdb.dropfile.target-path~1
import os
import shutil
import subprocess
import sys
from pathlib import Path

SCHEMA = "{ INTEGER i UINT u BYTE b FLOAT f DOUBLE d RATIONAL r STRING s[4] INTEGER v[3] INTEGER z }"
FIRST = "{ i:1 u:2 b:3 f:4.5 d:5.5 r:6/7 s:abc v:8 9 10 z:11 }"
SECOND = "{ i:-1 u:20 b:30 f:-4.5 d:55 r:-6/7 s:xyz v:80 90 100 z:110 }"
SIZE = ["2 Record(s)", "49 Byte(s) per record."]
failures = []


def check(condition, *details):
    if not condition:
        failures.append(" | ".join(str(detail) for detail in details))


def xtrdb(*commands, end="\n"):
    """Wiersze stdout sesji; stderr ma byc pusty, a kod wyjscia 0 takze po odmowie polecenia."""
    try:
        done = subprocess.run(["xtrdb", "-n"], input="\n".join(commands) + end, capture_output=True, text=True, timeout=20)
    except subprocess.TimeoutExpired:
        check(False, commands[-4:], "sesja nie skonczyla sie z koncem wejscia")
        return []
    # Build Debug zbiera pokrycie: po przebudowie libgcov zglasza na stderr niezgodne pliki .gcda.
    err = [line for line in done.stderr.splitlines() if not line.startswith("libgcov profiling error")]
    check(done.returncode == 0 and not err, commands[-4:], "kod wyjscia", done.returncode, *err[:2])
    return done.stdout.splitlines()


def sessions(cases):
    """Kazdy przypadek w swojej sesji; z --one-session (wariant pod valgrindem, gdzie start trwa 4 s) wszystkie w jednej."""
    return [cases] if "--one-session" in sys.argv else [[case] for case in cases]


def outputs(scripts, *opening):
    """Wyjscia kolejnych skryptow jednej sesji; znacznik za skryptem dowodzi, ze sesja czyta dalej."""
    out = xtrdb(*opening, *(line for script in scripts for line in (*script, "echo dalej")), "quit")
    for script in scripts:
        check(" dalej" in out, script, "sesja nie czyta dalej", out)
        size = out.index(" dalej") if " dalej" in out else len(out)
        yield out[:size]
        out = out[size + 1:]


def files():
    return {str(path): path.read_bytes() for path in Path(".").rglob("*") if path.is_file()}


def refused(cases, *opening, row):
    """Kazdy przypadek: jeden komunikat, nastepna linia wykonana, a status, bufor i pliki bez zmian."""
    for group in sessions(cases):
        before = files()
        scripts = [[command, "status", "printt"] for command, _ in group]
        for (command, message), out in zip(group, outputs(scripts, *opening)):
            check(len(out) == 3 and message in out[0] and out[1:] == ["fetched", row], command, out)
        after = files()
        changed = sorted(name for name in before.keys() | after.keys() if before.get(name) != after.get(name))
        check(not changed, "zmienione pliki", changed, [command for command, _ in group][:3])
        for name in changed:  # nastepny przypadek zaczyna od tych samych danych
            Path(name).write_bytes(before[name]) if name in before else Path(name).unlink()


shutil.rmtree("work", ignore_errors=True)
Path("work/dir").mkdir(parents=True)
os.chdir("work")

xtrdb(f"open a {SCHEMA}", "input i 1 u 2 b 3 f 4.5 d 5.5 r 6/7 s abc v 8 9 10 z 11", "append",
      "input i -1 u 20 b 30 f -4.5 d 55 r -6/7 s xyz v 80 90 100 z 110", "append", "quit")
assert xtrdb("open a", "list 2", "quit") == [FIRST, SECOND]

# Numer rekordu, liczba rekordow, pojemnosc i pozycja: cale slowo musi byc liczba dziesietna w zakresie.
cases = [(f"{command} {word}".rstrip(), f"{command}: ")
         for command in ("read", "rread", "list", "rlist", "write", "cap", "getpos", "setpos")
         for word in ("", "abc", "1.5", "0x1", "1abc", "99999999999999999999")]
cases += [(f"{command} {number}", message) for number in (-1, 2)
          for command, message in (("read", "record out of range - read"), ("rread", "record out of range - read"),
                                   ("write", "record out of range - Check append"))]
cases += [("list -1", "record out of range - list"), ("rlist -1", "record out of range - list"),
          ("cap -1", "cap: "), ("cap 65537", "cap: "), ("getpos -1", "getpos: "), ("getpos 11", "getpos: "),
          ("setpos -1 1", "setpos: "), ("setpos 11 1", "setpos: "), ("setpos 99 1", "setpos: ")]

# Wartosc pola: cale slowo w zapisie typu i w jego zakresie, tak samo w set, setpos i input.
for name, position, words in (("i", 0, ("", "abc", "12abc", "1.5", "0x1", "+-5", "2147483648", "99999999999")),
                              ("u", 1, ("-1", "4294967296", "abc")), ("b", 2, ("-1", "256", "A")),
                              ("f", 3, ("nan", "inf", "1e39", "1.5x")), ("d", 4, ("nan", "-inf", "1e400", "0x1p3", "1,5")),
                              ("r", 5, ("5", "1/0", "1/", "/2", "a/b", "1/2/3", "1/-2147483648", "-2147483648/-1")),
                              ("z", 10, ("-", "+"))):
    for word in words:
        cases += [(f"set {name} {word}".rstrip(), "set: "), (f"setpos {position} {word}".rstrip(), "setpos: ")]
        cases += [(f"input i 5 {name} {word}", "input: ")] if word else []
cases += [("set", "set: "), ("set nofield 5", "set: "), ("input nofield 5 i 1", "input: "),
          ("set v 1 2", "set: "), ("set v 1 2 x", "set: "), ("input i 5 v 1 2", "input: ")]
# Pole podane drugi raz zajmowalo miejsce pominietego, ktore zostawalo z poprzedniego rekordu (#744). Tablica to jedno pole.
cases += [(command, f"input: field '{name}' given twice") for name, command in (
    ("i", "input i 5 i 6 u 2 b 3 f 4.5 d 5.5 r 6/7 s abc v 8 9 10"), ("i", "input i 5 u 2 b 3 f 4.5 d 5.5 r 6/7 s abc v 8 9 10 i 6"),
    ("i", "input i 5\ni 6"), ("v", "input v 8 9 10 v 8 9 10 i 5"), ("v", "input i 5 v 8 9 10 v 8 9"))]
# Pozostale polecenia z argumentem: brakujacego nie wolno wziac z nastepnej linii.
cases += [("storage", "storage: "), ("policy", "policy: ")]
refused(cases, "open a", "read 1", row=SECOND)

# Zrodlo deklarowane: `cap -1` konczylo proces.
Path("src.txt").write_text("1\n2\nNULL\n")
Path("d.desc").write_text('{ INTEGER a REF "src.txt" TYPE TEXTSOURCE }')
refused([("cap -1", "cap: "), ("cap abc", "cap: "), ("cap 65537", "cap: "), ("rread abc", "rread: "),
         ("rread -1", "record out of range - read"), ("read -1", "record out of range - read")],
        "open d", "rread 0", row="{ a:1 }")

values = ["-7", "4294967295", "200", "1.5", "-2.25", "3/-4", "wxyz", "70", "-80", "90", "100"]
cases = [
    # Odmowa open zamyka magazyn: dalsze `append` nie moze trafic do poprzednio otwartego.
    (["open a", "read 1", "open", "append", "open a", "size"], ["unrecognized or missing file:", "unconnected", *SIZE]),
    (["open a", "read 1", "open { INTEGER a }", "append", "open a", "size"],
     ["unrecognized or missing file:{", "unconnected", *SIZE]),
    # Przy pojemnosci 1 `rread 1` jest odmowa, wiec odczyt dowodzi, ze `cap 3` zadzialalo.
    (["open d", "cap 3", "rread 0", "rread 0", "rread 1", "status"], ["fetched"]),
    # `rread N` cofa sie w historii i jej nie zmienia, takze po odmowie; do 0.1.16 kazdy odczyt dokladal do niej rekord.
    (["open d", "cap 3", "rread 0", "rread 0", "rread 0", "rread 1", "printt", "rread 2", "printt", "rread 0", "printt",
      "rread 1", "printt", "size", "rlist 3"],
     ["{ a:2 }", "{ a:1 }", "{ a:1 }", "{ a:null }", "4 Record(s)", "4 Byte(s) per record.", "{ a:1 }", "{ a:null }", "{ a:2 }"]),
    (["open d", "cap 3", "rread 0", "read 0", "status", "rread 9", "status", "rlist 1", "size"],
     ["read: storage::read: cannot read directly from a declared (DEVICE/TEXTSOURCE) storage", "error",
      "read: storage::revRead: recordIndexFromBack 9 >= circularBuffer_.capacity() 3 in 'src.txt'", "error",
      "{ a:1 }", "1 Record(s)", "4 Byte(s) per record."]),
    (["open d", "cap 65536", "cap 0", "rread 0", "printt"], ["{ a:1 }"]),
    (["open d", "rread 0", "rread 0", "rread 0", "printt", "getpos 0", "set a 5", "getpos 0"], ["{ a:null }", "a: null", "5"]),
    # Poprawne argumenty dzialaja jak dotad, takze gdy nastepne polecenie stoi w tej samej linii.
    (["open a", "read 0 printt set i 5 printt"], [FIRST, FIRST.replace("i:1", "i:5")]),
    (["open a\r", "read 1\r", "set i +7\r", "printt\r"], [SECOND.replace("i:-1", "i:7")]),
    (["open a", "list 5"], [FIRST, SECOND, "record out of range - list command"]),
    # Pozycja to element rekordu splaszczonego: v zajmuje 7-9, z stoi na 10. Kazdy typ w zapisie takim jak w set.
    (["open a", *(f"setpos {position} {value}" for position, value in enumerate(values)), "status", "printt",
      *(f"getpos {position}" for position in range(len(values)))],
     ["changed", "{ i:-7 u:4294967295 b:200 f:1.5 d:-2.25 r:-3/4 s:wxyz v:70 -80 90 z:100 }", *values[:5], "-3/4", *values[6:]]),
    # input: pary moga stac w kolejnych liniach, a pola konfiguracyjne schematu nie sa wartosciami do wpisania.
    (["open a", "input", "i 1", "u 2 b 3", "f 4.5", "d 5.5", "r 6/7", "s abc", "v 8 9 10", "z 11", "status", "printt"],
     ["changed", FIRST]),
    (["open q { INTEGER a INTEGER b RETENTION 3 2 }", "input a 5 b 6", "append", "size", "list 1"],
     ["1 Record(s)", "8 Byte(s) per record.", "{ a:5 b:6 }"]),
    (["open w { INTEGER a INTEGER v[2] RETENTION 3 2 }", "input v 5 6 v 7 8", "input v 5 6 a 1", "append", "size", "list 1"],
     ["input: field 'v' given twice", "1 Record(s)", "12 Byte(s) per record.", "{ a:1 v:5 6 }"]),
    # Po odmowie dziala poprawne input, z polami w dowolnej kolejnosci.
    (["open a", "read 1", "input i 5 i 6", "input z 11 v 8 9 10 s abc r 6/7", "d 5.5 f 4.5 b 3 u 2 i 1", "status", "printt"],
     ["input: field 'i' given twice", "changed", FIRST]),
    # hex dotyczy wartosci pol calkowitych, nie numerow rekordow ani rozmiarow w schemacie.
    (["open n { INTEGER a STRING t[16] }", *(line for n in range(17) for line in (f"set a {n}", "append")), "hex", "set a fF",
      "printt", "descc", "read 10", "dec", "printt", "hex", "set a 0x1F", "dec", "printt"],
     ["{ a:000000ff t: }", "{ INTEGER a STRING t[16] }", "{ a:10 t: }", "{ a:31 t: }"]),
    (["open a", "read 1", "hex", "set b 100", "set u -1", "set d 10", "setpos 5 a/b", "dec", "printt"],
     ["set: '100' is not a valid BYTE value", "set: '-1' is not a valid UINT value",
      SECOND.replace("d:55", "d:10").replace("-6/7", "10/11")]),
    (["dropfile nofile } echo ta sama linia"], [" ta sama linia"])]
for group in sessions(cases):
    for (script, expected), out in zip(group, outputs([script for script, _ in group])):
        check(out == expected, script, out)

# dropfile: lista bez `}` w tej samej linii niczego nie kasuje, a nieudane usuniecie nie konczy sesji.
# Po `storage` nazwa wzgledna oznacza plik w magazynie, a katalog magazynu na jej poczatku nie jest dodawany drugi raz.
# Do 0.1.18 wystarczylo, ze nazwa magazynu wystapila gdziekolwiek w nazwie pliku: `inputdir` i `dir2/x` ginely
# z katalogu biezacego (#741). Przypadki bez `storage` stoja pierwsze, bo w jednej sesji nie da sie go cofnac.
cwd = os.getcwd()
for group in sessions([
        (["dropfile f1 f2", "open a", "size"], "dropfile: ", []),
        (["dropfile f1", "open a { INTEGER a }"], "dropfile: ", []),
        (["dropfile f1 f2}"], "dropfile: ", []),
        (["dropfile"], "dropfile: ", []),
        (["dropfile { f1 f2 }"], None, ["f1", "f2"]),
        (["dropfile f1 f2 }"], None, ["f1", "f2"]),
        (["dropfile nofile }"], None, []),
        (["dropfile dir f1 }"], "'dir'", ["f1"]),
        (["dropfile dir/z }"], None, ["dir/z"]),
        (["storage dir", "dropfile inner }"], None, ["dir/inner"]),
        (["storage dir", "dropfile inputdir }"], None, ["dir/inputdir"]),
        (["storage dir/", "dropfile inputdir }"], None, ["dir/inputdir"]),
        (["storage ./dir", "dropfile inputdir }"], None, ["dir/inputdir"]),
        ([f"storage {cwd}/dir", "dropfile inputdir }"], None, ["dir/inputdir"]),
        (["storage dir", "dropfile onlydir }"], None, []),
        (["storage dir", "dropfile dir2/x }"], None, ["dir/dir2/x"]),
        (["storage dir", "dropfile dir/x }"], None, ["dir/x"]),
        (["storage dir", "dropfile ./dir/x }"], None, ["dir/x"]),
        (["storage dir/", "dropfile dir/x }"], None, ["dir/x"]),
        (["storage ./dir", "dropfile dir/x }"], None, ["dir/x"]),
        (["storage dir", "dropfile dir/dir/x }"], None, ["dir/dir/x"]),
        (["storage dir", "dropfile dir/../x }"], None, ["dir/x"]),  # dir/dir/../x, nie ./x
        (["storage dir", "dropfile inputdir y", "dropfile dir/z }"], "dropfile: ", ["dir/z"]),
        (["storage dir", "dropfile { inputdir onlydir dir/x dir2/x y }"], None, ["dir/inputdir", "dir/x", "dir/dir2/x", "dir/y"]),
        # Wyjscie z magazynu tylko na wyrazne zyczenie: `..` na poczatku, tak jak w open, albo sciezka bezwzgledna.
        (["storage dir", "dropfile ../x }"], None, ["x"]),
        (["storage dir", f"dropfile {cwd}/inputdir }}"], None, ["inputdir"])]):
    for name in ("f1", "f2", "{", "}", "inputdir", "onlydir", "x", "y", "dir2/x", "dir/inner", "dir/inputdir", "dir/x", "dir/y",
                 "dir/z", "dir/dir/x", "dir/dir2/x"):
        Path(name).parent.mkdir(parents=True, exist_ok=True)
        Path(name).write_text(name)
    left = files()
    for (script, message, removed), out in zip(group, outputs([script for script, *_ in group])):
        check(message in out[0] if message and out else out == [] and not message, script, "komunikat", out)
        left = {name: content for name, content in left.items() if name not in removed}
    check(files() == left, [script for script, *_ in group], "pliki", sorted(left.keys() ^ files().keys()))
Path("f1").write_text("f1")
xtrdb("open a", "dropfile f1", end="")
check(Path("f1").exists(), "dropfile na koncu wejscia")
check(xtrdb("open a", "list 2", "quit") == [FIRST, SECOND], "rekordy po wszystkich odmowach")

assert not failures, f"\n{len(failures)} bledow\n" + "\n".join(failures)
print("PASS")
