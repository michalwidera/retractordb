"""Biblioteka ksztaltow draw.io i arkusz notacji z wymiarow rql2svg.

Numery decyzji (Dn), ustalen (Fn), etapow (En), sekcji i regul notacji objasnia README.md w tym katalogu.

Wymiary biora sie ze stalych narzedzia (`layout`, `render`, `state`), wiec biblioteka i rysunki
`rql2svg` nie moga sie rozjechac (F10). Konwencja spisu sekcji 09 notacji: wymiar elementu to
geometria wpisywana w draw.io, liczona na osi obrysu, bo draw.io rysuje obrys po osi geometrii.
Pierscien i kropka maja wiec geometrie 42x42 przy obrysie 10 px, czyli 52 px po zewnetrznej
krawedzi (r = 21 w `render.py`); romb 52x52 przy obrysie 4 px liczy sie na osi, jak w D29.
Wzory kreski sa w pikselach z `fixDash=1`: bez niego draw.io mnozy `dashPattern` przez grubosc
linii (rozbieg O wychodzil 10/20 px zamiast 2/4, ogon W 40/40 zamiast 4/4; D20). Rozbieg O i ogon W
sa ksztaltami o stalej dlugosci 64 px (D13), nie krawedziami. Bez szarosci (D19): cztery atramenty
i biel, takze w podpisach arkusza.

Uzycie: `python3 drawio_lib.py KATALOG` zapisuje w katalogu biblioteke
`retractordb-algebra-strumieni.drawio-library`, jej kopie `retractordb-algebra-strumieni-library.xml`
(te same bajty, inne rozszerzenie dla przegladarek, ktore zmieniaja nazwe przy pobieraniu) i arkusz
`retractordb-algebra-strumieni-arkusz.drawio` z kazdym elementem i podpisem. Pliki sa ASCII; ten sam
kod daje bajtowo te same pliki. Na stdout idzie lista zapisanych plikow i liczba elementow.
"""

from __future__ import annotations

import json
import os
import sys
import xml.etree.ElementTree as ET
from dataclasses import dataclass, field
from xml.sax.saxutils import escape

import layout
import render
import state

LIBRARY = "retractordb-algebra-strumieni.drawio-library"
LIBRARY_XML = "retractordb-algebra-strumieni-library.xml"
SHEET = "retractordb-algebra-strumieni-arkusz.drawio"

BLUE, INK, GREEN, RED, WHITE = render.BLUE, render.INK, render.GREEN, render.RED, render.WHITE
COLORS = {BLUE, INK, GREEN, RED, WHITE, "none"}  # D19: nic poza nimi

RING_GEO = 2 * render.R  # 42: os obrysu pierscienia
RING_STROKE = render.RING_STROKE  # 10, razem 52 po zewnetrznej krawedzi
FONT = f"fontFamily={render.PLEX};fontColor={INK};"
TEXT = "text;html=1;strokeColor=none;fillColor=none;" + FONT

# Punkty przylaczenia (sekcja 09, PORTY).
BINARY = "[[0.5,0,0],[0.5,1,0],[1,0.5,0]]"  # a gora, b dol, wyjscie
UNARY = "[[0,0.5,0],[1,0.5,0],[0.5,1,0]]"  # wejscie, wyjscie, trzonek plakietki
THROUGH = "[[0,0.5,0],[1,0.5,0]]"
FOUR = "[[0,0.5,0],[1,0.5,0],[0.5,0,0],[0.5,1,0]]"
EIGHT = ("[[0,0.5,0],[1,0.5,0],[0.5,0,0],[0.5,1,0],"
         "[0.1464,0.1464,0],[0.8536,0.1464,0],[0.1464,0.8536,0],[0.8536,0.8536,0]]")
VERTICAL = "[[0.5,0,0],[0.5,1,0]]"
# Otwarty grot draw.io ma dlugosc endSize + grubosc linii i szerokosc rowna dlugosci: 9 + 3 daje
# dlugosc 12 jak w render.py (state.OPEN_HEAD); szerokosc 12 zamiast 16 to granica ksztaltu draw.io.
OPEN_SIZE = state.OPEN_HEAD - state.LINE


@dataclass(frozen=True)
class Cell:
    """Jedna komorka mxGraph. `parent` to indeks komorki-rodzica w elemencie (grupa, kontener)."""

    style: str
    value: str = ""
    x: int = 0
    y: int = 0
    w: int = 0
    h: int = 0
    edge: tuple[tuple[int, int], tuple[int, int]] | None = None
    parent: int | None = None


@dataclass(frozen=True)
class Item:
    title: str
    w: int
    h: int
    cells: tuple[Cell, ...] = field(default_factory=tuple)


def ring(glyph: str, stroke: str, points: str, size: int = render.GLYPH_SIZE) -> Cell:
    return Cell(f"ellipse;html=1;whiteSpace=wrap;aspect=fixed;fillColor={WHITE};strokeColor={stroke};"
                f"strokeWidth={RING_STROKE};{FONT}fontSize={size};fontStyle=1;verticalAlign=middle;"
                f"align=center;points={points};", glyph, 0, 0, RING_GEO, RING_GEO)


def dot(fill: str, stroke: str, points: str) -> Cell:
    return Cell(f"ellipse;html=1;aspect=fixed;fillColor={fill};strokeColor={stroke};strokeWidth={RING_STROKE};"
                f"points={points};", "", 0, 0, RING_GEO, RING_GEO)


def triangle(size: int) -> Cell:
    return Cell(f"shape=triangle;direction=east;html=1;fillColor={RED};strokeColor=none;points=[[0,0.5,0]];",
                "", 0, 0, size, size)


def rounded(value: str, w: int, h: int, stroke: int, radius: int, size: int, bold: bool, points: str) -> Cell:
    """Prostokat z promieniem naroznika w pikselach (`absoluteArcSize`: promien = arcSize / 2)."""
    weight = "fontStyle=1;" if bold else ""
    return Cell(f"rounded=1;absoluteArcSize=1;arcSize={2 * radius};html=1;whiteSpace=wrap;fillColor={WHITE};"
                f"strokeColor={INK};strokeWidth={stroke};{FONT}fontSize={size};{weight}points={points};",
                value, 0, 0, w, h)


def track(style: str, end: tuple[int, int]) -> Cell:
    return Cell(f"{style}html=1;strokeColor={INK};strokeWidth={layout.TRACK};endArrow=none;startArrow=none;",
                edge=((0, 0), end))


def run_label() -> str:
    return (f"{FONT}fontSize={layout.LABEL_SIZE};verticalLabelPosition=top;verticalAlign=bottom;"
            "labelPosition=center;align=center;spacingBottom=4;")


def dash(pattern: str) -> str:
    return f"dashed=1;dashPattern={pattern};fixDash=1;"


def boxed(title: str, head: str, rows: list[Cell], w: int, head_h: int, row_h: int, pad: int,
          radius: int) -> Item:
    """Tabliczka LET albo karta: kontener z obrysem 3 px, naglowek, kreska 2 px, wiersze."""
    h = head_h + len(rows) * row_h + 8
    arc = f"rounded=1;absoluteArcSize=1;arcSize={2 * radius};" if radius else "rounded=0;"
    box = Cell(f"{arc}html=1;container=1;collapsible=0;fillColor={WHITE};strokeColor={INK};"
               f"strokeWidth={render.LETS_STROKE};", "", 0, 0, w, h)
    cells = [box,
             Cell(f"{TEXT}fontSize={state.HEAD_SIZE};align=left;verticalAlign=middle;", head,
                  pad, 0, w - 2 * pad, head_h, parent=0),
             Cell(f"shape=line;html=1;strokeColor={INK};strokeWidth={render.LETS_RULE};", "",
                  0, head_h - 1, w, 2, parent=0)]
    for i, row in enumerate(rows):
        cells.append(Cell(row.style, row.value, pad, head_h + i * row_h + (row_h - row.h) // 2,
                          row.w or w - 2 * pad, row.h, parent=0))
    return Item(title, w, h, tuple(cells))


def row_text(value: str, h: int) -> Cell:
    return Cell(f"{TEXT}fontSize={state.CARD_SIZE};align=left;verticalAlign=middle;", value, 0, 0, 0, h)


def var_chip(value: str, w: int) -> Cell:
    return Cell(f"shape=card;size={state.CHIP_CUT};flipH=1;html=1;whiteSpace=wrap;fillColor={WHITE};"
                f"strokeColor={INK};strokeWidth={render.CHIP_STROKE};{FONT}fontSize={state.CARD_SIZE};",
                value, 0, 0, w, state.CHIP_H)


def let_chip(value: str, w: int) -> Cell:
    return Cell(f"rounded=0;html=1;whiteSpace=wrap;fillColor={WHITE};strokeColor={INK};"
                f"strokeWidth={render.CHIP_STROKE};{FONT}fontSize={state.CARD_SIZE};",
                value, 0, 0, w, state.CHIP_H)


def items() -> list[Item]:
    """Elementy biblioteki w kolejnosci spisu 09: alfabet, zaczepy, toru, warstwa stanu, karty."""
    out = []
    for glyph, name, points in (("#", "Przeplot", BINARY), ("+", "Suma", BINARY),
                                ("&", "Rozplot lewy", UNARY), ("%", "Rozplot prawy", UNARY),
                                (layout.MINUS, "Roznica", UNARY), (">", "Przesuniecie", UNARY),
                                ("@", "Agse", UNARY)):
        out.append(Item(f"{'-' if glyph == layout.MINUS else glyph} {name}", RING_GEO, RING_GEO,
                        (ring(glyph, BLUE, points),)))
    out.append(Item("min Redukcja (max, avg: zmien glif)", RING_GEO, RING_GEO,
                    (ring("min", BLUE, THROUGH, render.GLYPH_SMALL),)))
    out.append(Item("Sigma Redukcja SUMC", RING_GEO, RING_GEO, (ring("Σ", BLUE, THROUGH),)))
    out.append(Item("Efemeryda / rozgalezienie", RING_GEO, RING_GEO, (dot(GREEN, INK, EIGHT),)))
    out.append(Item("Wejscie zewnetrzne", RING_GEO, RING_GEO, (dot(WHITE, RED, "[[1,0.5,0],[0,0.5,0]]"),)))
    out.append(Item("Pierscien graniczny", RING_GEO, RING_GEO, (dot(WHITE, INK, FOUR),)))
    out.append(Item("Ujscie (grot)", layout.ARROW, layout.ARROW, (triangle(layout.ARROW),)))
    out.append(Item("Stempel tempa", layout.STAMP_W, layout.STAMP_H,
                    (rounded("Δ = 1", layout.STAMP_W, layout.STAMP_H, render.STAMP_STROKE,
                             render.STAMP_RX, layout.STAMP_SIZE, True, THROUGH),)))
    # Ukosnik: kreska jak w render.py (od srodka -9,-18 do +9,+18) i liczba prosto, za kreska.
    cx, cy = layout.BUNDLE_W // 2, layout.BUNDLE_H // 2
    out.append(Item("Ukosnik wiazki", layout.BUNDLE_W + 24, layout.BUNDLE_H, (
        Cell("group;", "", 0, 0, layout.BUNDLE_W + 24, layout.BUNDLE_H),
        Cell(f"html=1;endArrow=none;startArrow=none;strokeColor={INK};strokeWidth={render.BUNDLE_STROKE};",
             edge=((cx - render.BUNDLE_DX, cy - render.BUNDLE_DY), (cx + render.BUNDLE_DX, cy + render.BUNDLE_DY)),
             parent=0),
        Cell(f"{TEXT}fontSize={layout.BUNDLE_SIZE};fontStyle=1;align=left;verticalAlign=bottom;", "1",
             render.BUNDLE_TEXT_DX, -4, 24, 20, parent=0))))
    out.append(Item("Plakietka parametru", layout.BADGE_W, layout.BADGE_H,
                    (rounded("m = 2", layout.BADGE_W, layout.BADGE_H, render.BADGE_STROKE, render.BADGE_RX,
                             layout.BADGE_SIZE, False, "[[0.5,0,0]]"),)))
    out.append(Item("Podpis nazwy", 96, 24, (Cell(f"{TEXT}fontSize={layout.LABEL_SIZE};fontStyle=1;align=center;"
                                                  "verticalAlign=middle;", "core0", 0, 0, 96, 24),)))
    out.append(Item("Tor ortogonalny", 160, 0, (track("edgeStyle=orthogonalEdgeStyle;rounded=0;jettySize=24;"
                                                      "exitPerimeter=0;entryPerimeter=0;", (160, 0)),)))
    out.append(Item("Tor ze skosem 45", 64, 64, (track("edgeStyle=none;rounded=0;", (64, 64)),)))
    out.append(Item("Rozbieg O (kontur)", layout.RUNUP, 2 * render.CONTOUR_DY, (
        Cell(f"shape=partialRectangle;top=1;bottom=1;left=0;right=0;html=1;fillColor=none;strokeColor={INK};"
             f"strokeWidth={render.CONTOUR};{dash(render.ORIGIN_DASH)}{run_label()}points={THROUGH};",
             "O = +2", 0, 0, layout.RUNUP, 2 * render.CONTOUR_DY),)))
    out.append(Item("Ogon W (pasy)", layout.RUNUP, layout.TRACK, (
        Cell(f"shape=line;html=1;strokeColor={INK};strokeWidth={layout.TRACK};{dash(render.TAIL_DASH)}"
             f"{run_label()}points={THROUGH};", "W = 2", 0, 0, layout.RUNUP, layout.TRACK),)))
    out.append(Item("Luk odwracalnosci", 160, 64, (
        Cell(f"edgeStyle=orthogonalEdgeStyle;curved=1;html=1;strokeColor={BLUE};strokeWidth=3;{dash('8 6')}"
             "endArrow=open;endSize=6;", edge=((0, 0), (160, 64))),)))
    # Warstwa stanu (08, 08b; D25-D29).
    out.append(Item("Szyna stanu VAR", 480, state.BUS_H, (
        Cell(f"rounded=0;html=1;fillColor=none;strokeColor={INK};strokeWidth={render.BUS_STROKE};"
             f"{dash(render.BUS_DASH)}{FONT}fontSize={state.HEAD_SIZE};fontStyle=1;align=left;"
             f"verticalAlign=middle;spacingLeft={state.HEAD_PAD};", "VAR", 0, 0, 480, state.BUS_H),)))
    out.append(Item("Komorka VAR", 80, state.CELL_H, (
        Cell(f"shape=card;size={state.CELL_CUT};flipH=1;html=1;whiteSpace=wrap;fillColor={WHITE};"
             f"strokeColor={INK};strokeWidth={render.CELL_STROKE};{FONT}fontSize={state.CELL_SIZE};"
             f"points={VERTICAL};", "N = 0", 0, 0, 80, state.CELL_H),)))
    out.append(Item("Romb reguly", 2 * state.ROMB, 2 * state.ROMB, (
        Cell(f"rhombus;html=1;whiteSpace=wrap;fillColor={WHITE};strokeColor={INK};strokeWidth={render.ROMB_STROKE};"
             f"{FONT}fontSize={state.NUMBER_SIZE};fontStyle=1;points={FOUR};", "1",
             0, 0, 2 * state.ROMB, 2 * state.ROMB),)))
    out.append(Item("Listwa / linia sterowania", 160, 0, (
        Cell(f"edgeStyle=orthogonalEdgeStyle;rounded=0;html=1;strokeColor={INK};strokeWidth={state.LINE};"
             "endArrow=none;startArrow=none;", edge=((0, 0), (160, 0))),)))
    out.append(Item("Linia DO SET", 0, 64, (
        Cell(f"edgeStyle=orthogonalEdgeStyle;rounded=0;html=1;strokeColor={INK};strokeWidth={state.LINE};"
             f"startArrow=none;endArrow=open;endFill=0;endSize={OPEN_SIZE};", edge=((0, 64), (0, 0))),)))
    out.append(Item("Grot akcji DUMP / SYSTEM", state.EXT_HEAD, state.EXT_HEAD, (triangle(state.EXT_HEAD),)))
    out.append(Item("Nazwa akcji", 160, 24, (Cell(f"{TEXT}fontSize={state.ACTION_SIZE};align=center;"
                                                  "verticalAlign=middle;", "DUMP −16 TO 0", 0, 0, 160, 24),)))
    out.append(boxed("Tabliczka LET", "<b>LET</b>",
                     [row_text(t, state.LET_ROW) for t in ("HI = 8", "LO = 3", "MAX_N = 4")],
                     112, state.LET_HEAD_H, state.LET_ROW, state.LET_PAD, 0))
    out.append(boxed("Karta pol", "<b>str1</b>&nbsp; Δ = 1",
                     [row_text("core0[0]", state.CARD_ROW), var_chip("?UP", 42), var_chip("?N", 32)],
                     128, state.CARD_HEAD, state.CARD_ROW, state.CARD_PAD, render.CARD_RX))
    out.append(Item("Plakietka ?VAR", 42, state.CHIP_H, (var_chip("?UP", 42),)))
    out.append(Item("Plakietka ?LET", 42, state.CHIP_H, (let_chip("?HI", 42),)))
    return out


def cells_xml(item: Item, dx: int, dy: int, first: int, layer: str = "1") -> list[ET.Element]:
    """Komorki elementu z identyfikatorami od `first`, przesuniete o (dx, dy) (tylko poziom warstwy)."""
    out = []
    for i, c in enumerate(item.cells):
        parent = layer if c.parent is None else str(first + c.parent)
        ox, oy = (dx, dy) if c.parent is None else (0, 0)
        attrs = {"id": str(first + i), "value": c.value, "style": c.style}
        if c.edge:
            attrs["edge"] = "1"
        else:
            attrs["vertex"] = "1"
        attrs["parent"] = parent
        cell = ET.Element("mxCell", attrs)
        if c.edge:
            geo = ET.SubElement(cell, "mxGeometry", {"relative": "1", "as": "geometry"})
            (x0, y0), (x1, y1) = c.edge
            ET.SubElement(geo, "mxPoint", {"x": str(x0 + ox), "y": str(y0 + oy), "as": "sourcePoint"})
            ET.SubElement(geo, "mxPoint", {"x": str(x1 + ox), "y": str(y1 + oy), "as": "targetPoint"})
        else:
            ET.SubElement(cell, "mxGeometry", {"x": str(c.x + ox), "y": str(c.y + oy), "width": str(c.w),
                                               "height": str(c.h), "as": "geometry"})
        out.append(cell)
    return out


def model(children: list[ET.Element], **attrs: str) -> ET.Element:
    m = ET.Element("mxGraphModel", attrs)
    root = ET.SubElement(m, "root")
    ET.SubElement(root, "mxCell", {"id": "0"})
    ET.SubElement(root, "mxCell", {"id": "1", "parent": "0"})
    root.extend(children)
    return m


def ascii_xml(e: ET.Element) -> str:
    return ET.tostring(e, encoding="unicode").encode("ascii", "xmlcharrefreplace").decode("ascii")


def library(its: list[Item]) -> str:
    entries = [{"title": it.title, "w": it.w, "h": it.h, "aspect": "fixed",
                "xml": ET.tostring(model(cells_xml(it, 0, 0, 2)), encoding="unicode")} for it in its]
    # draw.io parsuje plik jako XML, a JSON czyta z tresci <mxlibrary>: surowe < przerwaloby wczytanie.
    return "<mxlibrary>" + escape(json.dumps(entries, ensure_ascii=True, separators=(",", ":"))) + "</mxlibrary>"


SHEET_W, CAPTION_H, ROW_GAP, COL_GAP, LEFT, TOP = 1360, 20, 64, 72, 80, 112


def sheet(its: list[Item]) -> str:
    """Arkusz: elementy w wierszach od lewej, pod kazdym podpis atramentem (tytul elementu)."""
    children: list[ET.Element] = [
        ET.Element("mxCell", {"id": "2", "value": "Notacja RetractorDB - elementy biblioteki; wymiary: spis sekcji 09",
                              "style": f"{TEXT}fontSize=16;fontStyle=1;align=left;verticalAlign=middle;",
                              "vertex": "1", "parent": "1"})]
    ET.SubElement(children[0], "mxGeometry", {"x": str(LEFT), "y": "40", "width": "800", "height": "24",
                                             "as": "geometry"})
    next_id, x, y, row_h = 3, LEFT, TOP, 0
    for it in its:
        span = max(it.w, 160)
        if x + span > SHEET_W:
            x, y, row_h = LEFT, y + row_h + CAPTION_H + ROW_GAP, 0
        top = y + 24 if it.title.startswith(("O ", "W ", "Rozbieg", "Ogon", "Ukosnik")) else y
        children.extend(cells_xml(it, x, top, next_id))
        next_id += len(it.cells)
        h = max(it.h, 0) + (top - y)
        cap = ET.Element("mxCell", {"id": str(next_id), "value": it.title,
                                    "style": f"{TEXT}fontSize=12;align=left;verticalAlign=middle;",
                                    "vertex": "1", "parent": "1"})
        ET.SubElement(cap, "mxGeometry", {"x": str(x), "y": str(y + h + 16), "width": str(span + 40),
                                          "height": str(CAPTION_H), "as": "geometry"})
        children.append(cap)
        next_id += 1
        row_h = max(row_h, h + 16 + CAPTION_H)
        x += span + COL_GAP
    page_h = y + row_h + ROW_GAP
    m = model(children, dx="1400", dy="900", grid="1", gridSize=str(layout.GRID), guides="1", page="1",
              pageWidth=str(SHEET_W + LEFT), pageHeight=str(page_h), background=WHITE)
    f = ET.Element("mxfile", {"host": "app.diagrams.net"})
    ET.SubElement(f, "diagram", {"name": "Alfabet"}).append(m)
    return ascii_xml(f)


def main(argv: list[str]) -> int:
    if len(argv) != 1 or not os.path.isdir(argv[0]):
        print("usage: drawio_lib.py DIRECTORY", file=sys.stderr)
        return 2
    its = items()
    lib = library(its).encode("ascii")
    for name, data in ((LIBRARY, lib), (LIBRARY_XML, lib), (SHEET, sheet(its).encode("ascii"))):
        with open(os.path.join(argv[0], name), "wb") as fh:
            fh.write(data)
        print(name)
    print(f"{len(its)} elements", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
