"""Graf znakow notacji i kontrole regul 01-12 (etap E2).

Numery decyzji (Dn), ustalen (Fn), etapow (En), sekcji i regul notacji objasnia README.md w tym katalogu.

Wejscie to model E1: `plan.Plan` z listingu `xretractor -c` i `source.Source` ze zrodla RQL.
Wyjscie to graf znakow notacji algebry strumieni bez geometrii (te
dokladaja etapy E3-E5) oraz lista ostrzezen z numerem reguly notacji.

Znaki toru (sekcje 02 i 02b notacji):

- efemeryda: strumien DECLARE, korzen planu, z podpisem nazwy;
- pierscien operatora: jeden na strumien z operatorem strumieniowym. Kompilator sam rozbija
  lancuchy na osobne strumienie (`STREAM_AGSE_8_200_x`, potem `MAX`), wiec strumien ma najwyzej
  jeden operator;
- pierscien graniczny: strumien nazwany ze `SELECT ... STREAM` (D4). Przy strumieniu z operatorem
  stoi za pierscieniem operatora, jak F za `>` w sekcji 04. Strumien z jednym wejsciem bez
  operatora (projekcja) ma tylko ten znak, jak status i hour_tick w sekcji 08b (D8);
- kropka strukturalna: strumien czytany przez wiecej niz jednego konsumenta (regula 02);
- ujscie: za kazdym strumieniem bez konsumenta (D11).

Odcinek toru niesie port wejscia (a, b albo in), tempo, liczbe pol, O i W oraz znaczniki, czy
stoi na nim stempel tempa i ukosnik wiazki. Stempel stoi za korzeniem i za operatorem, ktory
ustala tempo (`#`, `+`, `&`, `%`, `-`, `@`); `>`, redukcje, pierscien graniczny i kropka tempo
dziedzicza, jak w sekcji 04 (bez stempla za `>` i za F). Ukosnik stoi za korzeniem, za `#`, `+`,
`@` i redukcja oraz za pierscieniem granicznym, ktory zmienia liczbe pol.

Warstwa stanu (sekcja 08) bez geometrii: wiersze tabliczki LET, komorki VAR, romby RULE z numerem
wedlug kolejnosci w zrodle (regula 12) i linie sterowania DO SET (regula 11).

Rodzina `nazwa$k` to k osobnych torow z podpisem `nazwa[k]` (D9). Parametr operatora trafia do
plakietki; nazwe LET dopasowuje sie w obrebie instrukcji zrodla (D10).

Uzycie: `python3 graph.py plik.rql...` wypisuje ostrzezenia; kod wyjscia 1, gdy jakies sa.
"""

from __future__ import annotations

import re
import sys
from collections import Counter, defaultdict
from dataclasses import dataclass, field
from fractions import Fraction

import plan
import source

EPHEMERAL, OPERATOR, BOUNDARY, DOT, SINK = "ephemeral", "operator", "boundary", "dot", "sink"

DELTA = "\u0394"
GLYPH = {
    "STREAM_HASH": "#",
    "STREAM_ADD": "+",
    "STREAM_DEHASH_DIV": "&",
    "STREAM_DEHASH_MOD": "%",
    "STREAM_SUBTRACT": "\u2212",
    "STREAM_TIMEMOVE": ">",
    "STREAM_AGSE": "@",
    # Redukcje (D3): blekitny pierscien z glifem nazwy.
    "STREAM_MIN": "min",
    "STREAM_MAX": "max",
    "STREAM_SUM": "\u03a3",
    "STREAM_AVG": "avg",
}
BINARY = {"STREAM_HASH", "STREAM_ADD"}
DEHASH = {"STREAM_DEHASH_DIV", "STREAM_DEHASH_MOD"}
REDUCTIONS = {"STREAM_MIN", "STREAM_MAX", "STREAM_SUM", "STREAM_AVG"}
# Operatory, ktore ustalaja tempo wyniku: za nimi stoi stempel.
SETS_TEMPO = BINARY | DEHASH | {"STREAM_SUBTRACT", "STREAM_AGSE"}
# Operatory, ktore ustalaja liczbe pol wyniku: za nimi stoi ukosnik.
SETS_WIDTH = BINARY | REDUCTIONS | {"STREAM_AGSE"}
# Parametry wymierne kazdego operatora (regula 06), w kolejnosci argumentow, z rola z sekcji 02.
PARAMS = {
    "STREAM_TIMEMOVE": ("m",),
    "STREAM_AGSE": ("k", "L"),
    "STREAM_SUBTRACT": (DELTA,),
    "STREAM_DEHASH_DIV": (DELTA + "b",),
    "STREAM_DEHASH_MOD": (DELTA + "a",),
}

_MEMBER = re.compile(r"^(?P<base>.+)\$(?P<index>\d+)$")
_LITERAL = re.compile(r"(?<![\w?$.])(\d+(?:\.\d+)?(?:/\d+)?)(?![\w.])")
_BRACKETS = re.compile(r"\[[^\]]*\]")
_DUMP_TEXT = re.compile(r"^DUMP\s+(?P<back>.+?)\s+TO\s+(?P<forward>.+?)(?:\s+RETENTION\b.*)?$", re.IGNORECASE)


class GraphError(Exception):
    """Model planu, ktorego graf nie da sie zbudowac (to nie jest ostrzezenie reguly)."""


@dataclass(frozen=True)
class Family:
    """Czlonek rodziny `SELECT ... STREAM name[size]` (D9)."""

    name: str
    index: int
    size: int


@dataclass
class Param:
    """Plakietka parametru: rola z sekcji 02, wartosc z listingu i nazwa LET (D10) albo None."""

    role: str
    value: Fraction
    let: str | None = None
    # Niejednoznacznosc D10: kilka nazw LET o tej wartosci albo nazwa obok literalu ("literal").
    candidates: tuple[str, ...] = ()


@dataclass
class Sign:
    id: str
    kind: str
    stream: str  # strumien listingu, do ktorego nalezy znak
    label: str | None = None  # podpis efemerydy i pierscienia granicznego
    glyph: str | None = None
    op: str | None = None  # token kompilatora pierscienia operatora
    params: list[Param] = field(default_factory=list)
    family: Family | None = None
    windows: int = 0  # okna rekordowe listy SELECT (D8; znak okna nie istnieje, sekcja 10)


@dataclass
class Segment:
    """Odcinek toru. `src` None to wolny koniec toru: wejscie bez definicji albo brak argumentu."""

    src: str | None
    dst: str
    port: str  # a, b, in; nadmiarowe wejscia: x3, x4, ...
    stream: str | None  # strumien niesiony przez odcinek; None przy brakujacym argumencie
    delta: Fraction | None = None
    fields: int | None = None
    origin: int = 0
    tail: int = 0
    stamp: bool = False
    bundle: bool = False


@dataclass
class RuleSign:
    """Romb RULE na odczepie od znaku strumienia ON."""

    name: str
    stream: str
    sign: str | None
    number: int | None  # kolejnosc w zrodle (regula 12); None, gdy reguly nie ma w zrodle
    action: str  # DUMP, SYSTEM albo SET
    target: str | None = None  # DO SET: komorka VAR
    dump: tuple[int, int] | None = None
    dump_lets: tuple[str | None, str | None] = (None, None)  # nazwy LET zakresu DUMP (D10)
    dump_negated: tuple[bool, bool] = (False, False)  # czy w zrodle przed ?LET stoi znak minus

    @property
    def external(self) -> bool:
        """DO DUMP i DO SYSTEM dotykaja swiata poza planem: czerwony grot pelny (sekcja 08)."""
        return self.action in ("DUMP", "SYSTEM")


@dataclass(frozen=True)
class Control:
    """Linia sterowania DO SET: od rombu reguly do komorki VAR."""

    rule: str
    var: str


@dataclass(frozen=True)
class Finding:
    rule: str  # numer reguly notacji, 01..12
    subject: str
    message: str

    def __str__(self) -> str:
        return f"[{self.rule}] {self.subject}: {self.message}"


@dataclass
class Graph:
    model: plan.Plan
    text: source.Source
    signs: list[Sign] = field(default_factory=list)
    segments: list[Segment] = field(default_factory=list)
    rules: list[RuleSign] = field(default_factory=list)
    controls: list[Control] = field(default_factory=list)
    head: dict[str, str] = field(default_factory=dict)  # strumien -> znak, do ktorego wchodza wejscia
    tail: dict[str, str] = field(default_factory=dict)  # strumien -> znak, z ktorego wychodzi wynik

    @property
    def lets(self) -> list[source.Constant]:
        return self.text.lets

    @property
    def vars(self) -> list[source.Constant]:
        return self.text.vars

    @property
    def numbered(self) -> bool:
        """Numer w rombie zamiast `?` tylko przy wiecej niz jednej regule (sekcja 08, regula 12)."""
        return len(self.rules) > 1

    def sign(self, sign_id: str) -> Sign:
        for s in self.signs:
            if s.id == sign_id:
                return s
        raise KeyError(sign_id)

    def outgoing(self, sign_id: str) -> list[Segment]:
        return [s for s in self.segments if s.src == sign_id]

    def incoming(self, sign_id: str) -> list[Segment]:
        """Odcinki wchodzace w kolejnosci portow (a przed b)."""
        return sorted((s for s in self.segments if s.dst == sign_id), key=lambda s: _port_key(s.port))


def _port_key(port: str) -> tuple[int, str]:
    return ({"a": 0, "b": 1, "in": 0}.get(port, 2), port)


def is_intermediate(name: str, named: set[str] | None = None) -> bool:
    """Wezel posredni kompilatora (D4): bez pierscienia granicznego i bez podpisu.

    Strumien o nazwie z prefiksem `STREAM_` zadeklarowany lub wybrany jawnie w zrodle
    (`named`) zachowuje swoj pierscien graniczny i podpis.
    """
    if not name.startswith("STREAM_"):
        return False
    if named is None:
        return True
    if name in named:
        return False
    m = _MEMBER.match(name)
    return not (m and m["base"] in named)


def base_name(name: str, named: set[str] | None = None) -> str:
    """Nazwa strumienia w zrodle: czlonek rodziny `x$k` to `x`."""
    m = _MEMBER.match(name)
    return m["base"] if m and not is_intermediate(name, named) else name


def operator_width(op: str, inputs: list[int | None], params: list[Param]) -> int | None:
    """Liczba pol wyniku operatora z liczby pol wejsc (query.cpp: descriptorFrom)."""
    if not inputs or any(w is None for w in inputs):
        return None
    if op == "STREAM_ADD":
        return sum(w for w in inputs if w is not None) if len(inputs) == 2 else None
    if op == "STREAM_AGSE":
        return abs(int(params[1].value)) if len(params) == 2 else None
    if op in REDUCTIONS:
        return 1
    return inputs[0]  # #, &, %, -, >: schemat pierwszego wejscia


def expected_delta(op: str | None, deltas: list[Fraction], widths: list[int | None],
                   params: list[Param]) -> Fraction | None:
    """Tempo wyniku ze wzoru wezla w sekcji 02 notacji (to samo liczy compiler.cpp)."""
    if op is None:  # projekcja: tempo wejscia
        return deltas[0] if len(deltas) == 1 else None
    if op in BINARY:
        if len(deltas) != 2:
            return None
        a, b = deltas
        return a * b / (a + b) if op == "STREAM_HASH" else min(a, b)
    if len(deltas) != 1:
        return None
    (d,) = deltas
    values = [p.value for p in params]
    if op in REDUCTIONS or op == "STREAM_TIMEMOVE":
        return d
    if op == "STREAM_SUBTRACT":
        return values[0] if len(values) == 1 else None
    if op in DEHASH:
        if len(values) != 1 or values[0] <= d:
            return None
        return d * values[0] / (values[0] - d)
    if op == "STREAM_AGSE":
        if len(values) != 2 or not widths or not widths[0]:
            return None
        return d * values[0] / widths[0]
    return None


def _params(stream: plan.Stream, op: plan.Token) -> list[Param]:
    """Parametry z listingu: argument w nawiasie, a dla `&` i `%` osobny token PUSH_VAL."""
    if op.op in DEHASH:
        texts = [t.arg for t in stream.program if t.op == "PUSH_VAL" and t.arg is not None]
    elif op.arg is not None:
        texts = [x.strip() for x in op.arg.split(",")]
    else:
        texts = []
    roles = PARAMS.get(op.op, ())
    params = []
    for i, text in enumerate(texts):
        try:
            value = Fraction(text)
        except (ValueError, ZeroDivisionError) as exc:
            raise GraphError(f"stream {stream.name}: parameter {text!r} of {op} is not a number") from exc
        params.append(Param(roles[i] if i < len(roles) else f"p{i + 1}", value))
    return params


def _literals(text: str) -> list[Fraction]:
    return [Fraction(x) for x in _LITERAL.findall(text)]


def _resolve_let(param: Param, texts: list[str], lets: dict[str, source.Constant]) -> None:
    """D10: nazwa LET o wartosci parametru, ktora stoi w wyrazeniu FROM tej samej instrukcji.

    Indeksy w nawiasach (`x[?AXIS]`, `x[0]`) nie sa parametrami operatora, wiec znikaja przed
    szukaniem. Remis w FROM daje liczbe i ostrzezenie: kolejnosc wezlow posrednich w listingu nie
    musi odpowiadac kolejnosci w tekscie.
    """
    names: list[str] = []
    literal = False
    for text in texts:
        bare = _BRACKETS.sub("[]", text)
        for name in source.const_refs(bare):
            const = lets.get(name)
            if const is not None and const.value == param.value and name not in names:
                names.append(name)
        literal = literal or param.value in _literals(bare)
    if len(names) == 1 and not literal:
        param.let = names[0]
    elif len(names) + int(literal) > 1:
        param.candidates = tuple(names) + (("literal",) if literal else ())


def _dump_lets(text: source.RuleText | None,
               lets: dict[str, source.Constant]) -> tuple[tuple[str | None, str | None], tuple[bool, bool]]:
    """D10 dla `DO DUMP a TO b`: o nazwie decyduje pozycja przed TO i po TO, a nie wartosc.
    Zwraca pary (nazwy LET, czy przed ?NAZWA stal znak minus w zrodle)."""
    if text is None:
        return (None, None), (False, False)
    m = _DUMP_TEXT.match(text.action)
    if not m:
        return (None, None), (False, False)
    names: list[str | None] = []
    negs: list[bool] = []
    for side in (m["back"], m["forward"]):
        refs = source.const_refs(side)
        if len(refs) == 1 and refs[0] in lets:
            names.append(refs[0])
            negs.append(side.strip().startswith("-"))
        else:
            names.append(None)
            negs.append(False)
    return (names[0], names[1]), (negs[0], negs[1])


def build(model: plan.Plan, text: source.Source) -> Graph:
    """Graf znakow planu. Bledny model nie przerywa budowy: kontrole zglaszaja go w `check`."""
    g = Graph(model, text)
    streams = {s.name: s for s in model.streams}
    widths = {s.name: s.width for s in model.streams}
    lets = {c.name: c for c in text.lets}
    named = set(text.declared) | set(text.selected)
    members = Counter(base_name(n, named) for n in streams if base_name(n, named) != n)

    # 1. Znaki kazdego strumienia.
    for s in model.streams:
        ops = s.operators
        if len(ops) > 1:
            raise GraphError(f"stream {s.name} has {len(ops)} stream operators; the compiler splits chains")
        fam = None
        m = _MEMBER.match(s.name)
        inter = is_intermediate(s.name, named)
        if m and not inter:
            fam = Family(m["base"], int(m["index"]), members[m["base"]])
        label = None if inter else (f"{fam.name}[{fam.index}]" if fam else s.name)
        if s.is_source:
            sid = "e:" + s.name
            g.signs.append(Sign(sid, EPHEMERAL, s.name, label=label, family=fam))
            g.head[s.name] = g.tail[s.name] = sid
            continue
        if ops:
            op = ops[0]
            ring = Sign("o:" + s.name, OPERATOR, s.name, glyph=GLYPH.get(op.op, op.op), op=op.op,
                        params=_params(s, op))
            g.signs.append(ring)
            g.head[s.name] = g.tail[s.name] = ring.id
            if label is None:
                ring.windows = len(s.windows)
                continue
            boundary = Sign("b:" + s.name, BOUNDARY, s.name, label=label, family=fam, windows=len(s.windows))
            g.signs.append(boundary)
            g.tail[s.name] = boundary.id
            continue
        # Projekcja (D8): sam pierscien graniczny. Strumien posredni bez operatora dostaje pusty
        # podpis i ostrzezenie reguly 10.
        boundary = Sign("b:" + s.name, BOUNDARY, s.name, label=label, family=fam, windows=len(s.windows))
        g.signs.append(boundary)
        g.head[s.name] = g.tail[s.name] = boundary.id

    # 2. Wejscia: porty w kolejnosci operandow programu, wolne konce przy braku definicji.
    consumers: dict[str, list[tuple[str, str]]] = defaultdict(list)
    feeds: list[Segment] = []  # odcinki wejsciowe bez zrodla (wolne konce), dopisywane na koncu
    for s in model.streams:
        if s.is_source:
            continue
        op = s.operators[0].op if s.operators else None
        arity = 2 if op in BINARY else 1
        ports = ["a", "b"] if op in BINARY else ["in"]
        inputs = s.inputs
        for i in range(max(arity, len(inputs))):
            port = ports[i] if i < len(ports) else f"x{i + 1}"
            name = inputs[i] if i < len(inputs) else None
            if name is not None and name in streams:
                consumers[name].append((s.name, port))
            else:
                feeds.append(Segment(None, g.head[s.name], port, name))

    # 3. Wynik kazdego strumienia: odcinek wewnetrzny operator -> pierscien graniczny, potem
    #    ujscie, jeden konsument albo kropka z rozgalezieniem.
    def carry(s: plan.Stream, src_id: str, dst_id: str, port: str, fields: int | None = None,
              stamp: bool = False, bundle: bool = False) -> None:
        width = widths[s.name] if fields is None else fields
        g.segments.append(Segment(src_id, dst_id, port, s.name, s.delta, width, s.origin, s.tail, stamp, bundle))

    for s in model.streams:
        head, tail = g.head[s.name], g.tail[s.name]
        last = g.sign(tail)
        if last.kind == EPHEMERAL:
            stamp = bundle = True
        elif last.kind == OPERATOR:
            stamp, bundle = last.op in SETS_TEMPO, last.op in SETS_WIDTH
        else:
            stamp = False
            if head != tail:  # strumien nazwany z operatorem: odcinek wewnetrzny
                ring = g.sign(head)
                inner = operator_width(ring.op or "", _input_widths(s, widths, streams), ring.params)
                before = widths[s.name] if inner is None else inner
                carry(s, head, tail, "in", before, stamp=ring.op in SETS_TEMPO, bundle=ring.op in SETS_WIDTH)
            else:
                ins = _input_widths(s, widths, streams)
                before = ins[0] if len(ins) == 1 else None
            bundle = before != widths[s.name]
        targets = consumers.get(s.name, [])
        if not targets:
            sink = Sign("s:" + s.name, SINK, s.name)
            g.signs.append(sink)
            carry(s, tail, sink.id, "in", stamp=stamp, bundle=bundle)
        elif len(targets) == 1:
            consumer, port = targets[0]
            carry(s, tail, g.head[consumer], port, stamp=stamp, bundle=bundle)
        else:
            dot = Sign("d:" + s.name, DOT, s.name)
            g.signs.append(dot)
            carry(s, tail, dot.id, "in", stamp=stamp, bundle=bundle)
            for consumer, port in targets:
                carry(s, dot.id, g.head[consumer], port)
    g.segments.extend(feeds)

    # 4. Nazwy LET na plakietkach (D10): instrukcja strumienia nazwanego albo, dla wezla
    #    posredniego, instrukcje jego nazwanych konsumentow.
    readers: dict[str, list[str]] = defaultdict(list)
    for name, cons in consumers.items():
        readers[name] = [c for c, _ in cons]
    for ring in (x for x in g.signs if x.kind == OPERATOR and x.params):
        owners = _owners(ring.stream, readers, named)
        texts = [sel.source for o in owners if (sel := text.selection(o)) is not None]
        for p in ring.params:
            _resolve_let(p, texts, lets)

    # 5. Warstwa stanu: romby wedlug kolejnosci w zrodle, linie sterowania DO SET.
    by_name = {r.name: r for r in text.rules}
    order = {r.name: i for i, r in enumerate(sorted(text.rules, key=lambda r: r.line), start=1)}
    for s in model.streams:
        for r in s.rules:
            dump = (r.dump_back, r.dump_forward) if r.action == "DUMP" else None
            d_lets, d_negs = _dump_lets(by_name.get(r.name), lets) if dump else ((None, None), (False, False))
            g.rules.append(RuleSign(r.name, s.name, g.tail.get(s.name), order.get(r.name), r.action, r.target,
                                    dump, d_lets, d_negs))
            if r.action == "SET" and r.target:
                g.controls.append(Control(r.name, r.target))
    g.rules.sort(key=lambda r: (r.number is None, r.number or 0))
    return g


def _input_widths(s: plan.Stream, widths: dict[str, int], streams: dict[str, plan.Stream]) -> list[int | None]:
    return [widths[n] if n in streams else None for n in s.inputs]


def _owners(stream: str, readers: dict[str, list[str]], named: set[str] | None = None) -> list[str]:
    """Nazwy instrukcji zrodla, do ktorych nalezy znak strumienia (bez rodzinnego `$k`)."""
    if not is_intermediate(stream, named):
        return [base_name(stream, named)]
    out: list[str] = []
    seen = {stream}
    stack = list(readers.get(stream, []))
    while stack:
        name = stack.pop(0)
        if name in seen:
            continue
        seen.add(name)
        if is_intermediate(name, named):
            stack.extend(readers.get(name, []))
        elif base_name(name, named) not in out:
            out.append(base_name(name, named))
    return out


# --- kontrole -------------------------------------------------------------------------------


def check(g: Graph) -> list[Finding]:
    """Ostrzezenia regul notacji, ktore da sie sprawdzic bez geometrii."""
    out: list[Finding] = []
    _check_path(g, out)
    _check_branching(g, out)
    _check_ports(g, out)
    _check_schemas(g, out)
    _check_tempo(g, out)
    _check_params(g, out)
    _check_direction(g, out)
    _check_names(g, out)
    _check_rule_effects(g, out)
    _check_rule_order(g, out)
    return out


def _subject(g: Graph, sign_id: str | None) -> str:
    return "?" if sign_id is None else g.sign(sign_id).stream


def _check_path(g: Graph, out: list[Finding]) -> None:
    """01 DROGA: wolny koniec toru i znak poza droga od korzenia do ujscia."""
    for seg in g.segments:
        if seg.src is None:
            who = _subject(g, seg.dst)
            if seg.stream is None:
                out.append(Finding("01", who, f"missing argument {seg.port}: free end of track"))
            else:
                out.append(Finding("01", who, f"input {seg.stream} is not defined: free end of track"))
    forward = _reach(g, [s.id for s in g.signs if s.kind == EPHEMERAL], lambda x: x.src, lambda x: x.dst)
    backward = _reach(g, [s.id for s in g.signs if s.kind == SINK], lambda x: x.dst, lambda x: x.src)
    for s in g.signs:
        if s.id not in forward:
            out.append(Finding("01", s.stream, f"{s.kind} {s.id} is not on a path from a root"))
        if s.id not in backward:
            out.append(Finding("01", s.stream, f"{s.kind} {s.id} is not on a path to an outlet"))


def _reach(g: Graph, start: list[str], frm, to) -> set[str]:
    seen = set(start)
    stack = list(start)
    while stack:
        here = stack.pop()
        for seg in g.segments:
            if frm(seg) == here and to(seg) is not None and to(seg) not in seen:
                seen.add(to(seg))
                stack.append(to(seg))
    return seen


def _check_branching(g: Graph, out: list[Finding]) -> None:
    """02 ROZGALEZIENIE: tor rozdziela sie wylacznie na kropce strukturalnej."""
    for s in g.signs:
        n = len(g.outgoing(s.id))
        if s.kind != DOT and n > 1:
            out.append(Finding("02", s.stream, f"{s.kind} {s.id} splits into {n} tracks without a structural dot"))
        if s.kind == DOT and n < 2:
            out.append(Finding("02", s.stream, f"structural dot {s.id} does not branch ({n} track)"))


def _check_ports(g: Graph, out: list[Finding]) -> None:
    """03 PORTY: # i + maja dokladnie wloty a i b, operator jednoargumentowy jedno wejscie."""
    for s in g.signs:
        if s.kind not in (OPERATOR, BOUNDARY) or g.head.get(s.stream) != s.id:
            continue
        # Wolny koniec toru tez niesie swoj port, wiec brak argumentu nie zmienia listy portow.
        ports = [x.port for x in g.incoming(s.id)]
        expected = ["a", "b"] if s.op in BINARY else ["in"]
        if ports != expected:
            what = s.glyph or "projection"
            out.append(Finding("03", s.stream, f"{what} has inputs on ports {ports}, expected {expected}"))


def _check_schemas(g: Graph, out: list[Finding]) -> None:
    """04 ZGODNOSC SCHEMATOW: # z ta sama liczba pol, liczba pol wezla posredniego zgodna z dzialaniem."""
    for s in g.signs:
        if s.kind != OPERATOR:
            continue
        ins = [x.fields for x in g.incoming(s.id) if x.src is not None]
        if s.op == "STREAM_HASH" and len(ins) == 2 and ins[0] != ins[1]:
            out.append(Finding("04", s.stream, f"# joins {ins[0]} and {ins[1]} fields"))
        if is_intermediate(s.stream, set(g.text.declared) | set(g.text.selected)) and len(ins) == len(g.incoming(s.id)):
            expected = operator_width(s.op or "", ins, s.params)
            listed = g.model.stream(s.stream).width
            if expected is not None and expected != listed:
                out.append(Finding("04", s.stream, f"{s.glyph} gives {listed} fields, expected {expected}"))


def _check_tempo(g: Graph, out: list[Finding]) -> None:
    """05 TEMPO OKRESLONE: stempel albo dziedziczenie tej samej wartosci; wzor z sekcji 02."""
    for seg in g.segments:
        if seg.src is None:
            continue
        who = _subject(g, seg.src)
        if seg.delta is None or seg.delta <= 0:
            out.append(Finding("05", who, f"segment {seg.src} -> {seg.dst} has no positive tempo"))
            continue
        if seg.stamp:
            continue
        before = g.incoming(seg.src)
        if any(x.src is None for x in before):
            continue  # wolny koniec toru zglasza regula 01
        if len(before) != 1:
            out.append(Finding("05", who, f"segment {seg.src} -> {seg.dst} inherits tempo from "
                                          f"{len(before)} segments"))
        elif before[0].delta != seg.delta:
            out.append(Finding("05", who, f"tempo changes from {before[0].delta} to {seg.delta} without a stamp"))
    for s in g.signs:
        if s.kind not in (OPERATOR, BOUNDARY) or g.head.get(s.stream) != s.id:
            continue
        ins = g.incoming(s.id)
        if any(x.src is None or x.delta is None for x in ins):
            continue
        if s.op in DEHASH and len(ins) == 1 and len(s.params) == 1 and s.params[0].value <= ins[0].delta:
            out.append(Finding("05", s.stream, f"{s.glyph} parameter {s.params[0].value} is not greater than "
                                               f"input tempo {ins[0].delta}"))
            continue
        want = expected_delta(s.op, [x.delta for x in ins], [x.fields for x in ins], s.params)
        have = g.model.stream(s.stream).delta
        if want is not None and want != have:
            out.append(Finding("05", s.stream, f"tempo {have} differs from the section 02 formula ({want})"))


def _check_params(g: Graph, out: list[Finding]) -> None:
    """06 PARAMETR POD WEZLEM: liczba plakietek operatora; parametr nigdy jako drugie wejscie."""
    for s in g.signs:
        if s.kind != OPERATOR:
            continue
        roles = PARAMS.get(s.op or "", ())
        if len(s.params) != len(roles):
            out.append(Finding("06", s.stream, f"{s.glyph} has {len(s.params)} parameters, expected {len(roles)}"))
        values = sum(1 for t in g.model.stream(s.stream).program if t.op == "PUSH_VAL")
        if values != (1 if s.op in DEHASH else 0):
            out.append(Finding("06", s.stream, f"{s.glyph} takes {values} value operands in its stream program"))


def _check_direction(g: Graph, out: list[Finding]) -> None:
    """07 KIERUNEK: przeplyw bez cykli (tor nie wraca w lewo sprawdza rozklad, etap E3)."""
    indegree = {s.id: 0 for s in g.signs}
    for seg in g.segments:
        if seg.src is not None:
            indegree[seg.dst] += 1
    ready = [i for i, n in indegree.items() if n == 0]
    while ready:
        here = ready.pop()
        for seg in g.outgoing(here):
            indegree[seg.dst] -= 1
            if indegree[seg.dst] == 0:
                ready.append(seg.dst)
    looped = sorted({g.sign(i).stream for i, n in indegree.items() if n > 0})
    if looped:
        out.append(Finding("07", looped[0], f"cycle through streams {', '.join(looped)}"))


def _check_names(g: Graph, out: list[Finding]) -> None:
    """10 ODCZYT PRZEZ NAZWE: podpis, ?NAZWA, cel SET i nazwa plakietki maja definicje."""
    declared, selected = set(g.text.declared), set(g.text.selected)
    for s in g.signs:
        if s.kind == EPHEMERAL and s.stream not in declared:
            out.append(Finding("10", s.stream, "source stream is not declared in the RQL file"))
        if s.kind == BOUNDARY:
            if s.label is None:
                out.append(Finding("10", s.stream, "intermediate stream without operator has no name to show"))
            elif base_name(s.stream, declared | selected) not in selected:
                out.append(Finding("10", s.stream, "named stream is not selected in the RQL file"))
        for p in s.params:
            if p.candidates:
                out.append(Finding("10", s.stream, f"{p.role} = {p.value} matches {', '.join(p.candidates)}; "
                                                   "the badge shows the number"))
    defined = {c.name for c in g.lets} | {c.name for c in g.vars}
    texts = [(sel.stream, sel.columns + " " + sel.source) for sel in g.text.selections]
    texts += [(r.name, r.when + " " + r.action) for r in g.text.rules]
    for owner, body in texts:
        for name in dict.fromkeys(source.const_refs(body)):
            if name not in defined:
                out.append(Finding("10", owner, f"?{name} has no LET or VAR definition"))
    variables = {c.name for c in g.vars}
    for c in g.controls:
        if c.var not in variables:
            out.append(Finding("10", c.rule, f"DO SET writes ?{c.var}, which is not a VAR"))
    lets = {c.name: c for c in g.lets}
    for r in g.rules:
        if r.sign is None:
            out.append(Finding("10", r.name, f"rule is ON {r.stream}, which is not a stream of the plan"))
        if r.dump is None:
            continue
        for name, neg, value in zip(r.dump_lets, r.dump_negated, r.dump):
            if name is None:
                continue
            expected = -lets[name].value if neg else lets[name].value
            if expected != value:
                prefix = "-" if neg else ""
                out.append(Finding("10", r.name, f"DUMP range {value} does not match {prefix}?{name} = "
                                                 f"{lets[name].text}"))


def _check_rule_effects(g: Graph, out: list[Finding]) -> None:
    """11 REGULA NIE ZMIENIA TORU: kazdy DO SET ma linie sterowania. Romb nie jest znakiem toru,
    wiec odcinka toru z rombu model nie ma z definicji."""
    controlled = {c.rule for c in g.controls}
    setters = {r.name for r in g.rules if r.action == "SET"}
    for r in g.rules:
        if r.action == "SET" and r.name not in controlled:
            out.append(Finding("11", r.name, f"DO SET ?{r.target} has no control line"))
    for c in g.controls:
        if c.rule not in setters:
            out.append(Finding("11", c.rule, f"control line to ?{c.var} without a DO SET rule"))


def _check_rule_order(g: Graph, out: list[Finding]) -> None:
    """12 KOLEJNOSC W TEKSCIE: reguly listingu i zrodla 1:1, numery wedlug zrodla."""
    listed = Counter(r.name for r in g.rules)
    written = {r.name: r for r in g.text.rules}
    for name, n in listed.items():
        if n > 1:
            out.append(Finding("12", name, f"rule name used {n} times"))
    for r in g.rules:
        text = written.get(r.name)
        if text is None:
            out.append(Finding("12", r.name, "rule is not in the RQL file, so it has no number"))
        elif text.stream != r.stream:
            out.append(Finding("12", r.name, f"rule is ON {text.stream} in the RQL file, ON {r.stream} in the plan"))
    for name in written:
        if name not in listed:
            out.append(Finding("12", name, "rule of the RQL file is missing from the plan"))


# --- polecenie ------------------------------------------------------------------------------


def load(rql_path: str, xretractor: str | None = None) -> Graph:
    return build(plan.load(rql_path, xretractor), source.load(rql_path))


def main(argv: list[str]) -> int:
    if not argv:
        print("usage: graph.py file.rql...", file=sys.stderr)
        return 2
    total, failed = 0, False
    for path in argv:
        try:
            g = load(path)
        except (plan.PlanError, source.SourceError, GraphError, OSError) as exc:
            print(f"{path}: error: {exc}")
            failed = True
            continue
        found = check(g)
        total += len(found)
        print(f"{path}: {len(g.signs)} signs, {len(g.segments)} segments, {len(g.rules)} rules, "
              f"{len(found)} warnings")
        for f in found:
            print(f"  {f}")
    if failed:
        return 2
    return 1 if total else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
