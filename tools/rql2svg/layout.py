"""Rozklad i trasowanie grafu znakow (etap E3).

Numery decyzji (Dn), ustalen (Fn), etapow (En), sekcji i regul notacji objasnia README.md w tym katalogu.

Wejscie to graf E2 (`graph.build`). Wyjscie to polozenie znakow, przebieg torow i polozenie
elementow toru (stempel, ukosnik, rozbieg O i ogon W, plakietka, podpisy, litery portow) na
siatce 8 px, bez SVG (to etap E4) i bez warstwy stanu (etap E5). Rozstrzygniecia: D2, D12-D17.

Rozklad ma dwa pietra (D15):

- topologia: kolumna D2 (najdluzsza droga od korzenia, kazdy znak we wlasnej kolumnie, ujscia
  w ostatniej kolumnie; D14) i kolejnosc w kolumnie. Kolejnosc daje obejscie od ujsc w porzadku
  "wejscie a, wezel, wejscie b", wiec `#` i `+` leza miedzy swoimi wejsciami, a czlonek `x[0]`
  rodziny stoi nad `x[1]`. Odcinek przez kilka kolumn dostaje punkt posredni w kazdej z nich;
- geometria: poziom (y) kazdego znaku i punktu posredniego z naprzemiennych przebiegow w prawo
  i w lewo, z zachowaniem kolejnosci i odstepow w kolumnie (regresja izotoniczna), potem
  szerokosc kazdej kolumny z zawartosci odcinkow, ktore z niej wychodza (D14).

Tor biegnie poziomo na poziomie swojego zrodla, a poziom zmienia skosem 45 stopni tuz przed
celem, jak w sekcji 04. W port a (0.5, 0) i b (0.5, 1) operatora `#` i `+` wchodzi pionowo,
w pozostale znaki poziomo (0, 0.5). Z kropki strukturalnej tory rozchodza sie od razu (02b):
w prawo, skosem 45 stopni albo najpierw pionowo, a potem skosem.

Spojna skladowa grafu to blok; bloki stoja jeden pod drugim w kolejnosci listingu (D15).

Uzycie: `python3 layout.py [--alphabet] plik.rql...` wypisuje ostrzezenia regul 02, 03, 05 i 07;
kod wyjscia 1, gdy jakies sa.
"""

from __future__ import annotations

import math
import sys
from collections import defaultdict
from dataclasses import dataclass, field
from fractions import Fraction

import graph
import plan
import source

GRID = 8
RING = 26  # promien zewnetrzny pierscienia i kropki: 21 + polowa obrysu 10 px (sekcja 09)
CLEAR = 32  # RING zaokraglony w gore do siatki
TRACK = 10
STAMP_W, STAMP_H = 96, 40  # sekcja 09 (D17)
STAMP_W_ALPHA = 80  # kompaktowy stempel tempa w trybie --alphabet (sekcja 02b)
BADGE_W, BADGE_H, STEM = 96, 32, 16
BADGE_W_ALPHA = 64  # kompaktowa plakietka parametru w trybie --alphabet
BUNDLE_W, BUNDLE_H = 16, 40
RUNUP = 64  # odcinek O i odcinek W (D13)
ARROW = 28
SINK_DIAG = 40  # rzut skosu 45 stopni przed grotem ujscia w trybie --alphabet (sekcja 02b)
SINK_LEAD = 16  # krotki odcinek poziomy przed skosem ujscia
SINK_TIP = 10  # polowa rzutu grotu 28 px pod 45 stopni (10 * sqrt(2) ~= 14.1)
OUT_TEXT = "out"
OUT_GAP = 8  # odstep podpisu `out` od czubka grotu ujscia
APPROACH = 40  # pionowy wlot w port a i b: od konca skosu do srodka pierscienia
RISE = APPROACH + GRID  # najmniejsza roznica poziomow wejscia i wezla dwuargumentowego
START = 48  # pierwszy element toru za srodkiem znaku (CLEAR + 16)
ENTRY = 48  # prosty odcinek przed wlotem poziomym w znak
SINK_ENTRY = 32  # prosty odcinek przed grotem ujscia
EXIT_STEP = 16  # wyjscie pionowe z kropki: skos na koncu
DECO_GAP = 8
MIN_GAP = 64
BLOCK_GAP = 48
MARGIN = 24
PASSES = 12
WIDEN = 32  # najwiecej poszerzen kolumn przy kolizji toru z elementem
CHAR = Fraction(3, 5)  # szerokosc znaku kroju o stalej szerokosci w em (D7)
LABEL_SIZE, STAMP_SIZE, BUNDLE_SIZE, BADGE_SIZE, PORT_SIZE = 16, 16, 16, 14, 16
MINUS = "\u2212"

VERTICAL_PORTS = ("a", "b")


class LayoutError(Exception):
    """Graf, ktorego nie da sie rozlozyc (cykl; zglasza go tez graph.check, regula 07)."""


@dataclass(frozen=True)
class Mark:
    """Element rysunku z prostokatem obrysu (x, y to lewy gorny rog)."""

    kind: str  # label, port, badge, stamp, bundle, origin, tail, origin0, tail0 (D49)
    owner: str  # znak (label, port, badge) albo tor (pozostale)
    x: int
    y: int
    w: int
    h: int
    text: str = ""
    size: int = 0  # stopien pisma; 0 bez tekstu


@dataclass
class Track:
    """Przebieg odcinka toru grafu E2 jako lamana od srodka zrodla do srodka celu."""

    id: str
    segment: int  # indeks w graph.segments
    src: str | None
    dst: str
    port: str
    points: list[tuple[int, int]]
    straight: tuple[int, int, int] | None = None  # x0, x1, y prostej czesci z elementami toru
    exit: str = "E"  # wyjscie z kropki: N, NE, E, SE, S


@dataclass(frozen=True)
class Block:
    """Spojna skladowa grafu (D15)."""

    index: int
    signs: tuple[str, ...]
    top: int
    bottom: int


@dataclass
class Layout:
    graph: graph.Graph
    columns: dict[str, int] = field(default_factory=dict)
    xs: list[int] = field(default_factory=list)  # x kazdej kolumny
    centers: dict[str, tuple[int, int]] = field(default_factory=dict)
    tracks: list[Track] = field(default_factory=list)
    marks: list[Mark] = field(default_factory=list)
    blocks: list[Block] = field(default_factory=list)
    width: int = 0
    height: int = 0
    shifts: dict[int, tuple[int, int]] = field(default_factory=dict)  # blok -> (dx, dy) z E5 (D26)
    alphabet: bool = False  # tryb "PLAN ZLOZONY Z SAMEGO ALFABETU" (sekcja 02b)
    sink_dirs: dict[str, str] = field(default_factory=dict)  # ujscie -> kierunek grotu: NE, SE albo E

    def track(self, src: str | None, dst: str) -> Track:
        for t in self.tracks:
            if t.src == src and t.dst == dst:
                return t
        raise KeyError((src, dst))

    def marks_of(self, owner: str, kind: str | None = None) -> list[Mark]:
        return [m for m in self.marks if m.owner == owner and (kind is None or m.kind == kind)]


# --- tekst i wymiary ------------------------------------------------------------------------


def up8(v) -> int:
    return int(math.ceil(Fraction(v) / GRID)) * GRID


def round8(v) -> int:
    return int(math.floor(Fraction(v) / GRID + Fraction(1, 2))) * GRID


def text_width(text: str, size: int) -> int:
    return int(math.ceil(len(text) * CHAR * size))


def number(v: Fraction | int) -> str:
    v = Fraction(v)
    sign = MINUS if v < 0 else ""
    v = abs(v)
    return sign + (str(v.numerator) if v.denominator == 1 else f"{v.numerator}/{v.denominator}")


def stamp_text(delta: Fraction | None) -> str:
    return f"{graph.DELTA} = " + ("?" if delta is None else number(delta))


def badge_text(sign: graph.Sign, alphabet: bool = False) -> str:
    sep = "=" if alphabet else " = "
    return ", ".join(f"{p.role}{sep}{p.let if p.let else number(p.value)}" for p in sign.params)


def stamp_width(text: str, alphabet: bool = False) -> int:
    return max(STAMP_W_ALPHA if alphabet else STAMP_W, up8(text_width(text, STAMP_SIZE) + 24))


def badge_width(text: str, alphabet: bool = False) -> int:
    return max(BADGE_W_ALPHA if alphabet else BADGE_W, up8(text_width(text, BADGE_SIZE) + 16))


def bundle_width(text: str) -> int:
    # Kreska 16 px, liczba nad nia na prawo (sekcja 04: srodek liczby 31 px za poczatkiem kreski).
    return max(BUNDLE_W, up8(BUNDLE_W + 4 + text_width(text, BUNDLE_SIZE)))


def radius(kind: str) -> int:
    return 0 if kind == graph.SINK else RING


# --- elementy toru wedlug grafu (D12, D13) ---------------------------------------------------


def runup(g: graph.Graph, seg: graph.Segment) -> tuple[int, int] | None:
    """(O, W) do narysowania za zrodlem odcinka albo None, gdy sa dziedziczone (D13).

    Odcinek dziedziczy rozbieg z jedynego odcinka wejsciowego zrodla. Za znakiem bez wejscia albo
    z dwoma wejsciami dziedziczenie nie jest okreslone (jak tempo w regule 05), wiec rozbieg stoi
    tam zawsze, gdy (O, W) nie jest (0, 0).
    """
    if seg.src is None:
        return None
    here = (seg.origin, seg.tail)
    ins = [x for x in g.incoming(seg.src) if x.src is not None]
    if len(ins) == 1:
        return None if (ins[0].origin, ins[0].tail) == here else here
    return None if here == (0, 0) else here


def runup_input(g: graph.Graph, seg: graph.Segment) -> tuple[int, int] | None:
    """(O, W) jedynego odcinka wejsciowego zrodla odcinka; None bez wejscia albo przy dwoch (D49)."""
    if seg.src is None:
        return None
    ins = [x for x in g.incoming(seg.src) if x.src is not None]
    return (ins[0].origin, ins[0].tail) if len(ins) == 1 else None


def shows_bundle(g: graph.Graph, seg: graph.Segment) -> bool:
    """D12: ukosnik tam, gdzie liczba pol sie ustala, i zawsze na obu wejsciach `#`."""
    if seg.src is None:
        return False
    return seg.bundle or g.sign(seg.dst).op == "STREAM_HASH"


@dataclass
class _Deco:
    kind: str
    width: int
    text: str


def _carried_stamp(g: graph.Graph, seg: graph.Segment) -> Fraction | None:
    """Wartosc stempla niesiona bez zmian od ostatniego stempla w trybie --alphabet."""
    seen: set[str] = set()
    cur = seg
    while cur.src is not None and cur.src not in seen:
        seen.add(cur.src)
        if _alphabet_stamp(g, cur):
            return cur.delta
        ins = [x for x in g.incoming(cur.src) if x.src is not None]
        if len(ins) != 1 or ins[0].delta != cur.delta:
            return None
        cur = ins[0]
    return None


def _alphabet_stamp(g: graph.Graph, seg: graph.Segment) -> bool:
    """Stempel tempa w trybie --alphabet (sekcja 02b): bez powtarzania informacji innych znakow.

    Zrodla nie dostaja stempla; `−` niesie tempo w plakietce parametru; `&` i `%` pomijaja stempel,
    gdy wynik rowna sie parametrowi plakietki. Pozostale operatory z SETS_TEMPO dostaja stempel
    przy wyliczeniu nowego tempa albo gdy `+` laczy rozne tempa i zadne wejscie nie niesie juz tej
    samej wartosci ze stempla.
    """
    if not seg.stamp or seg.src is None or seg.delta is None:
        return False
    src = g.sign(seg.src)
    if src.kind != graph.OPERATOR:
        return False
    if src.op == "STREAM_SUBTRACT":
        return False
    if src.op in graph.DEHASH and src.params and src.params[0].value == seg.delta:
        return False
    ins = [x for x in g.incoming(src.id) if x.src is not None and x.delta is not None]
    if not ins:
        return True
    in_deltas = [x.delta for x in ins]
    if src.op == "STREAM_ADD":
        if len(set(in_deltas)) < 2:
            return False
        return not any(_carried_stamp(g, x) == seg.delta for x in ins)
    return any(d != seg.delta for d in in_deltas)


def _alphabet_bundle(g: graph.Graph, seg: graph.Segment) -> bool:
    """Ukosnik wiazki w trybie --alphabet: przy zrodle wielopolowym (> 1) albo przy zmianie liczby
    pol na operatorze / pierscieniu granicznym (bez powtarzania na wejsciach i wyjsciu `#`)."""
    if seg.src is None or seg.fields is None:
        return False
    src = g.sign(seg.src)
    if src.kind == graph.EPHEMERAL:
        return seg.fields > 1
    if src.kind == graph.BOUNDARY:
        return seg.bundle
    if src.kind == graph.OPERATOR:
        if src.op not in graph.SETS_WIDTH or src.op == "STREAM_HASH":
            return False
        if src.op == "STREAM_ADD":
            return True
        ins = [x.fields for x in g.incoming(src.id) if x.src is not None and x.fields is not None]
        return not ins or any(w != seg.fields for w in ins)
    return False


def decorations(g: graph.Graph, seg: graph.Segment, alphabet: bool = False) -> list[_Deco]:
    """Elementy prostej czesci odcinka: domyslnie O, W, stempel, ukosnik (D13, zero O i W: D49); w trybie
    `--alphabet` bez O i W oraz z niepowtarzajacymi sie stemplami i ukosnikami (sekcja 02b)."""
    out: list[_Deco] = []
    if not alphabet:
        ru = runup(g, seg)
        if ru is not None:
            o, w = ru
            # D49: spadek do zera przy jedynym wejsciu to zmiana, ktorej brak znaku nie oddaje
            # (brak znaku znaczy dziedziczenie), wiec stoi zwykly tor z etykieta zera.
            o_in, w_in = runup_input(g, seg) or (0, 0)
            if o:
                out.append(_Deco("origin", RUNUP, f"O = +{o}"))
            elif o_in:
                out.append(_Deco("origin0", RUNUP, "O = 0"))
            if w:
                out.append(_Deco("tail", RUNUP, f"W = {w}"))
            elif w_in:
                out.append(_Deco("tail0", RUNUP, "W = 0"))
    show_stamp = _alphabet_stamp(g, seg) if alphabet else seg.stamp
    if show_stamp:
        text = stamp_text(seg.delta)
        out.append(_Deco("stamp", stamp_width(text, alphabet), text))
    show_bundle = _alphabet_bundle(g, seg) if alphabet else shows_bundle(g, seg)
    if show_bundle:
        text = "?" if seg.fields is None else str(seg.fields)
        out.append(_Deco("bundle", bundle_width(text), text))
    return out


def deco_length(decos: list[_Deco]) -> int:
    return sum(d.width for d in decos) + DECO_GAP * max(0, len(decos) - 1)


# --- podpisy i elementy znaku -----------------------------------------------------------------


def sign_marks(g: graph.Graph, s: graph.Sign, x: int, y: int, alphabet: bool = False,
               below_label: bool = False) -> list[Mark]:
    out: list[Mark] = []
    if s.label and s.kind == graph.EPHEMERAL:
        w = text_width(s.label, LABEL_SIZE)
        ly = y + RING + 8 if below_label else y - RING - 8 - LABEL_SIZE
        out.append(Mark("label", s.id, x - w // 2, ly, w, LABEL_SIZE, s.label, LABEL_SIZE))
    if s.label and s.kind == graph.BOUNDARY:
        w = text_width(s.label, LABEL_SIZE)
        out.append(Mark("label", s.id, x - w // 2, y + RING + 8, w, LABEL_SIZE, s.label, LABEL_SIZE))
    if not alphabet and s.kind == graph.OPERATOR and s.op in graph.BINARY:
        w = text_width("a", PORT_SIZE)
        out.append(Mark("port", s.id, x + 24, y - RING - 6 - PORT_SIZE, w, PORT_SIZE, "a", PORT_SIZE))
        out.append(Mark("port", s.id, x + 24, y + RING + 6, w, PORT_SIZE, "b", PORT_SIZE))
    if s.kind == graph.OPERATOR and s.params:
        text = badge_text(s, alphabet)
        w = badge_width(text, alphabet)
        out.append(Mark("badge", s.id, x - w // 2, y + RING + STEM, w, BADGE_H, text, BADGE_SIZE))
    return out


def extent(g: graph.Graph, sid: str | None, alphabet: bool = False, below_label: bool = False) -> tuple[int, int]:
    """Zasieg znaku (albo punktu posredniego, sid None) w gore i w dol od srodka toru.

    W gore liczy sie tez liczba nad ukosnikiem i etykieta rozbiegu na odcinku za znakiem.
    """
    deco_up = 36 if alphabet else 44
    if sid is None:
        return 8, 8
    s = g.sign(sid)
    up, down = max(RING, deco_up), RING
    if s.kind == graph.OPERATOR and s.op in graph.BINARY:
        # Wloty pionowe a (gora) i b (dol) potrzebuja pelnego RISE takze bez liter portow.
        up, down = max(up, RISE), max(down, RISE)
    for m in sign_marks(g, s, 0, 0, alphabet, below_label):
        up = max(up, -m.y)
        down = max(down, m.y + m.h)
    if s.kind == graph.SINK:
        if alphabet:
            return SINK_DIAG + SINK_TIP + LABEL_SIZE, 32
        up, down = ARROW // 2, ARROW // 2
    return up, down


# --- topologia --------------------------------------------------------------------------------


@dataclass
class _Link:
    """Odcinek toru miedzy dwoma kolejnymi punktami trasy (znak albo punkt posredni)."""

    src: str
    dst: str
    segment: int
    port: str  # port celu; "in" dla punktu posredniego
    first: bool
    last: bool


def _columns(g: graph.Graph, alphabet: bool = False) -> dict[str, int]:
    preds: dict[str, list[str]] = defaultdict(list)
    succs: dict[str, list[str]] = defaultdict(list)
    for seg in g.segments:
        if seg.src is not None:
            preds[seg.dst].append(seg.src)
            succs[seg.src].append(seg.dst)
    col: dict[str, int] = {}
    state: dict[str, int] = {}

    def visit(sid: str) -> int:
        if state.get(sid) == 2:
            return col[sid]
        if state.get(sid) == 1:
            raise LayoutError(f"cycle through {g.sign(sid).stream}")
        state[sid] = 1
        col[sid] = max((visit(p) + 1 for p in preds[sid]), default=0)
        state[sid] = 2
        return col[sid]

    for s in g.signs:
        visit(s.id)
    if alphabet:
        # Tryb 02b: zrodla blizej pierwszego konsumenta (bez dlugich pustych torow), a ujscia
        # zaraz za koncem swojej galezi, bez rozciagania do ostatniej kolumny.
        for s in g.signs:
            if s.kind == graph.EPHEMERAL and succs[s.id]:
                col[s.id] = min(col[d] for d in succs[s.id]) - 1
        return col
    last = max(col.values(), default=0)
    for s in g.signs:
        if s.kind == graph.SINK:
            col[s.id] = last  # D14: ujscia w ostatniej kolumnie
    return col


def _order_key(g: graph.Graph) -> dict[str, tuple[int, int]]:
    """Klucz remisu D14: kolejnosc listingu, czlonkowie rodziny wedlug rosnacego k."""
    first: dict[str, int] = {}
    key: dict[str, tuple[int, int]] = {}
    # Kropka i ujscie czlonka rodziny nie maja wlasnej rodziny w grafie E2: bierze sie ja ze strumienia.
    family = {s.stream: s.family for s in g.signs if s.family is not None}
    for i, s in enumerate(g.signs):
        fam = s.family or family.get(s.stream)
        if fam is not None:
            first.setdefault(fam.name, i)
            key[s.id] = (first[fam.name], fam.index)
        else:
            key[s.id] = (i, 0)
    return key


def _components(g: graph.Graph, key: dict[str, tuple[int, int]]) -> list[list[str]]:
    parent = {s.id: s.id for s in g.signs}

    def find(x: str) -> str:
        while parent[x] != x:
            parent[x] = parent[parent[x]]
            x = parent[x]
        return x

    for seg in g.segments:
        if seg.src is not None:
            a, b = find(seg.src), find(seg.dst)
            if a != b:
                parent[max(a, b)] = min(a, b)
    groups: dict[str, list[str]] = defaultdict(list)
    for s in g.signs:
        groups[find(s.id)].append(s.id)
    return sorted(groups.values(), key=lambda ids: min(key[i] for i in ids))


@dataclass
class _Topology:
    columns: dict[str, int]
    nodes: list[str]  # znaki i punkty posrednie
    column_of: dict[str, int]
    links: list[_Link]
    order: dict[str, int]  # pozycja w obejsciu (mniejsza = wyzej)
    block_of: dict[str, int]
    blocks: list[list[str]]


def topology(g: graph.Graph, alphabet: bool = False) -> _Topology:
    cols = _columns(g, alphabet)
    key = _order_key(g)
    column_of = dict(cols)
    nodes = [s.id for s in g.signs]
    links: list[_Link] = []
    chain: dict[int, list[str]] = {}  # odcinek -> punkty trasy od zrodla do celu
    for i, seg in enumerate(g.segments):
        if seg.src is None:
            continue
        span = cols[seg.dst] - cols[seg.src]
        way = [seg.src]
        for k in range(1, span):
            wid = f"~{i}.{k}"
            nodes.append(wid)
            column_of[wid] = cols[seg.src] + k
            way.append(wid)
        way.append(seg.dst)
        chain[i] = way
        for k in range(len(way) - 1):
            last = k == len(way) - 2
            links.append(_Link(way[k], way[k + 1], i, seg.port if last else "in", k == 0, last))

    # Kolejnosc: obejscie od ujsc, wejscie a, wezel, wejscie b (wejscie jednoargumentowe za wezlem).
    order: dict[str, int] = {}
    incoming: dict[str, list[int]] = defaultdict(list)
    for i, seg in enumerate(g.segments):
        if seg.src is not None:
            incoming[seg.dst].append(i)
    for d in incoming:
        incoming[d].sort(key=lambda i: graph._port_key(g.segments[i].port))

    def emit(n: str) -> None:
        if n not in order:
            order[n] = len(order)

    def visit_edge(i: int) -> None:
        for n in chain[i][1:-1]:
            emit(n)
        visit(g.segments[i].src)

    def visit(sid: str) -> None:
        if sid in order:
            return
        ins = incoming.get(sid, [])
        if len(ins) >= 2:
            visit_edge(ins[0])
            emit(sid)
            for i in ins[1:]:
                visit_edge(i)
        else:
            emit(sid)
            for i in ins:
                visit_edge(i)

    blocks = _components(g, key)
    block_of: dict[str, int] = {}
    for b, ids in enumerate(blocks):
        for sid in ids:
            block_of[sid] = b
        sinks = sorted((sid for sid in ids if g.sign(sid).kind == graph.SINK), key=lambda sid: key[sid])
        for sid in sinks:
            visit(sid)
        for sid in sorted(ids, key=lambda sid: key[sid]):
            visit(sid)  # znaki bez drogi do ujscia (bledny model)
    for i, way in chain.items():
        for n in way[1:-1]:
            block_of[n] = block_of[way[0]]
            emit(n)
    top = _Topology(cols, nodes, column_of, links, order, block_of, blocks)
    _reduce_crossings(g, top)
    return top


_PORT_SHIFT = {"a": Fraction(-1, 4), "b": Fraction(1, 4)}


def _column_lists(top: _Topology) -> dict[tuple[int, int], list[str]]:
    columns: dict[tuple[int, int], list[str]] = defaultdict(list)
    for n in top.nodes:
        columns[(top.block_of[n], top.column_of[n])].append(n)
    for k in columns:
        columns[k].sort(key=lambda n: top.order[n])
    return columns


def _crossings(top: _Topology, pos: dict[str, int]) -> int:
    """Skrzyzowania odcinkow miedzy sasiednimi kolumnami; port a konczy sie nad srodkiem, b pod nim."""
    between: dict[tuple[int, int], list[tuple[int, Fraction]]] = defaultdict(list)
    for ln in top.links:
        shift = _PORT_SHIFT.get(ln.port, Fraction(0)) if ln.last else Fraction(0)
        between[(top.block_of[ln.src], top.column_of[ln.src])].append((pos[ln.src], pos[ln.dst] + shift))
    total = 0
    for items in between.values():
        for i, (s1, d1) in enumerate(items):
            for s2, d2 in items[i + 1:]:
                if s1 != s2 and (s1 - s2) * (d1 - d2) < 0:
                    total += 1
    return total


def _ports_in_order(top: _Topology, pos: dict[str, int]) -> bool:
    """Wejscie a kazdego wezla dwuargumentowego lezy w kolumnie przed nim nad wejsciem b."""
    ab: dict[str, dict[str, str]] = defaultdict(dict)
    for ln in top.links:
        if ln.last and ln.port in VERTICAL_PORTS:
            ab[ln.dst][ln.port] = ln.src
    return all(pos[p["a"]] < pos[p["b"]] for p in ab.values() if "a" in p and "b" in p)


def _reduce_crossings(g: graph.Graph, top: _Topology) -> None:
    """Heurystyka barycentryczna D2: naprzemienne przebiegi przez wszystkie kolumny (w prawo wedlug
    poprzednikow, w lewo wedlug nastepnikow); zostaje kolejnosc z najmniejsza liczba skrzyzowan,
    a przy remisie wczesniejsza. Przestawienie, ktore stawia wejscie a pod wejsciem b, odpada."""
    columns = _column_lists(top)

    def positions() -> dict[str, int]:
        return {n: i for v in columns.values() for i, n in enumerate(v)}

    pos = positions()
    best, best_pos = _crossings(top, pos), dict(pos)
    preds: dict[str, list[_Link]] = defaultdict(list)
    succs: dict[str, list[_Link]] = defaultdict(list)
    for ln in top.links:
        preds[ln.dst].append(ln)
        succs[ln.src].append(ln)
    keys = sorted(columns)
    for _ in range(PASSES):
        if best == 0:
            break
        for down in (True, False):
            for k in (keys if down else list(reversed(keys))):
                v = columns[k]
                if len(v) < 2:
                    continue

                def bary(n: str) -> Fraction:
                    links = preds[n] if down else succs[n]
                    if not links:
                        return Fraction(pos[n])
                    other = [pos[ln.src] if down else pos[ln.dst] for ln in links]
                    return Fraction(sum(other), len(other))

                trial = sorted(v, key=lambda n: (bary(n), pos[n]))
                if trial == v:
                    continue
                columns[k] = trial
                cand = positions()
                if _ports_in_order(top, cand):
                    pos = cand
                else:
                    columns[k] = v
            cost = _crossings(top, pos)
            if cost < best:
                best, best_pos = cost, dict(pos)
    for n, i in best_pos.items():
        top.order[n] = i


# --- poziomy ----------------------------------------------------------------------------------


def _place(desired: list[Fraction], gaps: list[int]) -> list[int]:
    """Poziomy w kolumnie: najblizej zadanych, w tej samej kolejnosci, z odstepami `gaps`."""
    offs = [0]
    for gp in gaps:
        offs.append(offs[-1] + gp)
    z = [d - o for d, o in zip(desired, offs)]
    # PAVA: niemalejacy ciag najblizszy z w sensie najmniejszych kwadratow.
    blocks: list[list] = []  # [suma, liczba]
    for v in z:
        blocks.append([Fraction(v), 1])
        while len(blocks) > 1 and blocks[-2][0] / blocks[-2][1] > blocks[-1][0] / blocks[-1][1]:
            s, n = blocks.pop()
            blocks[-1][0] += s
            blocks[-1][1] += n
    fit: list[Fraction] = []
    for s, n in blocks:
        fit.extend([s / n] * n)
    out: list[int] = []
    for i, (f, o) in enumerate(zip(fit, offs)):
        y = round8(f + o)
        if i:
            y = max(y, out[-1] + gaps[i - 1])
        out.append(y)
    return out


def _levels(g: graph.Graph, top: _Topology, alphabet: bool = False) -> dict[str, int]:
    kind = {n: (g.sign(n).kind if not n.startswith("~") else None) for n in top.nodes}
    is_dot = {n: kind[n] == graph.DOT for n in top.nodes}
    preds: dict[str, list[_Link]] = defaultdict(list)
    succs: dict[str, list[_Link]] = defaultdict(list)
    for ln in top.links:
        preds[ln.dst].append(ln)
        succs[ln.src].append(ln)
    for n in preds:
        preds[n].sort(key=lambda ln: graph._port_key(ln.port))
    ext = {n: extent(g, None if n.startswith("~") else n, alphabet,
                     below_label=alphabet and top.column_of[n] > 0) for n in top.nodes}

    y: dict[str, int] = {}
    columns: dict[tuple[int, int], list[str]] = defaultdict(list)  # (blok, kolumna) -> wezly
    for n in top.nodes:
        columns[(top.block_of[n], top.column_of[n])].append(n)
    for k in columns:
        columns[k].sort(key=lambda n: top.order[n])
    gaps = {k: [up8(ext[a][1] + ext[b][0] + 16) for a, b in zip(v, v[1:])] for k, v in columns.items()}
    for k, v in columns.items():
        acc = 0
        for i, n in enumerate(v):
            if i:
                acc += gaps[k][i - 1]
            y[n] = acc

    def travel(ln: _Link) -> int:
        """Poziom, na ktorym biegnie tor z kropki do celu `ln.dst`."""
        if ln.last and ln.port == "a":
            return y[ln.dst] - RISE
        if ln.last and ln.port == "b":
            return y[ln.dst] + RISE
        return y[ln.dst]

    def right_pass(c: int) -> dict[str, Fraction]:
        want: dict[str, Fraction] = {}
        for (b, cc), v in columns.items():
            if cc != c:
                continue
            for n in v:
                ps = preds.get(n, [])
                cur = Fraction(y[n])
                if not ps:
                    want[n] = cur
                elif len(ps) == 1:
                    p = ps[0].src
                    want[n] = cur if is_dot[p] else Fraction(y[p])
                else:
                    ab = {ln.port: ln.src for ln in ps}
                    pa, pb = ab.get("a"), ab.get("b")
                    if pa and pb and not is_dot[pa] and not is_dot[pb]:
                        want[n] = Fraction(y[pa] + y[pb], 2)
                    else:
                        v2 = cur
                        if pa and not is_dot[pa]:
                            v2 = max(v2, Fraction(y[pa] + RISE))
                        if pb and not is_dot[pb]:
                            v2 = min(v2, Fraction(y[pb] - RISE))
                        want[n] = v2
        return want

    def left_pass(c: int) -> dict[str, Fraction]:
        want: dict[str, Fraction] = {}
        for (b, cc), v in columns.items():
            if cc != c:
                continue
            for n in v:
                ss = succs.get(n, [])
                cur = y[n]
                if not ss:
                    want[n] = Fraction(cur)
                elif is_dot[n] and len(ss) > 1:
                    ts = sorted(travel(ln) for ln in ss)
                    want[n] = Fraction(ts[(len(ts) - 1) // 2])
                else:
                    ln = ss[0]
                    if ln.last and ln.port == "a":
                        want[n] = Fraction(min(cur, y[ln.dst] - RISE))
                    elif ln.last and ln.port == "b":
                        want[n] = Fraction(max(cur, y[ln.dst] + RISE))
                    else:
                        want[n] = Fraction(y[ln.dst])
        return want

    def apply(c: int, want: dict[str, Fraction]) -> None:
        for (b, cc), v in columns.items():
            if cc == c:
                for n, val in zip(v, _place([want[n] for n in v], gaps[(b, cc)])):
                    y[n] = val

    last = max(top.column_of.values(), default=0)
    for c in range(1, last + 1):
        apply(c, right_pass(c))
    for _ in range(PASSES):
        for c in range(last - 1, -1, -1):
            apply(c, left_pass(c))
        for c in range(1, last + 1):
            apply(c, right_pass(c))
    return y


# --- geometria --------------------------------------------------------------------------------


def _exits(top: _Topology, y: dict[str, int], dots: set[str], travel) -> dict[int, tuple[str, int]]:
    """Wyjscie z kropki dla kazdego pierwszego odcinka: kierunek i poziom jazdy (02b)."""
    out: dict[int, tuple[str, int]] = {}
    by_dot: dict[str, list[tuple[int, _Link]]] = defaultdict(list)
    for idx, ln in enumerate(top.links):
        if ln.src in dots:
            by_dot[ln.src].append((idx, ln))
    for dot, items in by_dot.items():
        y0 = y[dot]
        rows = sorted(((travel(ln), top.order.get(ln.dst, 0), idx) for idx, ln in items))
        above = [r for r in rows if r[0] < y0]
        below = [r for r in rows if r[0] > y0]
        level = [r for r in rows if r[0] == y0]
        for r in level:
            out[r[2]] = ("E", r[0])
        # Nad kropka: najblizszy skosem NE, dalsze najpierw pionowo (N); pod kropka symetrycznie.
        for i, r in enumerate(reversed(above)):
            out[r[2]] = ("NE" if i == 0 else "N", r[0])
        for i, r in enumerate(below):
            out[r[2]] = ("SE" if i == 0 else "S", r[0])
    return out


def _exit_points(x0: int, y0: int, direction: str, t: int) -> list[tuple[int, int]]:
    if direction == "E":
        return []
    if direction in ("NE", "SE"):
        return [(x0 + abs(t - y0), t)]
    step = EXIT_STEP if direction == "N" else -EXIT_STEP
    return [(x0, t + step), (x0 + EXIT_STEP, t)]


def _exit_dx(y0: int, direction: str, t: int) -> int:
    if direction == "E":
        return 0
    if direction in ("NE", "SE"):
        return abs(t - y0)
    return EXIT_STEP


def _entry_len(g: graph.Graph, n: str, alphabet: bool = False) -> int:
    if n.startswith("~"):
        return 0
    if g.sign(n).kind == graph.SINK:
        return SINK_DIAG + SINK_LEAD if alphabet else SINK_ENTRY
    return ENTRY


def _out_mark(sid: str, cx: int, cy: int, direction: str) -> Mark:
    """Podpis `out` obok grotu ujscia w trybie --alphabet (sekcja 02b)."""
    ow = text_width(OUT_TEXT, LABEL_SIZE)
    if direction == "NE":
        return Mark("out", sid, cx + SINK_TIP + OUT_GAP, cy - SINK_TIP - LABEL_SIZE // 2, ow, LABEL_SIZE, OUT_TEXT,
                    LABEL_SIZE)
    if direction == "SE":
        return Mark("out", sid, cx + SINK_TIP + OUT_GAP, cy + SINK_TIP - LABEL_SIZE // 2, ow, LABEL_SIZE, OUT_TEXT,
                    LABEL_SIZE)
    return Mark("out", sid, cx + ARROW // 2 + OUT_GAP, cy - LABEL_SIZE // 2, ow, LABEL_SIZE, OUT_TEXT, LABEL_SIZE)


def _sink_clear(out: Layout, tr: Track, cand_pts: list[tuple[int, int]], center: tuple[int, int],
                label: Mark) -> bool:
    """Czy skos 45 stopni ujscia, grot i podpis `out` nie wchodza na inne tory, znaki i elementy."""
    sid = tr.dst
    if center[1] - SINK_TIP - LABEL_SIZE < 8 or label.y < 8:
        return False
    cx, cy = center
    head_r = ARROW // 2 + TRACK // 2
    head_box = (cx - head_r, cy - head_r, cx + head_r, cy + head_r)
    lab_box = (label.x, label.y, label.x + label.w, label.y + label.h)

    def hit(a, b) -> bool:
        return a[0] < b[2] and b[0] < a[2] and a[1] < b[3] and b[1] < a[3]

    new_seg = (cand_pts[-2], cand_pts[-1])
    for other_id, (ox, oy) in out.centers.items():
        if other_id == sid:
            continue
        r = ARROW // 2 if out.graph.sign(other_id).kind == graph.SINK else RING
        obox = (ox - r, oy - r, ox + r, oy + r)
        if hit(head_box, obox) or hit(lab_box, obox):
            return False
        if other_id != tr.src and _pt_dist((ox, oy), new_seg[0], new_seg[1]) < r + TRACK // 2 + 2:
            return False
    for m in out.marks:
        if m.owner == sid:
            continue
        mbox = (m.x, m.y, m.x + m.w, m.y + m.h)
        if hit(head_box, mbox) or hit(lab_box, mbox):
            return False
        if m.owner != tr.id:
            if any(m.x - TRACK < px < m.x + m.w + TRACK and m.y - TRACK < py < m.y + m.h + TRACK
                   for px, py in _samples(new_seg[0], new_seg[1], 4)):
                return False
    near = TRACK + 2
    for other in out.tracks:
        if other.id == tr.id:
            continue
        for p, q in _pieces(other):
            if _seg_dist(new_seg[0], new_seg[1], p, q) < near:
                return False
            if _pt_dist(center, p, q) < head_r:
                return False
            if any(hit(lab_box, (px - TRACK // 2, py - TRACK // 2, px + TRACK // 2, py + TRACK // 2))
                   for px, py in _samples(p, q, 4)):
                return False
    return True


def _place_alphabet_sinks(out: Layout) -> None:
    """Kierunek ujscia (NE / SE pod 45 stopni albo poziomo E) i podpis `out` w trybie --alphabet."""
    by_dst = {t.dst: t for t in out.tracks}
    for s in out.graph.signs:
        if s.kind != graph.SINK:
            continue
        tr = by_dst.get(s.id)
        x1, y1 = out.centers[s.id]
        if tr is None or len(tr.points) < 2:
            out.sink_dirs[s.id] = "E"
            out.marks.append(_out_mark(s.id, x1, y1, "E"))
            continue
        y0 = tr.points[0][1]
        order = ("SE", "NE", "E") if y1 > y0 else ("NE", "SE", "E")
        chosen = "E"
        chosen_center = (x1, y1)
        chosen_pts = list(tr.points)
        chosen_mark = _out_mark(s.id, x1, y1, "E")
        for d in order:
            if d == "E":
                c_pt = (x1, y1)
                pts = list(tr.points)
            else:
                dy = -SINK_DIAG if d == "NE" else SINK_DIAG
                c_pt = (x1, y1 + dy)
                bend = (x1 - SINK_DIAG, y1)
                if tr.points[-2][1] == y1 and tr.points[-2][0] <= bend[0]:
                    pts = _simplify(tr.points[:-1] + [bend, c_pt])
                else:
                    continue
            mark = _out_mark(s.id, c_pt[0], c_pt[1], d)
            if d == "E" or _sink_clear(out, tr, pts, c_pt, mark):
                chosen, chosen_center, chosen_pts, chosen_mark = d, c_pt, pts, mark
                break
        out.sink_dirs[s.id] = chosen
        out.centers[s.id] = chosen_center
        tr.points = chosen_pts
        out.marks.append(chosen_mark)


def layout(g: graph.Graph, alphabet: bool = False) -> Layout:
    top = topology(g, alphabet)
    y = _levels(g, top, alphabet)
    dots = {s.id for s in g.signs if s.kind == graph.DOT}
    is_sign = {n: not n.startswith("~") for n in top.nodes}

    def travel(ln: _Link) -> int:
        if ln.last and ln.port == "a":
            return y[ln.dst] - RISE
        if ln.last and ln.port == "b":
            return y[ln.dst] + RISE
        return y[ln.dst]

    # Bloki jeden pod drugim (D15): przesuniecie z zasiegu znakow bloku.
    ext = {n: extent(g, n if is_sign[n] else None, alphabet,
                     below_label=alphabet and top.column_of[n] > 0) for n in top.nodes}
    offset: list[int] = []
    bottom = 0
    for b in range(len(top.blocks)):
        members = [n for n in top.nodes if top.block_of[n] == b]
        hi = min(y[n] - ext[n][0] for n in members)
        lo = max(y[n] + ext[n][1] for n in members)
        shift = up8(bottom - hi) if b else up8(MARGIN - hi)
        offset.append(shift)
        bottom = lo + shift + BLOCK_GAP
    for n in top.nodes:
        y[n] += offset[top.block_of[n]]

    exits = _exits(top, y, dots, travel)
    decos = {i: decorations(g, seg, alphabet) for i, seg in enumerate(g.segments)}

    # Szerokosc kolumn z zawartosci odcinkow (D14).
    last = max(top.column_of.values(), default=0)
    need = [MIN_GAP] * max(last, 1)
    # Podpisy, plakietki i pierscienie sasiednich kolumn nie moga na siebie zachodzic.
    col_marks: dict[int, list[Mark]] = defaultdict(list)
    own_marks: dict[str, list[Mark]] = {}
    out_w = text_width(OUT_TEXT, LABEL_SIZE)
    for s in g.signs:
        r = radius(s.kind)
        col_marks[top.columns[s.id]].append(Mark("ring", s.id, -r, y[s.id] - r, 2 * r, 2 * r))
        sm = sign_marks(g, s, 0, y[s.id], alphabet, below_label=alphabet and top.columns[s.id] > 0)
        own_marks[s.id] = sm
        col_marks[top.columns[s.id]].extend(sm)
        if alphabet and s.kind == graph.SINK:
            col_marks[top.columns[s.id]].append(
                Mark("out", s.id, SINK_TIP + OUT_GAP, y[s.id] - SINK_DIAG - SINK_TIP - LABEL_SIZE, out_w,
                     2 * (SINK_DIAG + SINK_TIP + LABEL_SIZE)))
    for idx, ln in enumerate(top.links):
        c = top.column_of[ln.src]
        y0 = y[ln.src]
        direction, t = exits.get(idx, ("E", y0))
        d = decos[ln.segment] if ln.first else []
        if ln.src in dots and direction != "E":
            start = max(START, _exit_dx(y0, direction, t) + DECO_GAP + 8) if d else _exit_dx(y0, direction, t)
        elif is_sign[ln.src]:
            start = START if d else CLEAR
        else:
            start = 0
        # Skos toru w strone wlasnego podpisu (albo plakietki) musi zaczac sie za jego prawa krawedzia.
        if is_sign[ln.src] and y[ln.dst] != t:
            going_down = y[ln.dst] > t
            for m in own_marks.get(ln.src, ()):
                if (going_down and m.y >= y0) or (not going_down and m.y + m.h <= y0):
                    start = max(start, m.x + m.w + TRACK)
        if ln.last and ln.port in VERTICAL_PORTS:
            entry = max(0, abs(y[ln.dst] - t) - APPROACH)
        else:
            entry = abs(y[ln.dst] - t) + _entry_len(g, ln.dst, alphabet)
        need[c] = max(need[c], up8(start + deco_length(d) + (DECO_GAP if d else 0) + entry))
    for c in range(last):
        for m1 in col_marks[c]:
            for m2 in col_marks[c + 1]:
                if m1.y < m2.y + m2.h and m2.y < m1.y + m1.h:
                    need[c] = max(need[c], up8(m1.x + m1.w - m2.x + 16))
    left = up8(MARGIN + max([CLEAR] + [-m.x for m in col_marks[0]]))

    def geometry(need: list[int]) -> Layout:
        xs = [left]
        for c in range(last):
            xs.append(xs[-1] + need[c])
        x = {n: xs[top.column_of[n]] for n in top.nodes}

        out = Layout(g, dict(top.columns), xs, alphabet=alphabet)
        for s in g.signs:
            out.centers[s.id] = (x[s.id], y[s.id])
            out.marks.extend(sign_marks(g, s, x[s.id], y[s.id], alphabet,
                                        below_label=alphabet and top.columns[s.id] > 0))

        # Trasy: odcinek grafu = sklejone odcinki miedzy punktami trasy.
        per_segment: dict[int, list[tuple[int, _Link]]] = defaultdict(list)
        for idx, ln in enumerate(top.links):
            per_segment[ln.segment].append((idx, ln))
        for i, seg in enumerate(g.segments):
            tid = f"{seg.src or '-'}>{seg.dst}:{seg.port}"
            if seg.src is None:
                out.tracks.append(Track(tid, i, None, seg.dst, seg.port, _free_end(seg.port, *out.centers[seg.dst])))
                continue
            pts: list[tuple[int, int]] = [(x[seg.src], y[seg.src])]
            straight = None
            direction = "E"
            for idx, ln in per_segment[i]:
                x0, y0, x1, y1 = x[ln.src], y[ln.src], x[ln.dst], y[ln.dst]
                dirn, t = exits.get(idx, ("E", y0))
                if ln.first:
                    direction = dirn
                pts.extend(_exit_points(x0, y0, dirn, t))
                if ln.first:
                    if ln.src in dots and dirn != "E":
                        sx = x0 + max(START, _exit_dx(y0, dirn, t) + DECO_GAP + 8)
                    else:
                        sx = x0 + START
                    if ln.last and ln.port in VERTICAL_PORTS:
                        ex = x1 - max(0, abs(y1 - t) - APPROACH)
                    else:
                        ex = x1 - _entry_len(g, ln.dst, alphabet) - abs(y1 - t)
                    straight = (sx, ex, t) if decos[i] else None
                if ln.last and ln.port in VERTICAL_PORTS:
                    d = max(0, abs(y1 - t) - APPROACH)
                    step = 1 if y1 > t else -1
                    pts.append((x1 - d, t))
                    pts.append((x1, t + step * d))
                elif t != y1:
                    el = _entry_len(g, ln.dst, alphabet)
                    pts.append((x1 - el - abs(y1 - t), t))
                    pts.append((x1 - el, y1))
                pts.append((x1, y1))
            track = Track(tid, i, seg.src, seg.dst, seg.port, _simplify(pts), straight, direction)
            out.tracks.append(track)
            if straight is not None:
                cx = straight[0]
                for dc in decos[i]:
                    out.marks.append(_deco_mark(dc, tid, cx, straight[2]))
                    cx += dc.width + DECO_GAP

        if alphabet:
            _place_alphabet_sinks(out)
        _bounds(out, top)
        return out

    # Skos albo pion toru przez obcy podpis lub element: poszerzenie kolumny, w ktorej lezy.
    out = geometry(need)
    for _ in range(WIDEN):
        hit = _foreign_hit(out)
        if hit is None or len(out.xs) < 2:
            break
        c = max((i for i, xc in enumerate(out.xs[:-1]) if xc <= hit), default=0)
        need[c] += GRID
        out = geometry(need)
    return out



def _foreign_hit(lay: Layout) -> int | None:
    """x pierwszego skosu albo pionu toru, ktory wchodzi w element innego znaku lub toru."""
    g = lay.graph
    for m in lay.marks:
        stream = g.sign(m.owner).stream if m.owner in lay.centers else None
        for t in lay.tracks:
            if t.id == m.owner or m.owner in (t.src, t.dst) or t.src is None:
                continue
            if stream is not None and g.segments[t.segment].stream == stream:
                continue
            for p, q in _pieces(t):
                if p[1] == q[1]:
                    continue  # poziomego toru poszerzenie kolumny nie odsunie
                for px, py in _samples(p, q, 4):
                    if m.x - TRACK < px < m.x + m.w + TRACK and m.y - TRACK < py < m.y + m.h + TRACK:
                        return int(min(p[0], q[0]))
    return None

def _deco_mark(dc: _Deco, owner: str, x0: int, y: int) -> Mark:
    if dc.kind == "stamp":
        return Mark("stamp", owner, x0, y - STAMP_H // 2, dc.width, STAMP_H, dc.text, STAMP_SIZE)
    if dc.kind == "bundle":
        return Mark("bundle", owner, x0, y - BUNDLE_H // 2, dc.width, BUNDLE_H, dc.text, BUNDLE_SIZE)
    # Rozbieg: odcinek na torze, etykieta nad nim (sekcja 04).
    return Mark(dc.kind, owner, x0, y - TRACK // 2, dc.width, TRACK, dc.text, LABEL_SIZE)


def _free_end(port: str, x: int, y: int) -> list[tuple[int, int]]:
    """Wolny koniec toru (regula 01): krotki odcinek do portu, bez zrodla."""
    if port == "a":
        return [(x, y - RUNUP), (x, y)]
    if port == "b":
        return [(x, y + RUNUP), (x, y)]
    return [(x - RUNUP, y), (x, y)]


def _simplify(pts: list[tuple[int, int]]) -> list[tuple[int, int]]:
    out: list[tuple[int, int]] = []
    for p in pts:
        if out and out[-1] == p:
            continue
        if len(out) >= 2:
            (ax, ay), (bx, by) = out[-2], out[-1]
            if (bx - ax) * (p[1] - by) == (by - ay) * (p[0] - bx) and (bx - ax) * (p[0] - bx) >= 0 \
                    and (by - ay) * (p[1] - by) >= 0:
                out[-1] = p
                continue
        out.append(p)
    return out


def _size(out: Layout) -> None:
    xs: list[int] = []
    ys: list[int] = []
    for sid, (x, y) in out.centers.items():
        r = ARROW if out.graph.sign(sid).kind == graph.SINK else RING
        xs += [x - r, x + r]
        ys += [y - r, y + r]
    for t in out.tracks:
        for x, y in t.points:
            xs += [x - TRACK, x + TRACK]
            ys += [y - TRACK, y + TRACK]
    for m in out.marks:
        xs += [m.x, m.x + m.w]
        ys += [m.y, m.y + m.h]
    out.width = up8(max(xs, default=0) + MARGIN)
    out.height = up8(max(ys, default=0) + MARGIN)


def _block_bounds(out: Layout, index: int, ids: tuple[str, ...] | list[str]) -> Block:
    members = set(ids)
    own = [t for t in out.tracks if t.dst in members]
    owners = members | {t.id for t in own}
    lo_hi = [out.centers[s][1] - RING for s in ids] + [out.centers[s][1] + RING for s in ids]
    lo_hi += [y + d for t in own for _, y in t.points for d in (-TRACK, TRACK)]
    lo_hi += [v for m in out.marks if m.owner in owners for v in (m.y, m.y + m.h)]
    return Block(index, tuple(ids), min(lo_hi), max(lo_hi))


def _bounds(out: Layout, top: _Topology) -> None:
    _size(out)
    for b, ids in enumerate(top.blocks):
        out.blocks.append(_block_bounds(out, b, ids))


def block_index(lay: Layout, owner: str) -> int | None:
    """Blok znaku albo toru (tor nalezy do bloku swojego celu)."""
    for b in lay.blocks:
        if owner in b.signs:
            return b.index
    for t in lay.tracks:
        if t.id == owner:
            return block_index(lay, t.dst)
    return None


def shift_blocks(lay: Layout, moves: dict[int, tuple[int, int]], marks: list[Mark] | None = None) -> Layout:
    """Kopia rozkladu z blokami przesunietymi o (dx, dy) na siatce (E5, D26). `marks` zastepuje
    elementy rozkladu przed przesunieciem (np. podpis strumienia przeniesiony przez warstwe stanu)."""
    out = Layout(lay.graph, dict(lay.columns), list(lay.xs), alphabet=lay.alphabet, sink_dirs=dict(lay.sink_dirs))
    owner_block = {}
    for b in lay.blocks:
        for sid in b.signs:
            owner_block[sid] = b.index
    for t in lay.tracks:
        owner_block[t.id] = owner_block[t.dst]

    def move(owner: str) -> tuple[int, int]:
        return moves.get(owner_block[owner], (0, 0))

    for sid, (x, y) in lay.centers.items():
        dx, dy = move(sid)
        out.centers[sid] = (x + dx, y + dy)
    for t in lay.tracks:
        dx, dy = move(t.id)
        straight = None if t.straight is None else (t.straight[0] + dx, t.straight[1] + dx, t.straight[2] + dy)
        out.tracks.append(Track(t.id, t.segment, t.src, t.dst, t.port, [(x + dx, y + dy) for x, y in t.points],
                                straight, t.exit))
    for m in (lay.marks if marks is None else marks):
        dx, dy = move(m.owner)
        out.marks.append(Mark(m.kind, m.owner, m.x + dx, m.y + dy, m.w, m.h, m.text, m.size))
    for b in lay.blocks:
        out.blocks.append(_block_bounds(out, b.index, b.signs))
        old = lay.shifts.get(b.index, (0, 0))
        dx, dy = moves.get(b.index, (0, 0))
        out.shifts[b.index] = (old[0] + dx, old[1] + dy)
    _size(out)
    return out


# --- kontrole ---------------------------------------------------------------------------------


def check(lay: Layout) -> list[graph.Finding]:
    """Ostrzezenia geometrycznej czesci regul 02, 03, 05 i 07 (D16, D18)."""
    out: list[graph.Finding] = []
    _check_tracks_apart(lay, out)
    _check_port_geometry(lay, out)
    _check_stamps(lay, out)
    _check_rightward(lay, out)
    return out


def _who(lay: Layout, t: Track) -> str:
    return lay.graph.sign(t.src or t.dst).stream


def _pieces(t: Track) -> list[tuple[tuple[int, int], tuple[int, int]]]:
    return list(zip(t.points, t.points[1:]))


def _seg_dist(p, q, r, s) -> float:
    """Najmniejsza odleglosc odcinkow pq i rs."""
    if _intersects(p, q, r, s):
        return 0.0
    return min(_pt_dist(p, r, s), _pt_dist(q, r, s), _pt_dist(r, p, q), _pt_dist(s, p, q))


def _pt_dist(p, a, b) -> float:
    ax, ay = a
    bx, by = b
    dx, dy = bx - ax, by - ay
    if dx == 0 and dy == 0:
        return math.hypot(p[0] - ax, p[1] - ay)
    u = max(0.0, min(1.0, ((p[0] - ax) * dx + (p[1] - ay) * dy) / (dx * dx + dy * dy)))
    return math.hypot(p[0] - (ax + u * dx), p[1] - (ay + u * dy))


def _cross(o, a, b) -> int:
    return (a[0] - o[0]) * (b[1] - o[1]) - (a[1] - o[1]) * (b[0] - o[0])


def _intersects(p, q, r, s) -> bool:
    d1, d2, d3, d4 = _cross(r, s, p), _cross(r, s, q), _cross(p, q, r), _cross(p, q, s)
    if ((d1 > 0 > d2) or (d1 < 0 < d2)) and ((d3 > 0 > d4) or (d3 < 0 < d4)):
        return True

    def on(a, b, c) -> bool:
        return min(a[0], b[0]) <= c[0] <= max(a[0], b[0]) and min(a[1], b[1]) <= c[1] <= max(a[1], b[1])

    return (d1 == 0 and on(r, s, p)) or (d2 == 0 and on(r, s, q)) or (d3 == 0 and on(p, q, r)) \
        or (d4 == 0 and on(p, q, s))


def _samples(a, b, step: int = 2):
    n = max(1, int(max(abs(b[0] - a[0]), abs(b[1] - a[1])) // step))
    for k in range(n + 1):
        yield (a[0] + (b[0] - a[0]) * k / n, a[1] + (b[1] - a[1]) * k / n)


def _branch_of(g: graph.Graph, sid: str | None) -> str | None:
    """Kropka, z ktorej wychodzi wejscie: zrodlo odcinka albo pierwsza kropka w gore lancucha
    znakow jednoargumentowych (`>` za kropka w przykladzie z CrossingTest). None bez kropki."""
    seen = set()
    while sid is not None and sid not in seen:
        seen.add(sid)
        s = g.sign(sid)
        if s.kind == graph.DOT:
            return sid
        ins = [x for x in g.incoming(sid) if x.src is not None]
        if len(ins) != 1:
            return None
        sid = ins[0].src
    return None


def forced_crossings(g: graph.Graph) -> int:
    """Dolna granica liczby skrzyzowan z F9: pary wezlow `#` / `+`, ktorych wejscia a wychodza z tej
    samej kropki i wejscia b z tej samej (innej) kropki. Tory a obu wezlow tworza z ich wyjsciami
    (biegnacymi w prawo do ostatniej kolumny) obszar, w ktorym port b jednego wezla lezy wewnatrz,
    a drugiego na zewnatrz, wiec przy wlotach z reguly 03 kazda taka para daje skrzyzowanie."""
    inputs = []
    for s in g.signs:
        if s.op in graph.BINARY:
            ports = {x.port: _branch_of(g, x.src) for x in g.incoming(s.id)}
            a, b = ports.get("a"), ports.get("b")
            if a is not None and b is not None and a != b:
                inputs.append((a, b))
    return sum(1 for i, p in enumerate(inputs) for q in inputs[i + 1:] if p == q)


@dataclass(frozen=True)
class Contact:
    """Zetkniecie dwoch torow poza wspolnym znakiem. `clean`: jedno wlasciwe przeciecie pod katem
    45 albo 90 stopni, z dala od znakow i elementow (D18)."""

    a: str
    b: str
    x: int
    y: int
    proper: bool
    clean: bool


def _proper_point(p, q, r, s) -> tuple[float, float] | None:
    d1, d2, d3, d4 = _cross(r, s, p), _cross(r, s, q), _cross(p, q, r), _cross(p, q, s)
    if not (d1 * d2 < 0 and d3 * d4 < 0):
        return None
    u = d1 / (d1 - d2)
    return (p[0] + (q[0] - p[0]) * u, p[1] + (q[1] - p[1]) * u)


def contacts(lay: Layout) -> list[Contact]:
    """Wszystkie zetkniecia par torow (regula 02); wspolny znak konca nie jest zetknieciem."""
    near = TRACK + 2
    keep = RING + TRACK // 2
    out: list[Contact] = []
    tracks = lay.tracks
    for i, ta in enumerate(tracks):
        ends_a = {ta.src, ta.dst} - {None}
        for tb in tracks[i + 1:]:
            ends_b = {tb.src, tb.dst} - {None}
            shared = [lay.centers[s] for s in ends_a & ends_b]
            touch: list[tuple[float, float]] = []
            points: list[tuple[float, float]] = []
            for p, q in _pieces(ta):
                for r, s in _pieces(tb):
                    if max(p[0], q[0]) + near < min(r[0], s[0]) or max(r[0], s[0]) + near < min(p[0], q[0]):
                        continue
                    if max(p[1], q[1]) + near < min(r[1], s[1]) or max(r[1], s[1]) + near < min(p[1], q[1]):
                        continue
                    if _seg_dist(p, q, r, s) >= near:
                        continue
                    hits = [pt for pt in _samples(p, q) if _pt_dist(pt, r, s) < near
                            and all(math.hypot(pt[0] - c[0], pt[1] - c[1]) > keep for c in shared)]
                    if not hits:
                        continue
                    touch.extend(hits)
                    x = _proper_point(p, q, r, s)
                    if x is not None and x not in points:
                        points.append(x)
            if not touch:
                continue
            at = points[0] if points else touch[0]
            clean = len(points) == 1 and all(math.hypot(pt[0] - at[0], pt[1] - at[1]) <= 3 * near for pt in touch)
            clean = clean and _clear_of_signs_and_marks(lay, at)
            out.append(Contact(ta.id, tb.id, round(at[0]), round(at[1]), bool(points), clean))
    return out


def _clear_of_signs_and_marks(lay: Layout, pt: tuple[float, float]) -> bool:
    for sid, (x, y) in lay.centers.items():
        if math.hypot(pt[0] - x, pt[1] - y) < RING + TRACK:
            return False
    for m in lay.marks:
        if m.x - TRACK < pt[0] < m.x + m.w + TRACK and m.y - TRACK < pt[1] < m.y + m.h + TRACK:
            return False
    return True


def crossings(lay: Layout) -> list[Contact]:
    """Czyste skrzyzowania torow (D18); kontrola 02 porownuje ich liczbe z `forced_crossings`."""
    return [c for c in contacts(lay) if c.clean]


def _check_tracks_apart(lay: Layout, out: list[graph.Finding]) -> None:
    """02 ROZGALEZIENIE: tory sie nie stykaja i nie przechodza przez obcy znak (D16). Czyste
    skrzyzowanie jest dozwolone do dolnej granicy z F9 (D18), kazde ponad nia to ostrzezenie."""
    who = {t.id: t for t in lay.tracks}
    found = contacts(lay)
    clean = [c for c in found if c.clean]
    bound = forced_crossings(lay.graph)
    for c in found:
        if c.clean and len(clean) <= bound:
            continue
        if c.clean:
            what = f"crosses track {c.b} near ({c.x}, {c.y}); {len(clean)} clean crossings exceed " \
                   f"the forced minimum {bound}"
        elif c.proper:
            what = f"crosses track {c.b} near ({c.x}, {c.y}) next to a sign or mark"
        else:
            what = f"runs into track {c.b} near ({c.x}, {c.y})"
        out.append(graph.Finding("02", _who(lay, who[c.a]), f"track {c.a} {what}"))
    for t in lay.tracks:
        ends = {t.src, t.dst}
        for sid, c in lay.centers.items():
            if sid in ends:
                continue
            r = ARROW // 2 if lay.graph.sign(sid).kind == graph.SINK else RING
            if any(_pt_dist(c, p, q) < r + TRACK // 2 for p, q in _pieces(t)):
                out.append(graph.Finding("02", _who(lay, t), f"track {t.id} passes through {sid}"))


def _check_port_geometry(lay: Layout, out: list[graph.Finding]) -> None:
    """03 PORTY: # i + dostaja wlot pionowy, a z gory i b z dolu; inne znaki wlot poziomy z lewej;
    wyjscie poziome w prawo (kropka: jeden z kierunkow 02b); plakietka na trzonku pod pierscieniem."""
    g = lay.graph
    for t in lay.tracks:
        (px, py), (x, y) = t.points[-2], t.points[-1]
        dst = g.sign(t.dst)
        if (x, y) != lay.centers[t.dst]:
            out.append(graph.Finding("03", dst.stream, f"track {t.id} does not end in {t.dst}"))
            continue
        if dst.op in graph.BINARY and t.port in VERTICAL_PORTS:
            ok = px == x and (py < y if t.port == "a" else py > y) and abs(py - y) >= RING
            if not ok:
                side = "above" if t.port == "a" else "below"
                out.append(graph.Finding("03", dst.stream, f"port {t.port} of {dst.glyph} is not entered "
                                                           f"vertically from {side}"))
        elif dst.kind == graph.SINK and lay.alphabet and lay.sink_dirs.get(t.dst) in ("NE", "SE"):
            dx, dy = x - px, y - py
            want = -dx if lay.sink_dirs[t.dst] == "NE" else dx
            if not (dx >= RING and dy == want):
                out.append(graph.Finding("03", dst.stream, f"sink {t.dst} is not entered at 45 degrees"))
        elif not (py == y and px <= x - RING):
            what = dst.glyph or dst.kind
            out.append(graph.Finding("03", dst.stream, f"{what} {t.dst} is not entered horizontally from the left"))
        if t.src is None:
            continue
        (sx, sy), (qx, qy) = t.points[0], t.points[1]
        src = g.sign(t.src)
        if src.kind == graph.DOT:
            dx, dy = qx - sx, qy - sy
            if not (dx >= 0 and (dy == 0 or dx == 0 or abs(dx) == abs(dy)) and (dx, dy) != (0, 0)):
                out.append(graph.Finding("03", src.stream, f"track {t.id} leaves the dot outside its 8 points"))
        elif not (qy == sy and qx >= sx + RING):
            out.append(graph.Finding("03", src.stream, f"track {t.id} does not leave {t.src} horizontally "
                                                       "to the right"))
    for m in lay.marks:
        if m.kind != "badge":
            continue
        x, y = lay.centers[m.owner]
        if m.x + m.w // 2 != x or m.y != y + RING + STEM:
            out.append(graph.Finding("03", g.sign(m.owner).stream, "badge is not on the stem under the ring"))


def _check_stamps(lay: Layout, out: list[graph.Finding]) -> None:
    """05 TEMPO OKRESLONE: stempel tylko na odcinku prostym (poziomym), nie na skosie."""
    by_id = {t.id: t for t in lay.tracks}
    for m in lay.marks:
        if m.kind != "stamp":
            continue
        t = by_id[m.owner]
        cy = m.y + m.h // 2
        ok = any(p[1] == q[1] == cy and min(p[0], q[0]) <= m.x and m.x + m.w <= max(p[0], q[0])
                 for p, q in _pieces(t))
        if not ok:
            out.append(graph.Finding("05", _who(lay, t), f"tempo stamp of track {t.id} is not on a straight part"))


def _check_rightward(lay: Layout, out: list[graph.Finding]) -> None:
    """07 KIERUNEK: tor nie wraca w lewo, korzenie w pierwszej kolumnie, ujscia w ostatniej."""
    g = lay.graph
    for t in lay.tracks:
        for p, q in _pieces(t):
            if q[0] < p[0]:
                out.append(graph.Finding("07", _who(lay, t), f"track {t.id} turns left at {p}"))
                break
    if lay.alphabet:
        return
    for s in g.signs:
        # Blok przesuniety w poziomie przez warstwe stanu (D26): kolumny liczone w obrebie bloku.
        dx = lay.shifts.get(block_index(lay, s.id), (0, 0))[0]
        first, last = lay.xs[0] + dx, lay.xs[-1] + dx
        x = lay.centers[s.id][0]
        if s.kind == graph.EPHEMERAL and x != first:
            out.append(graph.Finding("07", s.stream, "root is not in the first column"))
        if s.kind == graph.SINK and x != last:
            out.append(graph.Finding("07", s.stream, "outlet is not in the last column"))


# --- opis i polecenie -------------------------------------------------------------------------


def describe(lay: Layout) -> str:
    """Tekstowy zapis rozkladu (do porownan bajtowych i przegladu)."""
    lines = [f"layout {lay.width}x{lay.height} columns {lay.xs}"]
    for b in lay.blocks:
        lines.append(f"block {b.index} {b.top}..{b.bottom} {' '.join(b.signs)}")
    for sid, (x, y) in lay.centers.items():
        lines.append(f"sign {sid} c{lay.columns[sid]} ({x}, {y})")
    for t in lay.tracks:
        pts = " ".join(f"{x},{y}" for x, y in t.points)
        lines.append(f"track {t.id} exit={t.exit} straight={t.straight} {pts}")
    for m in lay.marks:
        lines.append(f"mark {m.kind} {m.owner} {m.x},{m.y} {m.w}x{m.h} {m.text!r}")
    return "\n".join(lines) + "\n"


def corridor(lay: Layout, sid: str) -> tuple[bool, bool]:
    """Czy pionowy pas szerokosci toru nad i pod znakiem `sid` jest wolny w obrebie jego bloku (D15).

    Licza sie tory i znaki innych strumieni oraz ich elementy; wlasne elementy strumienia (podpis)
    przesuwa etap E5, jak podpis `status` w sekcji 08b.
    """
    g = lay.graph
    x, y = lay.centers[sid]
    block = next(b for b in lay.blocks if sid in b.signs)
    stream = g.sign(sid).stream
    half = TRACK
    free = {"up": True, "down": True}

    def occupied(y0: float, y1: float) -> None:
        if y1 <= y - RING and y0 < y:
            free["up"] = False
        if y0 >= y + RING and y1 > y:
            free["down"] = False

    for t in lay.tracks:
        if sid in (t.src, t.dst):
            continue
        for p, q in _pieces(t):
            if min(p[0], q[0]) - TRACK <= x + half and max(p[0], q[0]) + TRACK >= x - half:
                for pt in _samples(p, q):
                    if abs(pt[0] - x) <= half + TRACK // 2 and block.top <= pt[1] <= block.bottom:
                        occupied(pt[1], pt[1])
    for other, (ox, oy) in lay.centers.items():
        if other == sid or g.sign(other).stream == stream:
            continue
        if abs(ox - x) <= RING + half and block.top <= oy <= block.bottom:
            occupied(oy, oy)
    for m in lay.marks:
        owner_stream = g.sign(m.owner).stream if m.owner in lay.centers else None
        if owner_stream == stream:
            continue
        if m.x <= x + half and m.x + m.w >= x - half and block.top <= m.y <= block.bottom:
            occupied(m.y, m.y + m.h)
    return free["up"], free["down"]


def load(rql_path: str, xretractor: str | None = None, alphabet: bool = False) -> Layout:
    return layout(graph.load(rql_path, xretractor), alphabet=alphabet)


def main(argv: list[str]) -> int:
    alphabet = "--alphabet" in argv
    argv = [a for a in argv if a != "--alphabet"]
    if not argv:
        print("usage: layout.py [--alphabet] file.rql...", file=sys.stderr)
        return 2
    total, failed = 0, False
    for path in argv:
        try:
            lay = load(path, alphabet=alphabet)
        except (plan.PlanError, source.SourceError, graph.GraphError, LayoutError, OSError) as exc:
            print(f"{path}: error: {exc}")
            failed = True
            continue
        found = check(lay)
        total += len(found)
        print(f"{path}: {len(lay.xs)} columns, {lay.width}x{lay.height} px, {len(found)} warnings")
        for f in found:
            print(f"  {f}")
    if failed:
        return 2
    return 1 if total else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
