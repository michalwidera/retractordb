"""Warstwa stanu: szyna stanu, komorki VAR, tabliczka LET, romby RULE i linie sterowania
(etap E5a; sekcje 08 i 08b notacji).

Numery decyzji (Dn), ustalen (Fn), etapow (En), sekcji i regul notacji objasnia README.md w tym katalogu.

Wejscie to rozklad E3 (`layout.Layout`). Wyjscie to `State`: ten sam rozklad z blokami przesunietymi
na strony szyny (D26) oraz elementy warstwy stanu z prostokatami obrysu. Rozstrzygniecia: D24-D29.

- Szyna stanu stoi tylko w planie z VAR. Bloki (spojne skladowe, D15) leza na przemian pod szyna
  i nad nia w kolejnosci listingu, pierwszy pod szyna; kilka blokow po jednej stronie stoi obok
  siebie od lewej. Bez szyny bloki zostaja jeden pod drugim, a romby wisza nad pierscieniem.
- Regula ON strumien wisi na jego znaku (08b): listwa 3 px biegnie pionowo przez korytarz D15 do
  pasa listwy za krawedzia bloku po stronie szyny i dalej w prawo. Na listwie stoja najpierw romby
  regul DO SET wedlug numeru, potem akcje zewnetrzne (DUMP, SYSTEM) wedlug numeru (D25).
- Ostatnia akcja zewnetrzna ma czerwony grot poziomo w prawo, wczesniejsze (rzadkie) pionowo
  w strone szyny. Linia DO SET wychodzi z wierzcholka rombu po stronie szyny pionowo, gdy trzeba
  zalamuje sie poziomo na wlasnym poziomie kanalu i wchodzi w komorke VAR z otwartym grotem (D27).
- Tabliczka LET stoi po prawej stronie calego rysunku, gora na wysokosci szyny (bez szyny: gornego
  marginesu; D28).

Plan bez regul, VAR i LET wychodzi bez zmian (ten sam rozklad, te same wymiary).

Uzycie: `python3 state.py [--cards] plik.rql...` wypisuje ostrzezenia kontroli E2, E3 i E5 (z `--cards`
takze kart, E5b); kod wyjscia 1, gdy jakies sa.
"""

from __future__ import annotations

import sys
from collections import defaultdict
from dataclasses import dataclass, field
from fractions import Fraction

import graph
import layout
import plan
import source

GRID = layout.GRID
ROMB = 26  # polowa przekatnej rombu 52x52 (08, 08b)
LINE = 3
CELL_H, CELL_CUT = 32, 12
BUS_H = 64
OPEN_HEAD, OPEN_HALF = 12, 8  # otwarty grot linii DO SET: dlugosc i polowa rozwarcia (08)
EXT_HEAD = 24  # czerwony grot akcji zewnetrznej 24x24 (08)
BAND = 72  # od listwy do krawedzi bloku: pol rombu, odstep, nazwa reguly, odstep
LEVEL = 96  # odstep kolejnych listew jednego bloku (strumien ON blizej szyny dalej od bloku)
FIRST = 120  # pierwszy romb za znakiem strumienia ON (08b)
STEP_MIN, STEP_GAP = 128, 48  # odstep srodkow rombow: najmniej i luz miedzy nazwami
JOG = 16  # odstep poziomow zalaman linii sterowania
ENTRY_GAP = 24  # odstep wlotow do jednej komorki: otwarte groty 16 px sie nie stykaja
EXT_STUB = 48  # pionowa akcja zewnetrzna (nie ostatnia na listwie)
SIDE_GAP = 64  # bloki obok siebie po jednej stronie szyny
LABEL_GAP = 8
NUMBER_SIZE, NAME_SIZE, ACTION_SIZE, CELL_SIZE, LET_SIZE, HEAD_SIZE = 20, 16, 14, 14, 14, 14
LET_HEAD_H, LET_ROW, LET_PAD = 32, 24, 16
HEAD_PAD = 12  # naglowek VAR szyny od jej lewej krawedzi

# Karty (etap E5b, D30, D31, D33): tekst 14 px w wierszach 32 px, plakietka `?NAZWA` 24 px.
CARD_SIZE, CARD_ROW, CARD_HEAD, CARD_PAD = 14, 32, 32, 12
CARD_GAP = 24  # karta pol od krawedzi bloku
CARD_SPACE = 16  # odstep kart w pasie
STEM_EDGE = 16  # trzonek najblizej tyle od bocznej krawedzi karty
CHIP_H, CHIP_PAD, CHIP_CUT = 24, 8, 8
CARD_KINDS = ("card", "rulecard")  # pojemniki wierszy i plakietek
CHIP_KINDS = ("varchip", "letchip", "chip")  # chip: nazwa bez VAR i LET (regula 10)

BELOW, ABOVE = "below", "above"  # strona szyny, po ktorej lezy blok


@dataclass(frozen=True)
class Item:
    """Element warstwy stanu z prostokatem obrysu (x, y to lewy gorny rog).

    Rodzaje: romb (tekst: numer albo `?`), cell (`NAZWA = wartosc`), bus (naglowek `VAR`), lets
    (naglowek `LET`), letrow (wiersz tabliczki), name (nazwa reguly), action (etykieta akcji
    zewnetrznej). Karty (E5b): card (karta pol, wlasciciel `fields:strumien`), rulecard (karta
    reguly, `rule:nazwa`), cardname i carddelta (naglowek karty pol), cardtext (odcinek wiersza),
    varchip, letchip i chip (plakietka `?NAZWA`; wlasciciel to nazwa, `parent` to karta).
    """

    kind: str
    owner: str  # regula, zmienna VAR, stala LET, "bus", "lets" albo karta
    x: int
    y: int
    w: int
    h: int
    text: str = ""
    size: int = 0
    parent: str = ""  # karta, w ktorej stoi napis albo plakietka


@dataclass
class Line:
    """Linia 3 px: listwa (`rail`, wlasciciel to znak strumienia ON), linia DO SET (`set`), akcja
    zewnetrzna (`external`) albo trzonek karty pol (`cardstem`, wlasciciel to znak, cel to karta).
    Ostatni punkt to czubek grotu."""

    kind: str
    owner: str
    points: list[tuple[int, int]]
    head: str = ""  # "", open, solid
    target: str | None = None  # komorka VAR linii DO SET albo karta trzonka


@dataclass
class State:
    layout: layout.Layout
    items: list[Item] = field(default_factory=list)
    lines: list[Line] = field(default_factory=list)
    sides: dict[int, str] = field(default_factory=dict)
    width: int = 0
    height: int = 0
    cards: bool = False  # widok `--cards` (E5b)

    @property
    def graph(self) -> graph.Graph:
        return self.layout.graph

    @property
    def bus(self) -> Item | None:
        return next((i for i in self.items if i.kind == "bus"), None)

    def items_of(self, kind: str, owner: str | None = None) -> list[Item]:
        return [i for i in self.items if i.kind == kind and (owner is None or i.owner == owner)]

    def lines_of(self, kind: str, owner: str | None = None) -> list[Line]:
        return [ln for ln in self.lines if ln.kind == kind and (owner is None or ln.owner == owner)]


# --- teksty -----------------------------------------------------------------------------------


def number_text(g: graph.Graph, r: graph.RuleSign) -> str:
    """Numer porzadkowy w rombie przy kilku regulach, `?` przy jednej (sekcja 08, regula 12)."""
    return str(r.number) if g.numbered and r.number is not None else "?"


def action_text(r: graph.RuleSign) -> str:
    """Etykieta akcji zewnetrznej: `DUMP a TO b` z nazwami LET (D10) albo `SYSTEM` (D29)."""
    if r.action == "DUMP" and r.dump is not None:
        parts = []
        for name, neg, value in zip(r.dump_lets, r.dump_negated, r.dump):
            if name is None:
                parts.append(layout.number(value))
            else:
                parts.append((layout.MINUS if neg else "") + name)
        return f"DUMP {parts[0]} TO {parts[1]}"
    return r.action


def cell_text(c: source.Constant) -> str:
    return f"{c.name} = {c.text}"


def let_text(c: source.Constant) -> str:
    return f"{c.name} = {c.text}"


def _tw(text: str, size: int) -> int:
    return layout.text_width(text, size)


# --- pomocnicze -------------------------------------------------------------------------------


def _hit(a: tuple[float, float, float, float], b: tuple[float, float, float, float]) -> bool:
    return a[0] < b[2] and b[0] < a[2] and a[1] < b[3] and b[1] < a[3]


def _box(i: Item | layout.Mark) -> tuple[int, int, int, int]:
    return (i.x, i.y, i.x + i.w, i.y + i.h)


def _free_in_layout(lay: layout.Layout, rect: tuple[int, int, int, int], own: set[str]) -> bool:
    """Prostokat nie zachodzi na element, znak ani tor rozkladu (poza wlasnymi `own`)."""
    for m in lay.marks:
        if m.owner not in own and _hit(rect, _box(m)):
            return False
    for sid, (x, y) in lay.centers.items():
        r = layout.ARROW // 2 if lay.graph.sign(sid).kind == graph.SINK else layout.RING
        if sid not in own and _hit(rect, (x - r, y - r, x + r, y + r)):
            return False
    half = layout.TRACK // 2
    for t in lay.tracks:
        for p, q in layout._pieces(t):
            box = (min(p[0], q[0]) - half, min(p[1], q[1]) - half, max(p[0], q[0]) + half, max(p[1], q[1]) + half)
            if not _hit(rect, box):
                continue
            if p[0] == q[0] or p[1] == q[1]:
                return False
            if any(_hit(rect, (x - half, y - half, x + half, y + half)) for x, y in layout._samples(p, q)):
                return False
    return True


def _rules_by_sign(g: graph.Graph) -> dict[str, list[graph.RuleSign]]:
    out: dict[str, list[graph.RuleSign]] = defaultdict(list)
    for r in g.rules:
        if r.sign is not None:
            out[r.sign].append(r)
    return out


def _rail_order(rules: list[graph.RuleSign]) -> list[graph.RuleSign]:
    """D25: najpierw DO SET wedlug numeru, potem akcje zewnetrzne wedlug numeru."""
    key = lambda r: (r.number is None, r.number or 0)  # noqa: E731
    return sorted((r for r in rules if not r.external), key=key) + sorted((r for r in rules if r.external), key=key)


def _move_labels(lay: layout.Layout, toward: dict[str, int]) -> list[layout.Mark]:
    """Podpis strumienia ON po stronie listwy przechodzi na strone przeciwna, a gdy tam nie ma
    miejsca, na lewo od trzonka (D29, 08b `status`). `toward` to kierunek listwy: -1 w gore."""
    marks = list(lay.marks)
    for sid, d in toward.items():
        cx, cy = lay.centers[sid]
        for k, m in enumerate(marks):
            if m.owner != sid or m.kind != "label":
                continue
            on_stem_side = m.y + m.h <= cy if d < 0 else m.y >= cy
            if not on_stem_side:
                continue
            rest = layout.Layout(lay.graph, lay.columns, lay.xs, lay.centers, lay.tracks, marks[:k] + marks[k + 1:])
            if d < 0:
                flip = (m.x, cy + layout.RING + LABEL_GAP)
            else:
                flip = (m.x, cy - layout.RING - LABEL_GAP - m.h)
            left = (cx - LABEL_GAP - m.w, m.y)
            for x, y in (flip, left):
                if _free_in_layout(rest, (x, y, x + m.w, y + m.h), {sid}):
                    marks[k] = layout.Mark(m.kind, m.owner, x, y, m.w, m.h, m.text, m.size)
                    break
    return marks


# --- pas listwy jednego bloku (wspolrzedne lokalne) -------------------------------------------


@dataclass
class _Romb:
    rule: graph.RuleSign
    x: int  # srodek
    off: int  # odleglosc listwy od krawedzi bloku w strone szyny


@dataclass
class _Band:
    """Listwy, romby i akcje bloku: x w ukladzie rozkladu, y jako odleglosc od krawedzi bloku w strone
    szyny (dodatnia = blizej szyny)."""

    rails: list[tuple[str, int, int]] = field(default_factory=list)  # znak ON, x trzonka, off listwy
    rombs: list[_Romb] = field(default_factory=list)
    stubs: list[str] = field(default_factory=list)  # reguly z pionowa akcja zewnetrzna
    right: int = 0  # prawa krawedz pasa (romby, nazwy, akcje)
    left: int = 0
    reach: int = 0  # najdalszy zasieg pasa w strone szyny


def _band(g: graph.Graph, lay: layout.Layout, block: layout.Block, by_sign: dict[str, list[graph.RuleSign]],
          rcards: dict[str, _Card] | None = None) -> _Band:
    """Pas listew bloku. Z kartami regul (`rcards`, E5b) pas rosnie o wysokosc najwyzszej karty, a skok
    rombow o jej szerokosc (D31): karta stoi pod nazwa reguly, po stronie toru."""
    out = _Band()
    rcards = rcards or {}
    ons = [sid for sid in block.signs if sid in by_sign]
    ons.sort(key=lambda sid: (-lay.centers[sid][0], sid))
    out.left = min((lay.centers[sid][0] for sid in ons), default=0)
    out.right = out.left
    taken = 0  # prawa krawedz pasa listew blizszych bloku
    tall = max((rcards[r.name].h for sid in ons for r in by_sign[sid] if r.name in rcards), default=0)
    band = BAND + (layout.up8(LABEL_GAP + tall) if tall else 0)
    for k, sid in enumerate(ons):
        cx = lay.centers[sid][0]
        off = band + k * LEVEL
        out.rails.append((sid, cx, off))
        rules = _rail_order(by_sign[sid])
        externals = [r for r in rules if r.external]
        stub_names = {r.name for r in externals[:-1]}
        widths = [max(2 * ROMB, _tw(r.name, NAME_SIZE), rcards[r.name].w if r.name in rcards else 0) for r in rules]
        right_reach = [
            max(w / 2, EXT_HEAD // 2 + LABEL_GAP + _tw(action_text(r), ACTION_SIZE)) if r.name in stub_names else w / 2
            for r, w in zip(rules, widths)
        ]
        x = max(cx + FIRST, layout.up8(cx + 16 + widths[0] / 2), layout.up8(taken + STEP_GAP + widths[0] / 2))
        for i, r in enumerate(rules):
            if i:
                x += max(STEP_MIN, layout.up8(right_reach[i - 1] + widths[i] / 2 + STEP_GAP))
            out.rombs.append(_Romb(r, x, off))
            out.right = max(out.right, x + widths[i] // 2)
            if r.name in stub_names:
                out.stubs.append(r.name)
                out.right = max(out.right, x + EXT_HEAD // 2 + LABEL_GAP + _tw(action_text(r), ACTION_SIZE))
                out.reach = max(out.reach, off + ROMB + EXT_STUB)
            out.reach = max(out.reach, off + ROMB)
        last = rules[-1]
        if last.external:
            out.right = max(out.right, x + ROMB + _arrow_len(last))
        taken = out.right
    return out


def _arrow_len(r: graph.RuleSign) -> int:
    return layout.up8(_tw(action_text(r), ACTION_SIZE) + 24 + EXT_HEAD)


# --- karty (etap E5b; D30, D31, D33-D35) ------------------------------------------------------


@dataclass
class _Card:
    """Karta pol (`sign` to pierscien, do ktorego karta nalezy) albo karta reguly (`sign` None)."""

    owner: str
    sign: str | None
    header: tuple[str, str] | None  # nazwa i tempo karty pol (tekst jak stempel, layout.stamp_text)
    rows: list[list[tuple[str, str]]]  # odcinki wierszy z source.segments
    w: int
    h: int
    x: int = 0  # lewa krawedz
    stem: bool = False


def _seg_width(kind: str, text: str) -> int:
    if kind == "ref":
        return _tw("?" + text, CARD_SIZE) + 2 * CHIP_PAD
    return _tw(text, CARD_SIZE)


def _header_width(header: tuple[str, str]) -> int:
    return _tw(header[0] + "  " + header[1], CARD_SIZE)


def _card(owner: str, sign: str | None, header: tuple[str, str] | None, lines: list[str]) -> _Card:
    """Karta o szerokosci z najdluzszego wiersza (D34: bez lamania), wielokrotnosc 16 px, wiec
    karta wysrodkowana na x z siatki ma krawedzie na siatce."""
    rows = [source.segments(t) for t in lines]
    inner = max([sum(_seg_width(k, t) for k, t in row) for row in rows] + ([_header_width(header)] if header else []))
    w = inner + 2 * CARD_PAD
    w += -w % 16
    h = (CARD_HEAD if header else 0) + len(rows) * CARD_ROW + GRID
    return _Card(owner, sign, header, rows, w, h)


def rule_card(g: graph.Graph, r: graph.RuleSign) -> _Card | None:
    """Karta reguly (D30): `WHEN ...` lamane przed AND i OR najwyzszego poziomu, potem `DO ...`."""
    text = next((t for t in g.text.rules if t.name == r.name), None)
    if text is None:
        return None
    return _card("rule:" + r.name, None, None, source.rule_lines(text))


def field_cards(g: graph.Graph, lay: layout.Layout) -> list[_Card]:
    """Karta pol kazdej instrukcji SELECT (D30): naglowek z nazwa i tempem, wiersz na pozycje listy.
    Rodzina ma jedna karte z naglowkiem `x[0..N-1]` przy pierscieniu `x[0]` (D31)."""
    out = []
    for sel in g.text.selections:
        sign = None
        for s in g.signs:
            if s.kind != graph.BOUNDARY or s.id not in lay.centers:
                continue
            if sel.family is None and s.family is None and s.stream == sel.stream:
                sign = s
            elif sel.family is not None and s.family is not None and s.family.name == sel.stream \
                    and s.family.index == 0:
                sign = s
        if sign is None:
            continue
        name = sel.stream if sign.family is None else f"{sel.stream}[0..{sign.family.size - 1}]"
        header = (name, layout.stamp_text(g.model.stream(sign.stream).delta))
        out.append(_card("fields:" + sel.stream, sign.id, header, source.select_items(sel.columns)))
    return out


def _place_field_cards(lay: layout.Layout, cards: list[_Card]) -> None:
    """x kart jednego pasa (D31, D33): srodkiem na x pierscienia, przy nakladaniu w prawo."""
    cursor = None
    for c in sorted(cards, key=lambda c: (lay.centers[c.sign][0], c.owner)):
        cx = lay.centers[c.sign][0]
        x = max(layout.MARGIN, cx - c.w // 2)
        if cursor is not None:
            x = max(x, cursor + CARD_SPACE)
        c.x = layout.up8(x)
        cursor = c.x + c.w


def _stems(lay: layout.Layout, cards: list[_Card], block: layout.Block, down: bool) -> list[layout.Mark]:
    """Trzonek karty pol tylko przy wolnym korytarzu od pierscienia do pasa kart; podpis po stronie
    karty przechodzi na lewo od trzonka (D35). Zwraca elementy rozkladu po przeniesieniu podpisow."""
    marks = list(lay.marks)
    for c in cards:
        cx, cy = lay.centers[c.sign]
        if not c.x + STEM_EDGE <= cx <= c.x + c.w - STEM_EDGE:
            continue
        if down:
            rect = (cx - 2, cy + layout.RING, cx + 2, block.bottom + CARD_GAP)
        else:
            rect = (cx - 2, block.top - CARD_GAP, cx + 2, cy - layout.RING)
        current = layout.Layout(lay.graph, lay.columns, lay.xs, lay.centers, lay.tracks, marks)
        if not _free_in_layout(current, rect, {c.sign}):
            continue
        k = next((k for k, m in enumerate(marks) if m.owner == c.sign and m.kind == "label"
                  and (m.y >= cy if down else m.y + m.h <= cy)), None)
        if k is not None:
            m = marks[k]
            rest = layout.Layout(lay.graph, lay.columns, lay.xs, lay.centers, lay.tracks, marks[:k] + marks[k + 1:])
            x = cx - LABEL_GAP - m.w
            if not _free_in_layout(rest, (x, m.y, x + m.w, m.y + m.h), {c.sign}):
                continue
            marks[k] = layout.Mark(m.kind, m.owner, x, m.y, m.w, m.h, m.text, m.size)
        c.stem = True
    return marks


def _card_items(c: _Card, y: int, g: graph.Graph) -> list[Item]:
    """Pojemnik karty, naglowek, odcinki wierszy i plakietki (VAR scieta, LET prostokatna)."""
    kind = "card" if c.header else "rulecard"
    # Tekst pojemnika: nazwa, z ktora karta jest zwiazana (strumien albo regula); rysuje go naglowek
    # albo nazwa reguly nad karta.
    out = [Item(kind, c.owner, c.x, y, c.w, c.h, c.header[0] if c.header else c.owner.split(":", 1)[1], CARD_SIZE)]
    top = y
    if c.header:
        name, delta = c.header
        hy = y + CARD_HEAD // 2 - CARD_SIZE // 2
        nx = c.x + CARD_PAD
        out.append(Item("cardname", c.owner, nx, hy, _tw(name, CARD_SIZE), CARD_SIZE, name, CARD_SIZE, c.owner))
        dx = nx + _tw(name + "  ", CARD_SIZE)
        out.append(Item("carddelta", c.owner, dx, hy, _tw(delta, CARD_SIZE), CARD_SIZE, delta, CARD_SIZE, c.owner))
        top += CARD_HEAD
    vars_ = {v.name for v in g.vars}
    lets = {v.name for v in g.lets}
    for i, row in enumerate(c.rows):
        cy = top + GRID // 2 + i * CARD_ROW + CARD_ROW // 2
        x = c.x + CARD_PAD
        for k, t in row:
            w = _seg_width(k, t)
            if k == "ref":
                chip = "varchip" if t in vars_ else "letchip" if t in lets else "chip"
                out.append(Item(chip, t, x, cy - CHIP_H // 2, w, CHIP_H, "?" + t, CARD_SIZE, c.owner))
            elif t.strip():
                # SVG pomija spacje na brzegach napisu: odcinek bez nich, x przesuniety o wiodace.
                # Prawa krawedz z szerokosci odcinka bez spacji koncowych, wiec nie wchodzi na plakietke.
                lead = _tw(t[:len(t) - len(t.lstrip())], CARD_SIZE)
                end = _tw(t.rstrip(), CARD_SIZE)
                out.append(Item("cardtext", c.owner, x + lead, cy - CARD_SIZE // 2, end - lead, CARD_SIZE, t.strip(),
                                CARD_SIZE, c.owner))
            x += w
    return out


def _block_x(lay: layout.Layout, block: layout.Block) -> tuple[int, int]:
    xs: list[int] = []
    for sid in block.signs:
        x, _ = lay.centers[sid]
        xs += [x - layout.RING, x + layout.RING]
    for t in lay.tracks:
        if t.dst in block.signs:
            xs += [p[0] for p in t.points]
    owners = set(block.signs) | {t.id for t in lay.tracks if t.dst in block.signs}
    for m in lay.marks:
        if m.owner in owners:
            xs += [m.x, m.x + m.w]
    return min(xs), max(xs)


def _cells(var_order, writers, rombs, sides, left: int, extra: dict[str, int]) -> dict[str, tuple[int, int]]:
    """Srodek i szerokosc komorki kazdej VAR na szynie (D27): kolejnosc i x wedlug srednich x rombow
    pisarzy, rozsuwane jak poziomy w E3."""
    widths = []
    for _, _, c in var_order:
        per_side: dict[str, int] = defaultdict(int)
        for w in writers.get(c.name, []):
            per_side[sides[rombs[w][1]]] += 1
        n = max(per_side.values(), default=0)
        w = max(layout.up8(_tw(cell_text(c), CELL_SIZE) + 2 * GRID + CELL_CUT) + 8, ENTRY_GAP * (n - 1) + 4 * JOG)
        w += extra.get(c.name, 0)
        widths.append(w + (w % 16))  # srodek komorki na siatce
    if not var_order:
        return {}
    gaps = [widths[i] // 2 + widths[i + 1] // 2 + JOG for i in range(len(widths) - 1)]
    centers = layout._place([d for d, _, _ in var_order], gaps)
    lo = left + widths[0] // 2
    if centers[0] < lo:
        centers = [x + layout.up8(lo - centers[0]) for x in centers]
    return {c.name: (cx, w) for (_, _, c), cx, w in zip(var_order, centers, widths)}


def _entries(cells, writers, rombs, sides) -> tuple[dict[str, int], list[str]]:
    """x wlotu kazdej linii DO SET (D27): po kolei wedlug x rombu, najblizej jego x, co najmniej
    ENTRY_GAP od poprzedniego wlotu tej strony i nie na pionie innego rombu tej strony. Zwraca tez
    komorki, w ktorych wloty sie nie mieszcza."""
    out: dict[str, int] = {}
    crowded: list[str] = []
    for name, (cx, w) in cells.items():
        for side in (BELOW, ABOVE):
            ws = sorted((r for r in writers.get(name, []) if sides[rombs[r][1]] == side), key=lambda r: rombs[r][0].x)
            if not ws:
                continue
            lo, hi = cx - w // 2 + 2 * GRID, cx + w // 2 - CELL_CUT - GRID
            posts = {rombs[r][0].x for r, (rb, b) in rombs.items() if sides[b] == side}
            prev = None
            for r in ws:
                own = rombs[r][0].x
                x = max(lo, min(own, hi))
                if prev is not None:
                    x = max(x, prev + ENTRY_GAP)
                while x != own and any(abs(x - p) < 2 * GRID for p in posts if p != own):
                    x += GRID
                if x > hi:
                    crowded.append(name)
                    break
                out[r] = x
                prev = x
    return out, crowded


# --- rozklad warstwy stanu --------------------------------------------------------------------


def arrange(lay: layout.Layout, cards: bool = False) -> State:
    """Warstwa stanu na rozkladzie `lay` (D25-D29), z `cards` takze karty pol i regul (E5b, D30, D31,
    D33-D35). Plan bez regul, VAR i LET zostaje bez kart bez zmian."""
    g = lay.graph
    if not cards and not g.rules and not g.vars and not g.lets:
        return State(lay, width=lay.width, height=lay.height)
    has_bus = bool(g.vars)
    by_sign = _rules_by_sign(g)
    sides = {b.index: (ABOVE if has_bus and b.index % 2 else BELOW) for b in lay.blocks}
    block_of = {sid: b.index for b in lay.blocks for sid in b.signs}

    # 1. Podpisy strumieni ON po stronie listwy (D29).
    toward = {sid: (-1 if sides[block_of[sid]] == BELOW else 1) for sid in by_sign if sid in block_of}
    base = layout.shift_blocks(lay, {}, _move_labels(lay, toward))

    # 1b. Karty pol w pasie za krawedzia bloku po stronie przeciwnej do szyny (bez szyny: pod
    # blokiem), trzonki i podpisy przy trzonkach (D31, D33, D35); karty regul (D30).
    fcards: dict[int, list[_Card]] = defaultdict(list)
    rcards: dict[str, _Card] = {}
    if cards:
        for c in field_cards(g, base):
            fcards[block_of[c.sign]].append(c)
        marks = list(base.marks)
        for b in base.blocks:
            _place_field_cards(base, fcards[b.index])
            here = layout.shift_blocks(lay, {}, marks)
            marks = _stems(here, fcards[b.index], here.blocks[b.index], sides[b.index] == BELOW)
        base = layout.shift_blocks(lay, {}, marks)
        for r in g.rules:
            rc = rule_card(g, r)
            if rc is not None:
                rcards[r.name] = rc

    def fband(b: int) -> int:
        """Wysokosc pasa kart pol bloku razem z odstepem od jego krawedzi."""
        return CARD_GAP + GRID + max(c.h for c in fcards[b]) if fcards[b] else 0  # GRID: y karty na siatce

    # 2. Pasy listew w ukladzie lokalnym i rozstawienie blokow w poziomie (D26).
    bands = {b.index: _band(g, base, b, by_sign, rcards) for b in base.blocks}
    moves: dict[int, tuple[int, int]] = {}
    dx: dict[int, int] = {}
    for side in (BELOW, ABOVE):
        cursor = None
        for b in base.blocks:
            if sides[b.index] != side:
                continue
            if not has_bus:
                # Bez szyny bloki stoja jeden pod drugim, zachowuja wiec kolumny z E3.
                dx[b.index] = 0
                continue
            x0, x1 = _block_x(base, b)
            band = bands[b.index]
            if band.rombs:
                x0, x1 = min(x0, band.left - layout.RING), max(x1, band.right)
            for c in fcards[b.index]:
                x0, x1 = min(x0, c.x), max(x1, c.x + c.w)
            shift = 0 if cursor is None else layout.up8(max(0, cursor + SIDE_GAP - x0))
            dx[b.index] = shift
            cursor = x1 + shift
    for b in base.blocks:
        band = bands[b.index]
        for rail in range(len(band.rails)):
            sid, x, off = band.rails[rail]
            band.rails[rail] = (sid, x + dx[b.index], off)
        for rb in band.rombs:
            rb.x += dx[b.index]
        band.left += dx[b.index]
        band.right += dx[b.index]

    # 3. Komorki VAR na szynie i wloty linii DO SET (D27); poziomy zalaman w kanalach.
    rombs = {rb.rule.name: (rb, b) for b, band in bands.items() for rb in band.rombs}
    writers: dict[str, list[str]] = defaultdict(list)
    for r in g.rules:
        if r.action == "SET" and r.target and r.name in rombs:
            writers[r.target].append(r.name)
    header_w = _tw("VAR", HEAD_SIZE)
    cells_left = layout.MARGIN + HEAD_PAD + header_w + 2 * GRID
    var_order: list[tuple[Fraction, int, source.Constant]] = []
    tail = Fraction(cells_left)  # VAR bez pisarzy staja za ostatnia komorka z pisarzami
    for c in g.vars:
        xs = [rombs[w][0].x for w in writers.get(c.name, [])]
        if xs:
            tail = max(tail, Fraction(sum(xs), len(xs)))
    for i, c in enumerate(g.vars):
        xs = [rombs[w][0].x for w in writers.get(c.name, [])]
        if xs:
            var_order.append((Fraction(sum(xs), len(xs)), i, c))
        else:
            tail += 1
            var_order.append((tail, i, c))
    var_order.sort(key=lambda t: (t[0], t[1]))
    extra: dict[str, int] = defaultdict(int)  # poszerzenie komorki, gdy wloty sie nie mieszcza
    crowded: list[str] = []
    for _ in range(256):
        cells = _cells(var_order, writers, rombs, sides, cells_left, extra)
        entries, crowded = _entries(cells, writers, rombs, sides)
        if not crowded:
            break
        for name in set(crowded):
            extra[name] += 2 * GRID * 2
    if crowded:
        raise layout.LayoutError(f"cannot place DO SET entries on VAR cell(s): {', '.join(sorted(set(crowded)))}")
    levels: dict[str, int] = {}  # regula -> numer poziomu zalamania (0 najblizej rombow)
    count = {BELOW: 0, ABOVE: 0}
    for side in (BELOW, ABOVE):
        spans = []
        for r, x in entries.items():
            rb, b = rombs[r]
            if sides[b] == side and x != rb.x:
                spans.append((min(x, rb.x), max(x, rb.x), r))
        spans.sort()
        ends: list[int] = []
        for a, z, r in spans:
            for k, e in enumerate(ends):
                if e + JOG < a:
                    ends[k] = z
                    levels[r] = k
                    break
            else:
                levels[r] = len(ends)
                ends.append(z)
        count[side] = len(ends)

    # 4. Pionowo: pasy, kanaly, szyna (D26).
    def reach(side: str) -> int:
        return max((bands[b.index].reach for b in base.blocks if sides[b.index] == side), default=0)

    def channel(side: str) -> int:
        stub = any(bands[b.index].stubs for b in base.blocks if sides[b.index] == side)
        return max(2 * JOG, JOG * (count[side] + 1), EXT_HEAD + JOG if stub else 0)

    edge: dict[int, int] = {}  # krawedz bloku po stronie szyny po przesunieciu
    bus_top = None
    if has_bus:
        above = [b for b in base.blocks if sides[b.index] == ABOVE]
        below = [b for b in base.blocks if sides[b.index] == BELOW]
        if above:
            height = max(b.bottom - b.top for b in above)
            e_a = layout.up8(layout.MARGIN + max(fband(b.index) for b in above) + height)
            for b in above:
                dy = (e_a - b.bottom) // GRID * GRID
                moves[b.index] = (dx[b.index], dy)
                edge[b.index] = e_a
            bus_top = layout.up8(e_a + reach(ABOVE) + channel(ABOVE))
        else:
            bus_top = layout.MARGIN
        e_b = layout.up8(bus_top + BUS_H + channel(BELOW) + reach(BELOW))
        for b in below:
            dy = layout.up8(e_b - b.top)
            moves[b.index] = (dx[b.index], dy)
            edge[b.index] = e_b
    else:
        cursor = layout.MARGIN
        prev = 0
        for b in base.blocks:
            band = bands[b.index]
            top = b.top - (band.reach + 8 if band.rombs else 0)
            dy = layout.up8(max(prev, cursor - top))
            moves[b.index] = (dx[b.index], dy)
            edge[b.index] = b.top + dy
            prev = dy
            cursor = b.bottom + dy + fband(b.index) + layout.BLOCK_GAP
    out_lay = layout.shift_blocks(base, moves)
    st = State(out_lay, sides=sides, cards=cards)
    for b in base.blocks:
        for c in fcards[b.index]:
            c.x += dx[b.index]

    def y_of(b: int, off: int) -> int:
        return edge[b] - off if sides[b] == BELOW else edge[b] + off

    towards = {b: (-1 if sides[b] == BELOW else 1) for b in sides}  # kierunek do szyny w y

    # 5. Szyna i komorki.
    cell_box: dict[str, tuple[int, int, int, int]] = {}
    if has_bus:
        content = [out_lay.width - layout.MARGIN] + [bands[b].right for b in bands]
        content += [c.x + c.w for cs in fcards.values() for c in cs]
        right = max(content + [cx + w // 2 + JOG for cx, w in cells.values()])
        bus_right = layout.up8(right + JOG)
        st.items.append(Item("bus", "bus", layout.MARGIN, bus_top, bus_right - layout.MARGIN, BUS_H, "VAR", HEAD_SIZE))
        cy = bus_top + BUS_H // 2
        for (_, _, c) in var_order:
            cx, w = cells[c.name]
            box = (cx - w // 2, cy - CELL_H // 2, cx + w // 2, cy + CELL_H // 2)
            cell_box[c.name] = box
            st.items.append(Item("cell", c.name, box[0], box[1], w, CELL_H, cell_text(c), CELL_SIZE))

    # 6. Listwy, romby, nazwy, linie DO SET i akcje zewnetrzne.
    for b, band in bands.items():
        d = towards[b]
        for sid, x, off in band.rails:
            cx, cy = out_lay.centers[sid]
            ly = y_of(b, off)
            on_rail = [rb for rb in band.rombs if rb.off == off]
            end = max(rb.x for rb in on_rail) - ROMB
            st.lines.append(Line("rail", sid, [(cx, cy + d * layout.RING), (cx, ly), (end, ly)]))
        for rb in band.rombs:
            r = rb.rule
            ly = y_of(b, rb.off)
            st.items.append(Item("romb", r.name, rb.x - ROMB, ly - ROMB, 2 * ROMB, 2 * ROMB, number_text(g, r),
                                 NUMBER_SIZE))
            w = _tw(r.name, NAME_SIZE)
            # Nazwa po stronie toru: pod rombem, gdy szyna jest wyzej, nad nim, gdy nizej.
            ny = ly + ROMB + LABEL_GAP if d < 0 else ly - ROMB - LABEL_GAP - NAME_SIZE
            st.items.append(Item("name", r.name, rb.x - w // 2, ny, w, NAME_SIZE, r.name, NAME_SIZE))
            rc = rcards.get(r.name)
            if rc is not None:  # karta reguly pod nazwa, po stronie toru (D31)
                rc.x = rb.x - rc.w // 2
                y = layout.up8(ny + NAME_SIZE + LABEL_GAP) if d < 0 else (ny - LABEL_GAP) // GRID * GRID - rc.h
                st.items.extend(_card_items(rc, y, g))
            vx, vy = rb.x, ly + d * ROMB  # wierzcholek rombu po stronie szyny
            if r.action == "SET" and r.target in cell_box:
                box = cell_box[r.target]
                ty = box[3] if d < 0 else box[1]
                ex = entries[r.name]
                if ex == rb.x:
                    pts = [(vx, vy), (ex, ty)]
                else:
                    jy = vy + d * JOG * (levels[r.name] + 1)
                    pts = [(vx, vy), (vx, jy), (ex, jy), (ex, ty)]
                st.lines.append(Line("set", r.name, pts, "open", r.target))
            elif r.external and r.name in band.stubs:
                tip = vy + d * EXT_STUB
                st.lines.append(Line("external", r.name, [(vx, vy), (vx, tip)], "solid"))
                text = action_text(r)
                aw = _tw(text, ACTION_SIZE)
                st.items.append(Item("action", r.name, vx + EXT_HEAD // 2 + LABEL_GAP,
                                     (vy + tip) // 2 - ACTION_SIZE // 2, aw, ACTION_SIZE, text, ACTION_SIZE))
            elif r.external:
                x0 = rb.x + ROMB
                tip = x0 + _arrow_len(r)
                st.lines.append(Line("external", r.name, [(x0, ly), (tip, ly)], "solid"))
                text = action_text(r)
                aw = _tw(text, ACTION_SIZE)
                ay = ly - LABEL_GAP - ACTION_SIZE if d < 0 else ly + LABEL_GAP
                st.items.append(Item("action", r.name, (x0 + tip - EXT_HEAD) // 2 - aw // 2, ay, aw, ACTION_SIZE, text,
                                     ACTION_SIZE))

    # 6b. Karty pol w pasie za krawedzia bloku po stronie przeciwnej do szyny i trzonki 3 px (D31).
    for b in out_lay.blocks:
        down = sides[b.index] == BELOW
        for c in fcards[b.index]:
            y = layout.up8(b.bottom + CARD_GAP) if down else (b.top - CARD_GAP) // GRID * GRID - c.h
            st.items.extend(_card_items(c, y, g))
            if c.stem:
                cx, cy = out_lay.centers[c.sign]
                ring = cy + layout.RING if down else cy - layout.RING
                st.lines.append(Line("cardstem", c.sign, [(cx, ring), (cx, y if down else y + c.h)], target=c.owner))

    # 7. Tabliczka LET po prawej stronie calego rysunku (D28).
    right = _right(st)
    bottom = _bottom(st)
    if g.lets:
        rows = [let_text(c) for c in g.lets]
        w = layout.up8(max(_tw(t, LET_SIZE) for t in rows + ["LET"]) + 2 * LET_PAD)
        h = LET_HEAD_H + len(rows) * LET_ROW + GRID
        x = layout.up8(right + 2 * JOG)
        y = bus_top if bus_top is not None else layout.MARGIN
        st.items.append(Item("lets", "lets", x, y, w, h, "LET", HEAD_SIZE))
        for i, (c, t) in enumerate(zip(g.lets, rows)):
            st.items.append(Item("letrow", c.name, x + LET_PAD, y + LET_HEAD_H + i * LET_ROW + (LET_ROW - LET_SIZE) // 2,
                                 _tw(t, LET_SIZE), LET_SIZE, t, LET_SIZE))
        right = max(right, x + w)
        bottom = max(bottom, y + h)
    st.width = layout.up8(max(right + layout.MARGIN, out_lay.width))
    st.height = layout.up8(max(bottom + layout.MARGIN, out_lay.height))
    return st


def _right(st: State) -> int:
    xs = [st.layout.width - layout.MARGIN] + [i.x + i.w for i in st.items]
    xs += [x + LINE for ln in st.lines for x, _ in ln.points]
    xs += [x + EXT_HEAD // 2 for ln in st.lines if ln.head == "solid" for x, _ in ln.points[-1:]]
    return max(xs)


def _bottom(st: State) -> int:
    ys = [st.layout.height - layout.MARGIN] + [i.y + i.h for i in st.items]
    ys += [y + EXT_HEAD // 2 for ln in st.lines for _, y in ln.points]
    return max(ys)


# --- kontrole ---------------------------------------------------------------------------------


def _line_pieces(ln: Line) -> list[tuple[tuple[int, int], tuple[int, int]]]:
    return list(zip(ln.points, ln.points[1:]))


def head_box(ln: Line) -> tuple[int, int, int, int] | None:
    """Prostokat grotu linii."""
    if not ln.head:
        return None
    (px, py), (x, y) = ln.points[-2], ln.points[-1]
    size, half = (EXT_HEAD, EXT_HEAD // 2) if ln.head == "solid" else (OPEN_HEAD, OPEN_HALF)
    if px == x:
        return (x - half, min(y, y - size if y > py else y + size), x + half, max(y, y - size if y > py else y + size))
    return (min(x, x - size if x > px else x + size), y - half, max(x, x - size if x > px else x + size), y + half)


def _own(st: State, ln: Line) -> set[str]:
    """Elementy, ktorych linia moze dotykac: wlasny romb, znak listwy, komorka celu, karta trzonka."""
    if ln.kind == "rail":
        rules = {r.name for r in st.graph.rules if r.sign == ln.owner}
        return {ln.owner} | rules
    own = {ln.owner}
    if ln.target:
        own.add(ln.target)
    return own


def check(st: State) -> list[graph.Finding]:
    """Ostrzezenia geometrycznej czesci regul 09-12 i strony szyny (D25-D29)."""
    out: list[graph.Finding] = []
    _check_control_lines(st, out)
    _check_cells_and_lets(st, out)
    _check_effects(st, out)
    _check_numbers(st, out)
    _check_sides(st, out)
    if st.cards:
        _check_cards(st, out)
    return out


def _check_control_lines(st: State, out: list[graph.Finding]) -> None:
    """09 LINIA STEROWANIA: listwa, linia DO SET i akcja zewnetrzna nie przecinaja toru, nie przechodza
    przez obcy znak ani element i nie nakladaja sie na inna linie (D27)."""
    lay = st.layout
    g = st.graph
    clear = layout.TRACK // 2 + LINE // 2 + 1
    for ln in st.lines:
        own = _own(st, ln)
        pieces = _line_pieces(ln)
        for t in lay.tracks:
            if any(layout._seg_dist(p, q, r, s) < clear for p, q in pieces for r, s in layout._pieces(t)):
                out.append(graph.Finding("09", ln.owner, f"{ln.kind} line touches track {t.id}"))
        for sid, c in lay.centers.items():
            if sid in own:
                continue
            r = layout.ARROW // 2 if g.sign(sid).kind == graph.SINK else layout.RING
            if any(layout._pt_dist(c, p, q) < r + LINE for p, q in pieces):
                out.append(graph.Finding("09", ln.owner, f"{ln.kind} line passes through {sid}"))
        boxes = [(m.owner, _box(m)) for m in lay.marks]
        boxes += [(i.owner, _box(i)) for i in st.items if i.kind not in ("bus", "lets")]
        for owner, box in boxes:
            if owner in own:
                continue
            if any(_hit(box, (x - 1, y - 1, x + 1, y + 1)) for p, q in pieces for x, y in layout._samples(p, q)):
                out.append(graph.Finding("09", ln.owner, f"{ln.kind} line passes through {owner}"))
    for i, a in enumerate(st.lines):
        for b in st.lines[i + 1:]:
            if _overlap(a, b):
                out.append(graph.Finding("09", a.owner, f"{a.kind} line runs along {b.kind} line of {b.owner}"))


def _overlap(a: Line, b: Line) -> bool:
    """Dwie linie biegna wspolnie (wspolliniowo na odcinku dluzszym niz punkt) albo stykaja sie
    rownolegle blizej niz grubosc linii."""
    for p, q in _line_pieces(a):
        for r, s in _line_pieces(b):
            same_axis = (p[0] == q[0] == r[0] == s[0]) or (p[1] == q[1] == r[1] == s[1])
            if p[0] == q[0] and r[0] == s[0] and abs(p[0] - r[0]) < 2 * LINE:
                lo, hi = max(min(p[1], q[1]), min(r[1], s[1])), min(max(p[1], q[1]), max(r[1], s[1]))
                if hi - lo > (0 if same_axis else LINE):
                    return True
            if p[1] == q[1] and r[1] == s[1] and abs(p[1] - r[1]) < 2 * LINE:
                lo, hi = max(min(p[0], q[0]), min(r[0], s[0])), min(max(p[0], q[0]), max(r[0], s[0]))
                if hi - lo > (0 if same_axis else LINE):
                    return True
    return False


def crossings(st: State) -> int:
    """Skrzyzowania dwoch linii sterowania (dozwolone, D27): liczba do raportu weryfikacji."""
    n = 0
    for i, a in enumerate(st.lines):
        for b in st.lines[i + 1:]:
            for p, q in _line_pieces(a):
                for r, s in _line_pieces(b):
                    if layout._proper_point(p, q, r, s) is not None:
                        n += 1
    return n


def _check_cells_and_lets(st: State, out: list[graph.Finding]) -> None:
    """10 ODCZYT PRZEZ NAZWE: kazda VAR ma jedna komorke na szynie, kazda LET jeden wiersz tabliczki."""
    g = st.graph
    bus = st.bus
    for c in g.vars:
        cells = st.items_of("cell", c.name)
        if len(cells) != 1:
            out.append(graph.Finding("10", c.name, f"VAR has {len(cells)} cells on the state bus"))
        elif bus is None or not (bus.x <= cells[0].x and cells[0].x + cells[0].w <= bus.x + bus.w
                                 and bus.y <= cells[0].y and cells[0].y + cells[0].h <= bus.y + bus.h):
            out.append(graph.Finding("10", c.name, "VAR cell is not on the state bus"))
    for c in g.lets:
        rows = st.items_of("letrow", c.name)
        if len(rows) != 1:
            out.append(graph.Finding("10", c.name, f"LET has {len(rows)} rows in the LET table"))


def _touches(pt: tuple[int, int], box: tuple[int, int, int, int]) -> bool:
    x, y = pt
    return box[0] <= x <= box[2] and box[1] <= y <= box[3] and (x in (box[0], box[2]) or y in (box[1], box[3]))


def _check_effects(st: State, out: list[graph.Finding]) -> None:
    """11 REGULA NIE ZMIENIA TORU: kazdy DO SET ma linie od swojego rombu do swojej komorki z otwartym
    grotem, kazda akcja zewnetrzna czerwony grot pelny; romb nie ma odcinka toru."""
    g = st.graph
    for r in g.rules:
        rombs = st.items_of("romb", r.name)
        if len(rombs) != 1:
            out.append(graph.Finding("11", r.name, f"rule has {len(rombs)} diamonds"))
            continue
        rb = _box(rombs[0])
        cx, cy = rb[0] + ROMB, rb[1] + ROMB
        vertices = {(cx, rb[1]), (cx, rb[3]), (rb[0], cy), (rb[2], cy)}
        if r.action == "SET":
            lines = st.lines_of("set", r.name)
            cells = st.items_of("cell", r.target or "")
            ok = len(lines) == 1 and lines[0].head == "open" and lines[0].points[0] in vertices and cells \
                and _touches(lines[0].points[-1], _box(cells[0])) and lines[0].target == r.target
            if not ok:
                out.append(graph.Finding("11", r.name, f"DO SET ?{r.target} has no control line from its diamond "
                                                       "to its VAR cell"))
        else:
            lines = st.lines_of("external", r.name)
            if not (len(lines) == 1 and lines[0].head == "solid" and lines[0].points[0] in vertices):
                out.append(graph.Finding("11", r.name, f"DO {r.action} has no solid arrowhead from its diamond"))
    for t in st.layout.tracks:
        if t.src in {r.name for r in g.rules} or t.dst in {r.name for r in g.rules}:
            out.append(graph.Finding("11", t.id, "a diamond has a track"))


def _check_numbers(st: State, out: list[graph.Finding]) -> None:
    """12 KOLEJNOSC W TEKSCIE: numer porzadkowy w rombie przy kilku regulach, `?` przy jednej."""
    g = st.graph
    for r in g.rules:
        for i in st.items_of("romb", r.name):
            want = number_text(g, r)
            if i.text != want:
                out.append(graph.Finding("12", r.name, f"diamond shows {i.text!r} instead of {want!r}"))


def _check_sides(st: State, out: list[graph.Finding]) -> None:
    """Romb wisi po stronie szyny (bez szyny: nad znakiem strumienia ON); 08b, D26."""
    lay = st.layout
    block_of = {sid: b.index for b in lay.blocks for sid in b.signs}
    for r in st.graph.rules:
        if r.sign is None or r.sign not in lay.centers:
            continue
        side = st.sides.get(block_of[r.sign], BELOW)
        ring_y = lay.centers[r.sign][1]
        for i in st.items_of("romb", r.name):
            y = i.y + ROMB
            if (side == BELOW and y >= ring_y) or (side == ABOVE and y <= ring_y):
                out.append(graph.Finding("09", r.name, f"diamond is not on the state bus side of {r.stream}"))


def _check_cards(st: State, out: list[graph.Finding]) -> None:
    """Karty (E5b, D30, D31, D33): kazda instrukcja SELECT ma jedna karte pol z naglowkiem, kazda regula
    jedna karte; trzonek laczy pierscien z gorna albo dolna krawedzia karty; plakietka `?NAZWA` ma
    ksztalt swojej deklaracji i komorke VAR albo wiersz tabliczki LET (regula 10)."""
    g = st.graph
    lay = st.layout
    for c in field_cards(g, lay):
        items = st.items_of("card", c.owner)
        if len(items) != 1:
            out.append(graph.Finding("10", c.owner, f"SELECT has {len(items)} field cards"))
            continue
        head = [i for i in st.items_of("cardname") if i.parent == c.owner]
        if len(head) != 1 or head[0].text != c.header[0]:
            out.append(graph.Finding("10", c.owner, "field card has no header with the stream name"))
        box = _box(items[0])
        for ln in st.lines_of("cardstem", c.sign):
            cx, cy = lay.centers[c.sign]
            (x0, y0), (x1, y1) = ln.points[0], ln.points[-1]
            joined = len(ln.points) == 2 and x0 == x1 == cx and abs(y0 - cy) == layout.RING \
                and box[0] + STEM_EDGE <= x1 <= box[2] - STEM_EDGE and y1 in (box[1], box[3]) \
                and ln.target == c.owner
            if not joined:
                out.append(graph.Finding("10", c.owner, "field card stem does not join its ring and card"))
    for r in g.rules:
        if any(t.name == r.name for t in g.text.rules) and len(st.items_of("rulecard", "rule:" + r.name)) != 1:
            out.append(graph.Finding("10", r.name, "rule has no rule card"))
    vars_ = {v.name for v in g.vars}
    lets = {v.name for v in g.lets}
    for i in st.items:
        if i.kind not in CHIP_KINDS:
            continue
        want = "varchip" if i.owner in vars_ else "letchip" if i.owner in lets else "chip"
        if want == "chip":
            out.append(graph.Finding("10", i.owner, f"badge ?{i.owner} in {i.parent} names no VAR or LET"))
        elif i.kind != want:
            out.append(graph.Finding("10", i.owner, f"badge ?{i.owner} in {i.parent} is drawn as {i.kind}, "
                                                    f"its declaration needs {want}"))
        elif want == "varchip" and len(st.items_of("cell", i.owner)) != 1:
            out.append(graph.Finding("10", i.owner, f"badge ?{i.owner} has no VAR cell"))
        elif want == "letchip" and len(st.items_of("letrow", i.owner)) != 1:
            out.append(graph.Finding("10", i.owner, f"badge ?{i.owner} has no LET row"))


def collisions(st: State) -> list[tuple[str, str]]:
    """Elementy warstwy stanu nie zachodza na siebie ani na elementy, znaki i tory rozkladu. Pojemniki
    (szyna, tabliczka, karty) nie zachodza na siebie, a zawartosc stoi w calosci w swoim."""
    bad: list[tuple[str, str]] = []
    lay = st.layout
    holders = ("bus", "lets") + CARD_KINDS
    solid = [i for i in st.items if i.kind not in holders]
    containers = [i for i in st.items if i.kind in holders]
    for k, a in enumerate(containers):
        for b in containers[k + 1:]:
            if _hit(_box(a), _box(b)):
                bad.append((f"{a.kind}:{a.owner}", f"{b.kind}:{b.owner}"))
    for k, a in enumerate(solid):
        for b in solid[k + 1:]:
            if _hit(_box(a), _box(b)) and not (a.kind == "romb" and b.kind == "romb" and a.owner == b.owner):
                bad.append((f"{a.kind}:{a.owner}", f"{b.kind}:{b.owner}"))
        if not _free_in_layout(lay, _box(a), set()):
            bad.append((f"{a.kind}:{a.owner}", "layout"))
        for c in containers:
            inside = c.x <= a.x and a.x + a.w <= c.x + c.w and c.y <= a.y and a.y + a.h <= c.y + c.h
            if _hit(_box(a), _box(c)) and not inside:
                bad.append((f"{a.kind}:{a.owner}", c.kind))
    for c in containers:
        if not _free_in_layout(lay, _box(c), set()):
            bad.append((c.kind, "layout"))
    for ln in st.lines:
        hb = head_box(ln)
        if hb is None:
            continue
        for a in solid:
            if _hit(hb, _box(a)):
                bad.append((f"head:{ln.owner}", f"{a.kind}:{a.owner}"))
    return bad


def describe(st: State) -> str:
    """Tekstowy zapis warstwy stanu (do porownan bajtowych i przegladu)."""
    lines = [f"state {st.width}x{st.height} sides {dict(sorted(st.sides.items()))}"]
    for i in st.items:
        lines.append(f"item {i.kind} {i.owner} {i.x},{i.y} {i.w}x{i.h} {i.text!r}")
    for ln in st.lines:
        pts = " ".join(f"{x},{y}" for x, y in ln.points)
        lines.append(f"line {ln.kind} {ln.owner} head={ln.head} target={ln.target} {pts}")
    return layout.describe(st.layout) + "\n".join(lines) + "\n"


def load(rql_path: str, xretractor: str | None = None, cards: bool = False) -> State:
    return arrange(layout.load(rql_path, xretractor), cards)


def main(argv: list[str]) -> int:
    cards = "--cards" in argv
    argv = [a for a in argv if a != "--cards"]
    if not argv:
        print("usage: state.py [--cards] file.rql...", file=sys.stderr)
        return 2
    total, failed = 0, False
    for path in argv:
        try:
            st = load(path, cards=cards)
        except (plan.PlanError, source.SourceError, graph.GraphError, layout.LayoutError, OSError) as exc:
            print(f"{path}: error: {exc}")
            failed = True
            continue
        found = graph.check(st.graph) + layout.check(st.layout) + check(st)
        total += len(found)
        print(f"{path}: {st.width}x{st.height} px, {len(st.items_of('romb'))} rules, "
              f"{len(st.items_of('cell'))} VAR cells, {crossings(st)} control line crossings, {len(found)} warnings"
              + (f", {len(st.items_of('card'))} field cards ({len(st.lines_of('cardstem'))} with stems), "
                 f"{len(collisions(st))} collisions" if cards else ""))
        for f in found:
            print(f"  {f}")
    if failed:
        return 2
    return 1 if total else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
