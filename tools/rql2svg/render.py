"""Rysowanie SVG planu w notacji algebry strumieni (etap E4).

Numery decyzji (Dn), ustalen (Fn), etapow (En), sekcji i regul notacji objasnia README.md w tym katalogu.

Wejscie to rozklad E3 (`layout.Layout`), wyjscie to dokument SVG. Geometria wedlug spisu sekcji 09
notacji i rysunkow notacji (F10): pierscien r = 21 przy obrysie 10 px (52 px po zewnetrznej
krawedzi), tor 10 px, grot 28x28, stempel 96x40, plakietka 96x32 na trzonku 16 px, ukosnik w 16x40.
Rozstrzygniecia: D7 (kroj), D19 (bez szarosci), D20 (rozbieg O i ogon W), D21 (glif redukcji),
D22 (bez kart pol; karty to etap E5b), D23 (polecenie).

Warstwa stanu (etap E5a, `state.State`; D25-D29): szyna stanu jako przerywany prostokat atramentem
z naglowkiem VAR, komorki VAR ze scietym naroznikiem, tabliczka LET, romby RULE z numerem, listwy
i linie DO SET 3 px z otwartym grotem, akcje zewnetrzne z czerwonym grotem pelnym. Karty z `--cards`
(etap E5b; D30, D31, D33): karta pol z naglowkiem i trzonkiem 3 px, karta reguly pod nazwa reguly,
plakietki `?NAZWA` w wierszach (VAR scieta, LET prostokatna).

Kolory: cztery atramenty z rejestru 03b i biel. `--invert` (02b) zamienia atrament z biela i daje
tlo w kolorze plamy, akcenty zostaja; `--mono` (regula 08) zamienia trzy akcenty na atrament. Oba
przelaczniki mozna laczyc.

Ten sam rozklad daje bajtowo ten sam SVG: wspolrzedne sa calkowite, znaki spoza ASCII ida jako
odwolania `&#N;`, w pliku nie ma dat ani sciezek.

Uzycie: `python3 render.py plik.rql [--alphabet] [--cards] [--invert] [--mono] [--font RODZINA]`
pisze SVG na stdout, a nazwe uzytego kroju i ostrzezenia na stderr; kod wyjscia 1, gdy kontrole
E2, E3 (i E5 poza `--alphabet`) daly ostrzezenia.
"""

from __future__ import annotations

import argparse
import os
import re
import subprocess
import sys
from dataclasses import dataclass
from fractions import Fraction
from typing import Callable

import graph
import layout
import plan
import source
import state

BLUE, INK, GREEN, RED, WHITE = "#6699FF", "#101114", "#17A05C", "#D33A2C", "#FFFFFF"
PLEX = "IBM Plex Mono"
GENERIC = "monospace"

R = layout.RING - 5  # promien osi obrysu: 26 po zewnetrznej krawedzi minus polowa obrysu 10 px
RING_STROKE = 10
TRACK = layout.TRACK
STAMP_STROKE, STAMP_RX = 4, 20
BADGE_STROKE, BADGE_RX = 3, 4
STEM_STROKE = 3
BUNDLE_STROKE = 5
BUNDLE_DX, BUNDLE_DY = 9, 18  # polowa rzutu kreski ukosnika: 26,6 stopnia od pionu, jak w sekcji 04
BUNDLE_TEXT_DX = 20  # liczba za kreska (layout.bundle_width: 16 + 4)
CONTOUR = 2  # linia kropkowanego konturu rozbiegu O (D20)
CONTOUR_DY = TRACK // 2 - CONTOUR // 2  # konturem sa krawedzie toru: y - 4 i y + 4
ORIGIN_DASH = "2 4"  # wzor "1 2" biblioteki w jednostkach grubosci linii 2 px (D20)
TAIL_DASH = "4 4"  # pasy 4 px jak w sekcji 03 (D20)
HALF_ARROW = layout.ARROW // 2
SINK_TIP = layout.SINK_TIP
GLYPH_SIZE, GLYPH_SMALL = 20, 14  # D21: trzyliterowe min, max, avg w 14 px
RUN_LABEL_DY = TRACK // 2 + 8  # linia bazowa etykiety O i W nad torem
SEMIBOLD = 600
ROMB_STROKE = 4  # 08, 08b
CELL_STROKE = 3
LETS_STROKE, LETS_RULE = 3, 2  # tabliczka LET: obrys i kreska pod naglowkiem (08)
BUS_STROKE, BUS_DASH = 2, "6 6"  # szyna stanu: przerywany prostokat atramentem (D19, D29)
LINE = state.LINE
CARD_STROKE, CARD_RX, CARD_RULE = 3, 4, 2  # karty (E5b, D31, D33): obrys, zaokraglenie, kreska naglowka
CHIP_STROKE = 2  # plakietka `?NAZWA` w wierszu karty (D33)

# Metryka kroju o stalej szerokosci (D7): szerokosc z layout.CHAR, wysokosc w em.
CENTER_DROP = Fraction(7, 20)  # linia bazowa napisu wysrodkowanego w pionie: srodek + 0,35 em
BOX_BASE = Fraction(4, 5)  # linia bazowa napisu w prostokacie o wysokosci stopnia
ASCENT = Fraction(3, 4)
DESCENT = Fraction(1, 5)

Runner = Callable[[list[str]], "str | None"]


class RenderError(Exception):
    """Niepoprawne wywolanie (np. kroj, ktorego nazwy nie da sie wpisac do SVG)."""


# --- paleta -----------------------------------------------------------------------------------


@dataclass(frozen=True)
class Palette:
    paper: str  # tlo i wypelnienia (biel, na plamie kolor plamy)
    ink: str  # tor, domena skalarna, napisy, pierscien graniczny
    blue: str  # obrys pierscienia operatora
    green: str  # jadro efemerydy i kropki strukturalnej
    red: str  # grot ujscia i grot akcji zewnetrznej


def palette(invert: bool = False, mono: bool = False) -> Palette:
    paper, ink = (INK, WHITE) if invert else (WHITE, INK)
    if mono:
        return Palette(paper, ink, ink, ink, ink)
    return Palette(paper, ink, BLUE, GREEN, RED)


# --- kroj (D7, D23) ---------------------------------------------------------------------------


@dataclass(frozen=True)
class Font:
    family: str
    origin: str  # --font, fc-list, fc-match albo default
    warning: str | None = None

    def css(self) -> str:
        return GENERIC if self.family == GENERIC else f"'{self.family}', {GENERIC}"


def run_command(cmd: list[str]) -> str | None:
    """Standardowe wyjscie polecenia albo None, gdy polecenia nie ma albo konczy sie bledem."""
    try:
        done = subprocess.run(cmd, capture_output=True, text=True, check=False, timeout=60)
    except (OSError, subprocess.SubprocessError):
        return None
    return done.stdout if done.returncode == 0 else None


def _families(listing: str) -> set[str]:
    """Nazwy rodzin z `fc-list : family` (wiersz moze niesc kilka nazw po przecinku)."""
    return {name.strip() for line in listing.splitlines() for name in line.split(",") if name.strip()}


def _fc_escape(name: str) -> str:
    return re.sub(r"([\\:,\-])", r"\\\1", name)


def _is_fixed(spacing_listing: str) -> bool:
    # fontconfig: 0 proporcjonalny, 90 dual, 100 mono, 110 charcell; dual ma lacinke stalej szerokosci.
    return any(int(v) >= 90 for v in re.findall(r"spacing=(\d+)", spacing_listing))


def choose_font(requested: str | None = None, run: Runner = run_command) -> Font:
    """Kroj wedlug D7: `--font`, inaczej IBM Plex Mono z `fc-list`, inaczej `fc-match monospace`."""
    if requested is not None:
        name = requested.strip()
        if not name or any(c in name for c in "'\"\\<>&;{}") or any(ord(c) < 32 for c in name):
            raise RenderError(f"font family {requested!r} cannot be written to SVG")
        # Wiersz na kroj: "rodzina:spacing=100" dla stalej szerokosci, sama rodzina dla proporcjonalnego
        # (fontconfig nie zapisuje wtedy pola spacing); pusty wynik: kroju nie ma.
        listing = run(["fc-list", f":family={_fc_escape(name)}", "family", "spacing"])
        if listing is None:
            return Font(name, "--font")
        if not listing.strip():
            return Font(name, "--font", f"font '{name}' is not installed; the viewer will substitute another")
        if not _is_fixed(listing):
            return Font(name, "--font", f"font '{name}' is proportional; labels may overflow their plates")
        return Font(name, "--font")
    listing = run(["fc-list", ":", "family"])
    if listing is not None and PLEX in _families(listing):
        return Font(PLEX, "fc-list")
    matched = run(["fc-match", "-f", "%{family}", GENERIC])
    if matched:
        family = matched.split(",")[0].strip()
        if family and not any(c in family for c in "'\"\\<>&;{}"):
            return Font(family, "fc-match")
    return Font(GENERIC, "default")


# --- napisy -----------------------------------------------------------------------------------


@dataclass(frozen=True)
class Text:
    """Napis rysunku: x punktu zaczepienia, y linii bazowej."""

    kind: str  # glyph, label, port, stamp, bundle, badge, origin, tail; warstwa stanu: number, name,
    # action, cell, letrow, head; karty: cardname, carddelta, cardtext, chip
    owner: str  # znak albo tor
    x: int
    y: int
    text: str
    size: int
    weight: int = 400
    anchor: str = "start"  # start albo middle

    def box(self) -> tuple[float, float, float, float]:
        w = layout.text_width(self.text, self.size)
        x0 = self.x - w / 2 if self.anchor == "middle" else self.x
        return x0, self.y - float(ASCENT * self.size), x0 + w, self.y + float(DESCENT * self.size)


def _centered_base(cy: int, size: int) -> int:
    return cy + round(CENTER_DROP * size)


def _box_base(top: int, size: int) -> int:
    return top + round(BOX_BASE * size)


def glyph_size(glyph: str) -> int:
    return GLYPH_SMALL if len(glyph) > 1 else GLYPH_SIZE


def texts(lay: layout.Layout) -> list[Text]:
    """Wszystkie napisy rysunku w kolejnosci rysowania (D19: tylko atrament)."""
    g = lay.graph
    out: list[Text] = []
    for s in g.signs:
        if s.kind == graph.OPERATOR and s.glyph:
            cx, cy = lay.centers[s.id]
            size = glyph_size(s.glyph)
            out.append(Text("glyph", s.id, cx, _centered_base(cy, size), s.glyph, size, SEMIBOLD, "middle"))
    for m in lay.marks:
        if m.kind == "stamp":
            out.append(Text("stamp", m.owner, m.x + m.w // 2, _centered_base(m.y + m.h // 2, m.size), m.text,
                            m.size, SEMIBOLD, "middle"))
        elif m.kind == "bundle":
            cy = m.y + m.h // 2
            out.append(Text("bundle", m.owner, m.x + BUNDLE_TEXT_DX, cy - BUNDLE_DY // 2, m.text, m.size, SEMIBOLD))
        elif m.kind == "badge":
            out.append(Text("badge", m.owner, m.x + m.w // 2, _centered_base(m.y + m.h // 2, m.size), m.text,
                            m.size, 400, "middle"))
        elif m.kind in ("origin", "tail", "origin0", "tail0"):  # origin0, tail0: tylko etykieta (D49)
            cy = m.y + m.h // 2
            out.append(Text(m.kind, m.owner, m.x + m.w // 2, cy - RUN_LABEL_DY, m.text, m.size, 400, "middle"))
        elif m.kind == "label":
            # Srodek prostokata podpisu: nad pierscieniem to x pierscienia, po przeniesieniu (D29, D35) obok.
            out.append(Text("label", m.owner, m.x + m.w // 2, _box_base(m.y, m.size), m.text, m.size, SEMIBOLD,
                            "middle"))
        elif m.kind == "port":
            out.append(Text("port", m.owner, m.x, _box_base(m.y, m.size), m.text, m.size))
        elif m.kind == "out":
            out.append(Text("out", m.owner, m.x, _box_base(m.y, m.size), m.text, m.size))
    return out


STATE_TEXT_KINDS = ("number", "name", "action", "cell", "letrow", "head", "cardname", "carddelta", "cardtext",
                    "chip")


def state_texts(st: state.State) -> list[Text]:
    """Napisy warstwy stanu (D29): numer w rombie, nazwa reguly, etykieta akcji, komorka VAR,
    naglowki VAR i LET, wiersze tabliczki."""
    out: list[Text] = []
    for i in st.items:
        cx, cy = i.x + i.w // 2, i.y + i.h // 2
        if i.kind == "romb":
            out.append(Text("number", i.owner, cx, _centered_base(cy, i.size), i.text, i.size, SEMIBOLD, "middle"))
        elif i.kind == "cell":
            out.append(Text("cell", i.owner, cx, _centered_base(cy, i.size), i.text, i.size, 400, "middle"))
        elif i.kind == "name":
            out.append(Text("name", i.owner, cx, _box_base(i.y, i.size), i.text, i.size, SEMIBOLD, "middle"))
        elif i.kind == "action":
            out.append(Text("action", i.owner, cx, _box_base(i.y, i.size), i.text, i.size, 400, "middle"))
        elif i.kind == "letrow":
            out.append(Text("letrow", i.owner, i.x, _box_base(i.y, i.size), i.text, i.size))
        elif i.kind == "bus":
            out.append(Text("head", i.owner, i.x + state.HEAD_PAD, _centered_base(cy, i.size), i.text, i.size,
                            SEMIBOLD))
        elif i.kind == "lets":
            hy = i.y + state.LET_HEAD_H // 2
            out.append(Text("head", i.owner, i.x + state.LET_PAD, _centered_base(hy, i.size), i.text, i.size,
                            SEMIBOLD))
        elif i.kind == "cardname":
            out.append(Text("cardname", i.parent, i.x, _centered_base(cy, i.size), i.text, i.size, SEMIBOLD))
        elif i.kind in ("carddelta", "cardtext"):
            out.append(Text(i.kind, i.parent, i.x, _centered_base(cy, i.size), i.text, i.size))
        elif i.kind in state.CHIP_KINDS:
            out.append(Text("chip", i.owner, cx, _centered_base(cy, i.size), i.text, i.size, 400, "middle"))
    return out


def _open_head(ln: state.Line) -> list[tuple[int, int]]:
    """Otwarty grot linii DO SET: ramiona od czubka wstecz wzdluz ostatniego odcinka (08)."""
    (px, py), (x, y) = ln.points[-2], ln.points[-1]
    a, h = state.OPEN_HEAD, state.OPEN_HALF
    if px == x:
        s = 1 if y > py else -1
        return [(x - h, y - s * a), (x, y), (x + h, y - s * a)]
    s = 1 if x > px else -1
    return [(x - s * a, y - h), (x, y), (x - s * a, y + h)]


def _solid_head(ln: state.Line) -> tuple[list[tuple[int, int]], list[tuple[int, int]]]:
    """Linia akcji zewnetrznej skrocona do podstawy grotu i trojkat grotu 24x24 (08)."""
    (px, py), (x, y) = ln.points[-2], ln.points[-1]
    a, h = state.EXT_HEAD, state.EXT_HEAD // 2
    if px == x:
        s = 1 if y > py else -1
        base = (x, y - s * a)
        tri = [(x - h, y - s * a), (x, y), (x + h, y - s * a)]
    else:
        s = 1 if x > px else -1
        base = (x - s * a, y)
        tri = [(x - s * a, y - h), (x, y), (x - s * a, y + h)]
    return ln.points[:-1] + [base], tri


def _pts(points: list[tuple[int, int]]) -> str:
    return " ".join(f"{x},{y}" for x, y in points)


# --- tory -------------------------------------------------------------------------------------


def _cuts(lay: layout.Layout, t: layout.Track) -> list[tuple[int, int, str]]:
    """Przedzialy prostej czesci toru bez pelnego atramentu: rozbieg O i ogon W (D20).

    Kontur O siega do poczatku ogona W, gdy ten stoi tuz za nim (przerwa DECO_GAP), wiec miedzy nimi
    nie zostaje okruch pelnego toru.
    """
    runs = sorted((m for m in lay.marks_of(t.id) if m.kind in ("origin", "tail") and m.w > 0), key=lambda m: m.x)
    out: list[tuple[int, int, str]] = []
    for i, m in enumerate(runs):
        x1 = m.x + m.w
        if i + 1 < len(runs) and 0 <= runs[i + 1].x - x1 <= layout.DECO_GAP:
            x1 = runs[i + 1].x
        out.append((m.x, x1, m.kind))
    return out


def _split(points: list[tuple[int, int]], y: int, cuts: list[tuple[int, int]]) -> list[list[tuple[int, int]]]:
    """Lamana bez przedzialow x na poziomych odcinkach w prawo na wysokosci y."""
    lines: list[list[tuple[int, int]]] = [[points[0]]]
    for p, q in zip(points, points[1:]):
        if p[1] == q[1] == y and p[0] < q[0]:
            for a, b in cuts:
                a, b = max(a, p[0]), min(b, q[0])
                if a >= b:
                    continue
                lines[-1].append((a, y))
                lines.append([(b, y)])
        lines[-1].append(q)
    out = []
    for line in lines:
        pts = [pt for i, pt in enumerate(line) if i == 0 or pt != line[i - 1]]
        if len(pts) >= 2:
            out.append(pts)
    return out


def track_lines(lay: layout.Layout, t: layout.Track) -> list[list[tuple[int, int]]]:
    """Przebieg toru do narysowania: bez przedzialow O i W, przed grotem ujscia skrocony do podstawy."""
    pts = list(t.points)
    if len(pts) >= 2 and lay.graph.sign(t.dst).kind == graph.SINK:
        (ax, ay), (bx, by) = pts[-2], pts[-1]
        direction = lay.sink_dirs.get(t.dst, "E")
        if direction == "NE" and bx - ax == ay - by and bx - SINK_TIP > ax:
            pts[-1] = (bx - SINK_TIP, by + SINK_TIP)
        elif direction == "SE" and bx - ax == by - ay and bx - SINK_TIP > ax:
            pts[-1] = (bx - SINK_TIP, by - SINK_TIP)
        elif ay == by and bx - HALF_ARROW > ax:
            pts[-1] = (bx - HALF_ARROW, by)
    if t.straight is None:
        return [pts]
    return _split(pts, t.straight[2], [(a, b) for a, b, _ in _cuts(lay, t)])


def path_data(points: list[tuple[int, int]]) -> str:
    out = [f"M{points[0][0]} {points[0][1]}"]
    for (ax, ay), (bx, by) in zip(points, points[1:]):
        if ay == by:
            out.append(f"H{bx}")
        elif ax == bx:
            out.append(f"V{by}")
        else:
            out.append(f"L{bx} {by}")
    return " ".join(out)


# --- SVG --------------------------------------------------------------------------------------


def _xml(text: str) -> str:
    """Tekst XML w ASCII: znaki specjalne i spoza ASCII jako odwolania."""
    out = []
    for c in text:
        if c == "&":
            out.append("&amp;")
        elif c == "<":
            out.append("&lt;")
        elif c == ">":
            out.append("&gt;")
        elif c == '"':
            out.append("&quot;")
        elif ord(c) > 126 or ord(c) < 32:
            out.append(f"&#{ord(c)};")
        else:
            out.append(c)
    return "".join(out)


def _text(t: Text, color: str) -> str:
    attrs = [f'class="{t.kind}"', f'x="{t.x}"', f'y="{t.y}"', f'font-size="{t.size}"']
    if t.weight != 400:
        attrs.append(f'font-weight="{t.weight}"')
    if t.anchor != "start":
        attrs.append(f'text-anchor="{t.anchor}"')
    attrs.append(f'fill="{color}"')
    return f"<text {' '.join(attrs)}>{_xml(t.text)}</text>"


def render(scene: layout.Layout | state.State, font: Font | str = PLEX, invert: bool = False,
           mono: bool = False, title: str = "") -> str:
    """Dokument SVG rozkladu E3 albo rozkladu z warstwa stanu E5 (karty, gdy `state.State.cards`)."""
    if isinstance(font, str):
        font = Font(font, "--font")
    pal = palette(invert, mono)
    st = scene if isinstance(scene, state.State) else None
    lay = st.layout if st is not None else scene
    g = lay.graph
    w, h = (st.width, st.height) if st is not None else (lay.width, lay.height)
    out = ['<?xml version="1.0" encoding="UTF-8"?>',
           f'<svg xmlns="http://www.w3.org/2000/svg" width="{w}" height="{h}" viewBox="0 0 {w} {h}" '
           f'role="img" aria-label="{_xml(title or "plan")}">']
    if title:
        out.append(f"<title>{_xml(title)}</title>")
    out.append(f'<rect class="paper" x="0" y="0" width="{w}" height="{h}" fill="{pal.paper}"/>')
    out.append(f'<g font-family="{_xml(font.css())}">')

    # Szyna stanu pod wszystkim: przerywany prostokat bez wypelnienia (D29).
    if st is not None and st.bus is not None:
        b = st.bus
        out.append(f'<rect class="bus" x="{b.x}" y="{b.y}" width="{b.w}" height="{b.h}" fill="none" '
                   f'stroke="{pal.ink}" stroke-width="{BUS_STROKE}" stroke-dasharray="{BUS_DASH}"/>')

    # Tory: pelny atrament poza przedzialami O i W (D20). W trybie --alphabet zaokraglone konce (02b).
    linecap = "round" if lay.alphabet else "butt"
    out.append(f'<g class="tracks" fill="none" stroke="{pal.ink}" stroke-width="{TRACK}" '
               f'stroke-linecap="{linecap}" stroke-linejoin="round">')
    for t in lay.tracks:
        for line in track_lines(lay, t):
            out.append(f'<path class="track" d="{path_data(line)}"/>')
    out.append("</g>")

    # Rozbieg O (kropkowany kontur na krawedziach toru) i ogon W (pasy w osi toru).
    for t in lay.tracks:
        if t.straight is None:
            continue
        y = t.straight[2]
        for x0, x1, kind in _cuts(lay, t):
            if kind == "origin":
                out.append(f'<path class="origin" d="M{x0} {y - CONTOUR_DY} H{x1} M{x0} {y + CONTOUR_DY} H{x1}" '
                           f'fill="none" stroke="{pal.ink}" stroke-width="{CONTOUR}" '
                           f'stroke-dasharray="{ORIGIN_DASH}"/>')
            else:
                out.append(f'<path class="tail" d="M{x0} {y} H{x1}" fill="none" stroke="{pal.ink}" '
                           f'stroke-width="{TRACK}" stroke-dasharray="{TAIL_DASH}"/>')

    # Stemple tempa i ukosniki wiazki.
    for m in lay.marks:
        if m.kind == "stamp":
            out.append(f'<rect class="stamp" x="{m.x}" y="{m.y}" width="{m.w}" height="{m.h}" rx="{STAMP_RX}" '
                       f'fill="{pal.paper}" stroke="{pal.ink}" stroke-width="{STAMP_STROKE}"/>')
        elif m.kind == "bundle":
            cx, cy = m.x + layout.BUNDLE_W // 2, m.y + m.h // 2
            out.append(f'<path class="bundle" d="M{cx - BUNDLE_DX} {cy - BUNDLE_DY} L{cx + BUNDLE_DX} '
                       f'{cy + BUNDLE_DY}" fill="none" stroke="{pal.ink}" stroke-width="{BUNDLE_STROKE}"/>')

    # Trzonki i plakietki parametrow (regula 06).
    for m in lay.marks:
        if m.kind == "badge":
            cx, cy = lay.centers[m.owner]
            out.append(f'<path class="stem" d="M{cx} {cy + layout.RING} V{m.y}" fill="none" stroke="{pal.ink}" '
                       f'stroke-width="{STEM_STROKE}"/>')
            out.append(f'<rect class="badge" x="{m.x}" y="{m.y}" width="{m.w}" height="{m.h}" rx="{BADGE_RX}" '
                       f'fill="{pal.paper}" stroke="{pal.ink}" stroke-width="{BADGE_STROKE}"/>')

    if st is not None:
        out.extend(_state_shapes(st, pal))

    # Znaki: pierscien przeslania tor (02b), wiec stoja nad torami.
    for s in g.signs:
        cx, cy = lay.centers[s.id]
        if s.kind == graph.SINK:
            direction = lay.sink_dirs.get(s.id, "E")
            if direction == "NE":
                u = SINK_TIP
                pts = f"{cx + u},{cy - u} {cx - 2 * u},{cy} {cx},{cy + 2 * u}"
            elif direction == "SE":
                u = SINK_TIP
                pts = f"{cx + u},{cy + u} {cx},{cy - 2 * u} {cx - 2 * u},{cy}"
            else:
                a = HALF_ARROW
                pts = f"{cx - a},{cy - a} {cx + a},{cy} {cx - a},{cy + a}"
            out.append(f'<polygon class="sink" points="{pts}" fill="{pal.red}"/>')
            continue
        if s.kind in (graph.EPHEMERAL, graph.DOT):
            fill, stroke = pal.green, pal.ink
        elif s.kind == graph.OPERATOR:
            fill, stroke = pal.paper, pal.blue
        else:
            fill, stroke = pal.paper, pal.ink
        out.append(f'<circle class="{s.kind}" cx="{cx}" cy="{cy}" r="{R}" fill="{fill}" stroke="{stroke}" '
                   f'stroke-width="{RING_STROKE}"/>')

    for t in texts(lay) + (state_texts(st) if st is not None else []):
        out.append(_text(t, pal.ink))
    out.append("</g>")
    out.append("</svg>")
    return "\n".join(out) + "\n"


def _state_shapes(st: state.State, pal: Palette) -> list[str]:
    """Linie 3 px, groty, romby, komorki VAR i tabliczka LET (08, 08b; D25-D29)."""
    out: list[str] = []
    for ln in st.lines:
        pts = ln.points
        tri = None
        if ln.head == "solid":
            pts, tri = _solid_head(ln)
        out.append(f'<path class="{ln.kind}" d="{path_data(pts)}" fill="none" stroke="{pal.ink}" '
                   f'stroke-width="{LINE}" stroke-linejoin="round"/>')
        if ln.head == "open":
            out.append(f'<polyline class="open-head" points="{_pts(_open_head(ln))}" fill="none" stroke="{pal.ink}" '
                       f'stroke-width="{LINE}" stroke-linejoin="round" stroke-linecap="round"/>')
        elif tri is not None:
            out.append(f'<polygon class="solid-head" points="{_pts(tri)}" fill="{pal.red}"/>')
    for i in st.items:
        if i.kind == "romb":
            cx, cy, r = i.x + i.w // 2, i.y + i.h // 2, i.w // 2
            out.append(f'<polygon class="romb" points="{_pts([(cx, cy - r), (cx + r, cy), (cx, cy + r), (cx - r, cy)])}" '
                       f'fill="{pal.paper}" stroke="{pal.ink}" stroke-width="{ROMB_STROKE}" stroke-linejoin="round"/>')
        elif i.kind == "cell":
            x0, y0, x1, y1, c = i.x, i.y, i.x + i.w, i.y + i.h, state.CELL_CUT
            out.append(f'<polygon class="cell" points="{_pts([(x0, y0), (x1 - c, y0), (x1, y0 + c), (x1, y1), (x0, y1)])}" '
                       f'fill="{pal.paper}" stroke="{pal.ink}" stroke-width="{CELL_STROKE}" stroke-linejoin="round"/>')
        elif i.kind == "lets":
            out.append(f'<rect class="lets" x="{i.x}" y="{i.y}" width="{i.w}" height="{i.h}" fill="{pal.paper}" '
                       f'stroke="{pal.ink}" stroke-width="{LETS_STROKE}"/>')
            hy = i.y + state.LET_HEAD_H
            out.append(f'<path class="lets-rule" d="M{i.x} {hy} H{i.x + i.w}" fill="none" stroke="{pal.ink}" '
                       f'stroke-width="{LETS_RULE}"/>')
        elif i.kind in state.CARD_KINDS:
            out.append(f'<rect class="{i.kind}" x="{i.x}" y="{i.y}" width="{i.w}" height="{i.h}" rx="{CARD_RX}" '
                       f'fill="{pal.paper}" stroke="{pal.ink}" stroke-width="{CARD_STROKE}"/>')
            if i.kind == "card":
                hy = i.y + state.CARD_HEAD
                out.append(f'<path class="card-rule" d="M{i.x} {hy} H{i.x + i.w}" fill="none" stroke="{pal.ink}" '
                           f'stroke-width="{CARD_RULE}"/>')
        elif i.kind == "varchip":
            x0, y0, x1, y1, c = i.x, i.y, i.x + i.w, i.y + i.h, state.CHIP_CUT
            out.append(f'<polygon class="varchip" points="{_pts([(x0, y0), (x1 - c, y0), (x1, y0 + c), (x1, y1), (x0, y1)])}" '
                       f'fill="{pal.paper}" stroke="{pal.ink}" stroke-width="{CHIP_STROKE}" stroke-linejoin="round"/>')
        elif i.kind in ("letchip", "chip"):
            out.append(f'<rect class="{i.kind}" x="{i.x}" y="{i.y}" width="{i.w}" height="{i.h}" fill="{pal.paper}" '
                       f'stroke="{pal.ink}" stroke-width="{CHIP_STROKE}"/>')
    return out


# --- polecenie --------------------------------------------------------------------------------


def main(argv: list[str], run: Runner = run_command) -> int:
    ap = argparse.ArgumentParser(prog="render.py", description="Draw one RQL query plan as SVG on stdout.")
    ap.add_argument("rql", help="RQL file")
    ap.add_argument("--alphabet", action="store_true",
                    help="alphabet-only flow plan without state, O/W or port letters (section 02b)")
    ap.add_argument("--cards", action="store_true", help="field and rule cards (sections 06 and 08b)")
    ap.add_argument("--invert", action="store_true", help="white on a black plate (section 02b)")
    ap.add_argument("--mono", action="store_true", help="black test, no accent colours (rule 08)")
    ap.add_argument("--font", help="font family (default: IBM Plex Mono, else fc-match monospace)")
    args = ap.parse_args(argv)
    if args.alphabet and args.cards:
        print("render.py: refused: --alphabet cannot be combined with --cards", file=sys.stderr)
        return 2
    try:
        font = choose_font(args.font, run)
        if args.alphabet:
            scene: layout.Layout | state.State = layout.load(args.rql, alphabet=True)
        else:
            scene = state.load(args.rql, cards=args.cards)
    except (RenderError, plan.PlanError, source.SourceError, graph.GraphError, layout.LayoutError,
            OSError, UnicodeDecodeError) as exc:
        print(f"{args.rql}: error: {exc}", file=sys.stderr)
        return 2
    print(f"render.py: font '{font.family}' ({font.origin})", file=sys.stderr)
    if font.warning:
        print(f"render.py: warning: {font.warning}", file=sys.stderr)
    if isinstance(scene, layout.Layout):
        found = graph.check(scene.graph) + layout.check(scene)
    else:
        found = graph.check(scene.graph) + layout.check(scene.layout) + state.check(scene)
    for f in found:
        print(f"{args.rql}: {f}", file=sys.stderr)
    sys.stdout.write(render(scene, font, args.invert, args.mono, os.path.basename(args.rql)))
    return 1 if found else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
