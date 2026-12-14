"""Lekki odczyt zrodla RQL: to, czego listing `-c` nie niesie (etap E1).

Numery decyzji (Dn), ustalen (Fn), etapow (En), sekcji i regul notacji objasnia README.md w tym katalogu.

Listing kompilatora (`plan.py`) wstawia wartosci stalych LET w miejsce nazw i nie pokazuje
wartosci poczatkowych zmiennych VAR. Tabliczka LET i komorki szyny stanu (sekcja 08
notacji) potrzebuja obu, a plakietki parametrow - nazw. Ten modul czyta wiec tylko:

- `LET NAZWA [: TYP] = wartosc` i `VAR NAZWA [: TYP] = wartosc`,
- `RULE nazwa ON strumien WHEN warunek DO akcja` (tekst warunku i akcji z nazwami `?NAZWA`),
- nazwy strumieni z `DECLARE ... STREAM nazwa` i `SELECT ... STREAM nazwa[...]`: pierscien
  graniczny z podpisem dostaje tylko nazwa ze zrodla (decyzja D4), a nie wezel posredni
  kompilatora,
- instrukcje SELECT podzielone na liste pol i wyrazenie FROM: nazwe LET dla wartosci z listingu
  szuka sie w obrebie jednej instrukcji i jej czesci (decyzja D10),
- tekst kart (etap E5b, D30): pozycje listy SELECT, wiersze warunku i akcji reguly oraz odcinki
  wiersza z plakietkami `?NAZWA`.

Wiersze logiczne powstaja tak jak w `readLogicalLines()` silnika (RQLParser.cpp): wiersz,
ktorego pierwszym niebialym znakiem jest `#`, jest komentarzem; wiersz konczacy sie `\\`
sklejany jest z nastepnym przez spacje. Dodatkowo znikaja komentarze leksera `//...` i
`/* ... */` poza literalami w apostrofach.
"""

from __future__ import annotations

import re
from dataclasses import dataclass, field
from fractions import Fraction


@dataclass
class Constant:
    """LET albo VAR: nazwa, jawny typ (albo None) i wartosc jak w zrodle."""

    name: str
    type: str | None
    text: str

    @property
    def value(self) -> Fraction:
        return Fraction(re.sub(r"\s+", "", self.text))


@dataclass
class RuleText:
    name: str
    stream: str
    when: str
    action: str  # tekst po DO, np. `SET ?COMP = 1` albo `DUMP -?DUMP_BEFORE TO ?DUMP_AFTER`
    line: int  # wiersz pliku, na ktorym zaczyna sie instrukcja

    @property
    def kind(self) -> str:
        return self.action.split(None, 1)[0].upper()


@dataclass
class Selection:
    """Instrukcja `SELECT columns STREAM stream[family] FROM source`.

    `source` to samo wyrazenie strumieniowe: bez czesci po nim (FILE, RETENTION, VOLATILE,
    PERSISTENT, STORAGE). `family` to tekst rozmiaru rodziny z nawiasu albo None.
    """

    stream: str
    family: str | None
    columns: str
    source: str
    line: int


@dataclass
class Source:
    lets: list[Constant] = field(default_factory=list)
    vars: list[Constant] = field(default_factory=list)
    rules: list[RuleText] = field(default_factory=list)
    declared: list[str] = field(default_factory=list)  # DECLARE ... STREAM nazwa
    selected: list[str] = field(default_factory=list)  # SELECT ... STREAM nazwa
    selections: list[Selection] = field(default_factory=list)

    def let(self, name: str) -> Constant:
        return next(c for c in self.lets if c.name == name)

    def var(self, name: str) -> Constant:
        return next(c for c in self.vars if c.name == name)

    def selection(self, stream: str) -> Selection | None:
        return next((s for s in self.selections if s.stream == stream), None)


def _strip_lexer_comments(line: str) -> str:
    """Usuwa `//...` i `/* ... */` poza literalami w apostrofach."""
    out: list[str] = []
    i, n, quoted = 0, len(line), False
    while i < n:
        ch = line[i]
        if quoted:
            out.append(ch)
            if ch == "'":
                quoted = False
            i += 1
        elif ch == "'":
            quoted = True
            out.append(ch)
            i += 1
        elif line.startswith("//", i):
            break
        elif line.startswith("/*", i):
            end = line.find("*/", i + 2)
            i = n if end < 0 else end + 2
            out.append(" ")
        else:
            out.append(ch)
            i += 1
    return "".join(out)


def logical_lines(text: str) -> list[tuple[str, int]]:
    """Instrukcje pliku z numerem wiersza, na ktorym sie zaczynaja (jak readLogicalLines)."""
    result: list[tuple[str, int]] = []
    accumulated, first = "", 0
    for physical, line in enumerate(text.splitlines(), start=1):
        visible = line.lstrip(" \t\r")
        if not visible or visible.startswith("#"):
            continue
        if first == 0:
            first = physical
        if line.endswith("\\"):
            accumulated += line[:-1] + " "
            continue
        accumulated += line
        result.append((_strip_lexer_comments(accumulated).strip(), first))
        accumulated, first = "", 0
    # Kontynuacja `\` w ostatnim wierszu pliku: silnik jej nie domyka i instrukcja przepada.
    return result


_VALUE = r"-?\s*(?:\d+\s*/\s*\d+|\d+\.\d*|\.\d+|\d+)"
_CONST = re.compile(rf"^(?P<kw>LET|VAR)\s+(?P<name>[A-Za-z_][A-Za-z0-9_]*)\s*(?::\s*(?P<type>\w+)\s*)?=\s*(?P<value>{_VALUE})\s*$", re.IGNORECASE)
_RULE = re.compile(r"^RULE\s+(?P<name>[\w$]+)\s+ON\s+(?P<stream>[\w$]+)\s+WHEN\s+(?P<when>.*?)\s+DO\s+(?P<action>.*?)\s*$", re.IGNORECASE)
_STREAM_NAME = re.compile(r"\bSTREAM\s+(?P<name>[A-Za-z_][A-Za-z_$0-9]*)", re.IGNORECASE)
_SELECT = re.compile(
    r"^SELECT\s+(?P<columns>.*?)\s+STREAM\s+(?P<name>[A-Za-z_][A-Za-z_$0-9]*)\s*(?:\[\s*(?P<family>[^\]]*?)\s*\])?"
    r"\s+FROM\s+(?P<source>.*)$",
    re.IGNORECASE,
)
# Czesci select_statement z RQL.g4, ktore stoja po wyrazeniu FROM.
_SELECT_TAIL = re.compile(r"\s(?:FILE|RETENTION|VOLATILE|PERSISTENT|STORAGE)\b", re.IGNORECASE)
_CONST_REF = re.compile(r"\?([A-Za-z][A-Za-z_0-9]*)")


class SourceError(Exception):
    pass


def _outside_quotes(text: str) -> str:
    """Tekst z literalami w apostrofach zamienionymi na spacje (te same pozycje znakow)."""
    out, quoted = [], False
    for ch in text:
        if ch == "'":
            quoted = not quoted
            out.append(ch)
        else:
            out.append(" " if quoted else ch)
    return "".join(out)


def const_refs(text: str) -> list[str]:
    """Nazwy `?NAZWA` (LET albo VAR) w kolejnosci wystapien, poza literalami w apostrofach."""
    return _CONST_REF.findall(_outside_quotes(text))


# --- tekst kart (etap E5b, D30, D33, D34) -----------------------------------------------------


def _collapse(text: str) -> str:
    """Ciagi bialych znakow poza literalami w apostrofach zamienione na jedna spacje."""
    out: list[str] = []
    quoted = False
    for ch in text.strip():
        if ch == "'":
            quoted = not quoted
        if not quoted and ch.isspace():
            if out and out[-1] == " ":
                continue
            ch = " "
        out.append(ch)
    return "".join(out)


_TOP_WORD = re.compile(r"\s(AND|OR)\s", re.IGNORECASE)


def _top_level(text: str) -> list[bool]:
    """Dla kazdej pozycji: czy znak stoi na najwyzszym poziomie (poza nawiasami i apostrofami)."""
    out: list[bool] = []
    depth, quoted = 0, False
    for ch in text:
        if ch == "'":
            quoted = not quoted
            out.append(False)
            continue
        if quoted:
            out.append(False)
            continue
        if ch in ")]":
            depth -= 1
        out.append(depth == 0)
        if ch in "([":
            depth += 1
    return out


def select_items(columns: str) -> list[str]:
    """Pozycje listy SELECT: podzial po przecinkach najwyzszego poziomu (karta pol, D30)."""
    text = _collapse(columns)
    top = _top_level(text)
    items, start = [], 0
    for i, ch in enumerate(text):
        if ch == "," and top[i]:
            items.append(text[start:i].strip())
            start = i + 1
    items.append(text[start:].strip())
    return items


def rule_lines(rule: RuleText) -> list[str]:
    """Wiersze karty reguly (D30, D33): `WHEN ...` lamane przed AND i OR najwyzszego poziomu, potem
    `DO ...`. Kazdy wiersz zaczyna sie slowem kluczowym; dlugi wiersz sie nie lamie (D34)."""
    text = _collapse(rule.when)
    top = _top_level(text)
    lines, start, keyword = [], 0, "WHEN"
    for m in _TOP_WORD.finditer(text):
        if not top[m.start()] or not top[m.end() - 1]:
            continue
        lines.append(f"{keyword} {text[start:m.start()].strip()}")
        keyword, start = m[1].upper(), m.end()
    lines.append(f"{keyword} {text[start:].strip()}")
    return lines + [f"DO {_collapse(rule.action)}"]


def segments(text: str) -> list[tuple[str, str]]:
    """Wiersz karty jako odcinki: (`text`, tekst) i (`ref`, NAZWA) dla kazdego `?NAZWA` poza
    literalami w apostrofach (plakietka w wierszu, regula 10)."""
    out: list[tuple[str, str]] = []
    pos = 0
    for m in _CONST_REF.finditer(_outside_quotes(text)):
        if m.start() > pos:
            out.append(("text", text[pos:m.start()]))
        out.append(("ref", m[1]))
        pos = m.end()
    if pos < len(text):
        out.append(("text", text[pos:]))
    return out


def _selection(stmt: str, line: int) -> Selection:
    # Dopasowanie na tekscie z zamaskowanymi literalami w apostrofach (zachowuje pozycje znakow),
    # wiec napisy zawierajace `STREAM` albo `FROM` nie przerywaja listy pol.
    m = _SELECT.match(_outside_quotes(stmt))
    if not m:
        raise SourceError(f"line {line}: unrecognised SELECT: {stmt!r}")
    columns = stmt[m.start("columns"):m.end("columns")].strip()
    name = stmt[m.start("name"):m.end("name")]
    family = stmt[m.start("family"):m.end("family")].strip() if m.group("family") is not None else None
    expr = stmt[m.start("source"):m.end("source")]
    tail = _SELECT_TAIL.search(_outside_quotes(expr))
    if tail:
        expr = expr[: tail.start()]
    return Selection(name, family or None, columns, expr.strip(), line)


def parse(text: str) -> Source:
    src = Source()
    for stmt, line in logical_lines(text):
        keyword = stmt.split(None, 1)[0].upper() if stmt else ""
        if keyword in ("LET", "VAR"):
            m = _CONST.match(stmt)
            if not m:
                raise SourceError(f"line {line}: unrecognised {keyword}: {stmt!r}")
            value = re.sub(r"\s+", "", m["value"])
            const = Constant(m["name"], m["type"].upper() if m["type"] else None, value)
            (src.lets if keyword == "LET" else src.vars).append(const)
        elif keyword == "RULE":
            m = _RULE.match(_outside_quotes(stmt))
            if not m:
                raise SourceError(f"line {line}: unrecognised RULE: {stmt!r}")
            src.rules.append(RuleText(
                stmt[m.start("name"):m.end("name")],
                stmt[m.start("stream"):m.end("stream")],
                stmt[m.start("when"):m.end("when")].strip(),
                stmt[m.start("action"):m.end("action")].strip(),
                line,
            ))
        elif keyword in ("DECLARE", "SELECT"):
            m = _STREAM_NAME.search(_outside_quotes(stmt))
            if not m:
                raise SourceError(f"line {line}: {keyword} without STREAM name: {stmt!r}")
            name = stmt[m.start("name"):m.end("name")]
            if keyword == "DECLARE":
                src.declared.append(name)
            else:
                src.selected.append(name)
                src.selections.append(_selection(stmt, line))
    return src


def load(rql_path: str) -> Source:
    with open(rql_path, encoding="utf-8") as fh:
        return parse(fh.read())
