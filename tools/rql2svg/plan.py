"""Model planu zapytania z wyjscia `xretractor <plik> -c` (etap E1).

Numery decyzji (Dn), ustalen (Fn), etapow (En), sekcji i regul notacji objasnia README.md w tym katalogu.

Narzedzie nie powtarza gramatyki RQL: rozwijanie wyrazen w FROM, wezly posrednie kompilatora
(`STREAM_ADD_...`, `STREAM_AGSE_...`) i interwaly Delta liczy kompilator, a ten modul tylko czyta
jego listing. Format listingu wypisuje `presenter::onlyCompileShowProgram()` w
`src/retractor/lib/presenter.cpp`; silnik pilnuje go testami `pattern.txt`.

Ksztalt listingu (wciecia to tabulatory):

    :STORAGE<T>temp/                       dyrektywa (bez interwalu)
    nazwa(D)[<T>tail=n][<T>origin=n][<T>plik][<T>timeout=D]
    <T>:- PUSH_STREAM(wejscie)             program strumienia, notacja stosowa
    <T>:- STREAM_AGSE(8,200)               operator z argumentem w nawiasie
    <T>:- PUSH_VAL(1/2)                    argument operatora '&' i '%' (osobny token)
    <T>pole: TYP[N]                        pole schematu (opcjonalny wymiar tablicy albo napisu)
    <T><T>PUSH_ID(nazwa[0])                program pola
    <T>WINDOW i: zrodlo[slot] rows=n       grupa okna rekordowego, pod nia jej program
    <T>RULE nazwa                          regula, pod nia warunek i akcja
    <T><T>DO DUMP -1 TO 1 RETENTION 64     akcja DUMP / SYSTEM
    <T><T>DO SET ?ZMIENNA =                akcja SET, pod nia program prawej strony

Czego listing NIE niesie: nazw stalych LET (kompilator wstawia wartosci, `PUSH_VAL(50)` zamiast
`?T_ON`) ani wartosci poczatkowych VAR. Te czyta `source.py` ze zrodla RQL.
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
import tempfile
from dataclasses import dataclass, field
from fractions import Fraction
from functools import cache

XRETRACTOR_ENV = "RQL2SVG_XRETRACTOR"


class PlanError(Exception):
    """Listing nie daje sie odczytac albo kompilator odmowil."""


@dataclass(frozen=True)
class Token:
    """Jeden krok programu stosowego: polecenie i surowy argument z nawiasu (albo None)."""

    op: str
    arg: str | None = None

    def __str__(self) -> str:
        return self.op if self.arg is None else f"{self.op}({self.arg})"


@dataclass
class Field:
    name: str
    type: str
    program: list[Token] = field(default_factory=list)
    size: int | None = None

    @property
    def width(self) -> int:
        """Liczba elementow plaskich jak `rdb::flatElementCount`: STRING[N] to jeden napis."""
        return 1 if self.size is None or self.type == "STRING" else self.size


@dataclass
class Window:
    """Grupa okna rekordowego: `WINDOW i: zrodlo[slot] rows=n` i program jej argumentu."""

    index: int
    source: str
    slot: int | None
    rows: int
    program: list[Token] = field(default_factory=list)


@dataclass
class Rule:
    """Regula RULE w strumieniu ON. `action` to DUMP, SYSTEM albo SET."""

    name: str
    condition: list[Token] = field(default_factory=list)
    action: str = ""
    dump_back: int | None = None  # tak jak wypisuje kompilator: zwykle ujemne (`-1`)
    dump_forward: int | None = None
    retention: int | None = None
    command: str | None = None  # DO SYSTEM
    target: str | None = None  # DO SET: nazwa zmiennej VAR bez `?`
    value: list[Token] = field(default_factory=list)  # DO SET: program prawej strony


@dataclass
class Stream:
    name: str
    delta: Fraction
    tail: int = 0  # W: poczatkowe sloty bez zdefiniowanego wyniku
    origin: int = 0  # O: indeks pierwszego istniejacego rekordu
    filename: str | None = None
    timeout: Fraction | None = None
    program: list[Token] = field(default_factory=list)
    fields: list[Field] = field(default_factory=list)
    windows: list[Window] = field(default_factory=list)
    rules: list[Rule] = field(default_factory=list)

    @property
    def is_source(self) -> bool:
        """Strumien zadeklarowany (DECLARE) nie ma programu strumienia."""
        return not self.program

    @property
    def inputs(self) -> list[str]:
        """Nazwy strumieni wejsciowych w kolejnosci operandow (porty a, b)."""
        return [t.arg for t in self.program if t.op == "PUSH_STREAM" and t.arg is not None]

    @property
    def operators(self) -> list[Token]:
        """Kroki programu poza operandami: `STREAM_ADD`, `STREAM_AGSE(8,200)`, ..."""
        return [t for t in self.program if t.op not in ("PUSH_STREAM", "PUSH_VAL")]

    @property
    def width(self) -> int:
        """Liczba elementow plaskich schematu strumienia (jak `rdb::flatElementCount`)."""
        return sum(f.width for f in self.fields)


@dataclass
class Plan:
    directives: dict[str, str] = field(default_factory=dict)  # ':STORAGE' -> 'temp/'
    streams: list[Stream] = field(default_factory=list)  # w kolejnosci listingu

    def stream(self, name: str) -> Stream:
        for s in self.streams:
            if s.name == name:
                return s
        raise KeyError(name)

    @property
    def names(self) -> list[str]:
        return [s.name for s in self.streams]


_TOKEN = re.compile(r"^(?P<op>[A-Z_][A-Z_0-9]*)(?:\((?P<arg>.*)\))?$")
_HEADER = re.compile(r"^(?P<name>[^\t(]+)\((?P<delta>-?\d+/\d+)\)$")
_WINDOW = re.compile(r"^WINDOW (?P<index>\d+): (?P<source>.+?)(?:\[(?P<slot>\d+)\])? rows=(?P<rows>\d+)$")
_DUMP = re.compile(r"^DO DUMP (?P<back>-?\d+) TO (?P<forward>-?\d+)(?: RETENTION (?P<ret>\d+))?$")
_SYSTEM = re.compile(r"^DO SYSTEM '(?P<cmd>.*)'$")
_SET = re.compile(r"^DO SET \?(?P<target>\S+) =$")
_FIELD = re.compile(r"^(?P<name>[^\t:]+): (?P<type>[A-Z_][A-Z_0-9]*)(?:\[(?P<size>[1-9]\d*)\])?$")


def _token(text: str, lineno: int) -> Token:
    m = _TOKEN.match(text)
    if not m:
        raise PlanError(f"line {lineno}: not a program token: {text!r}")
    return Token(m["op"], m["arg"])


def parse(text: str) -> Plan:
    """Model planu z tekstu listingu `-c`."""
    plan = Plan()
    stream: Stream | None = None
    # Wlasciciel wierszy na glebokosci 2: pole, okno albo regula (i w niej warunek lub SET).
    owner: Field | Window | Rule | None = None
    in_set_value = False

    for lineno, raw in enumerate(text.splitlines(), start=1):
        if not raw.strip():
            continue
        depth = len(raw) - len(raw.lstrip("\t"))
        line = raw[depth:]

        if depth == 0:
            owner, in_set_value = None, False
            if line.startswith(":"):
                key, _, value = line.partition("\t")
                plan.directives[key] = value
                stream = None
                continue
            head, *attrs = line.split("\t")
            m = _HEADER.match(head)
            if not m:
                raise PlanError(f"line {lineno}: not a stream header: {line!r}")
            try:
                delta = Fraction(m["delta"])
            except (ValueError, ZeroDivisionError) as exc:
                raise PlanError(f"line {lineno}: invalid stream delta {m['delta']!r}") from exc
            stream = Stream(m["name"], delta)
            for attr in attrs:
                try:
                    if attr.startswith("tail="):
                        stream.tail = int(attr[5:])
                    elif attr.startswith("origin="):
                        stream.origin = int(attr[7:])
                    elif attr.startswith("timeout="):
                        stream.timeout = Fraction(attr[8:])
                    elif stream.filename is None:
                        stream.filename = attr
                    else:
                        raise PlanError(f"line {lineno}: unexpected header attribute {attr!r}")
                except (ValueError, ZeroDivisionError) as exc:
                    raise PlanError(f"line {lineno}: invalid header attribute {attr!r}") from exc
            plan.streams.append(stream)
            continue

        if stream is None:
            raise PlanError(f"line {lineno}: indented line outside a stream: {raw!r}")

        if depth == 1:
            in_set_value = False
            if line.startswith(":- "):
                if stream.fields or stream.windows or stream.rules:
                    raise PlanError(f"line {lineno}: stream program after its schema: {line!r}")
                stream.program.append(_token(line[3:], lineno))
                owner = None
            elif line.startswith("RULE "):
                owner = Rule(line[5:])
                stream.rules.append(owner)
            elif (m := _WINDOW.match(line)) is not None:
                owner = Window(int(m["index"]), m["source"], int(m["slot"]) if m["slot"] else None, int(m["rows"]))
                stream.windows.append(owner)
            elif (m := _FIELD.match(line)) is not None:
                size = int(m["size"]) if m["size"] is not None else None
                owner = Field(m["name"], m["type"], size=size)
                stream.fields.append(owner)
            else:
                raise PlanError(f"line {lineno}: unknown line: {line!r}")
            continue

        if depth == 2 and owner is not None:
            if isinstance(owner, Rule):
                if line.startswith("DO "):
                    if owner.action:
                        raise PlanError(f"line {lineno}: second action in rule {owner.name}")
                    if (m := _DUMP.match(line)) is not None:
                        owner.action = "DUMP"
                        owner.dump_back, owner.dump_forward = int(m["back"]), int(m["forward"])
                        owner.retention = int(m["ret"]) if m["ret"] else None
                    elif (m := _SYSTEM.match(line)) is not None:
                        owner.action, owner.command = "SYSTEM", m["cmd"]
                    elif (m := _SET.match(line)) is not None:
                        owner.action, owner.target = "SET", m["target"]
                        in_set_value = True
                    else:
                        raise PlanError(f"line {lineno}: unknown rule action: {line!r}")
                elif in_set_value:
                    owner.value.append(_token(line, lineno))
                elif owner.action:
                    raise PlanError(f"line {lineno}: token after rule action: {line!r}")
                else:
                    owner.condition.append(_token(line, lineno))
            else:
                owner.program.append(_token(line, lineno))
            continue

        raise PlanError(f"line {lineno}: unexpected indentation: {raw!r}")

    for s in plan.streams:
        for r in s.rules:
            if not r.action:
                raise PlanError(f"rule {r.name} in stream {s.name} has no action")
    return plan


def xretractor_path(explicit: str | None = None) -> str:
    """Program kompilatora: argument, zmienna RQL2SVG_XRETRACTOR albo `xretractor` z PATH."""
    candidate = explicit or os.environ.get(XRETRACTOR_ENV) or "xretractor"
    found = shutil.which(candidate)
    if found is None:
        raise PlanError(f"xretractor not found: {candidate} (install it with `ninja install` in retractordb)")
    # Kompilator rusza z innego cwd, takze gdy wskazano go sciezka wzgledna.
    return os.path.abspath(found)


def compile_listing(rql_path: str, xretractor: str | None = None) -> str:
    """Tekst `xretractor <plik> -c`, uruchomionego w pustym katalogu tymczasowym.

    Katalog tymczasowy, bo `:STORAGE` w zapytaniu jest sciezka wzgledna wobec cwd, a narzedzie
    nie ma prawa zostawiac sladow obok zrodla ani w katalogu wywolania.
    """
    exe = xretractor_path(xretractor)
    path = os.path.abspath(rql_path)
    if not os.path.isfile(path):
        raise PlanError(f"no such file: {rql_path}")
    with tempfile.TemporaryDirectory(prefix="rql2svg-") as work:
        proc = subprocess.run([exe, path, "-c"], cwd=work, capture_output=True, text=True, check=False)
    if proc.returncode != 0:
        detail = (proc.stderr or proc.stdout).strip()
        raise PlanError(f"{exe} {rql_path} -c exited with {proc.returncode}: {detail}")
    return proc.stdout


@cache
def _lists_field_dimensions(exe: str) -> bool:
    """W starym listingu tablica wyglada jak skalar. Sprawdz format raz na kompilator."""
    with tempfile.TemporaryDirectory(prefix="rql2svg-") as work:
        path = os.path.join(work, "dimensions.rql")
        with open(path, "w", encoding="ascii") as fh:
            fh.write("DECLARE a INTEGER[2], s STRING[3] STREAM src, 1 TEXTFILE 'src.txt'\n")
        probe = parse(compile_listing(path, exe))
    return [(f.type, f.size) for s in probe.streams for f in s.fields] == [("INTEGER", 2), ("STRING", 3)]


def load(rql_path: str, xretractor: str | None = None) -> Plan:
    """Model planu pliku RQL."""
    exe = xretractor_path(xretractor)
    if not _lists_field_dimensions(exe):
        raise PlanError(f"{exe} -c does not report field dimensions (INTEGER[2], STRING[3]). "
                        f"Update xretractor or set {XRETRACTOR_ENV} to a compatible executable.")
    return parse(compile_listing(rql_path, exe))
