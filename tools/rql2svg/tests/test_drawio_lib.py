"""Biblioteka draw.io i arkusz z `drawio_lib.py`.

Numery Dn, Fn, En, sekcji i regul notacji objasnia README.md narzedzia.

Test czyta wygenerowana biblioteke tak, jak czyta ja draw.io (XML, potem JSON z tresci <mxlibrary>,
potem model kazdego elementu) i porownuje wymiary ze stalymi rql2svg: zewnetrzny gabaryt pierscienia
i kropki, stempel, plakietka, grot, ukosnik, rozbieg O, ogon W, warstwa stanu i karty (spis sekcji 09).
Pomiar eksportu SVG z draw.io (`drawio -x -f svg` arkusza) dal te same liczby; tu sprawdzamy
plik, bez draw.io.
"""

from __future__ import annotations

import contextlib
import io
import json
import os
import re
import sys
import tempfile
import unittest
import xml.etree.ElementTree as ET

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))

import drawio_lib  # noqa: E402
import layout  # noqa: E402
import render  # noqa: E402
import state  # noqa: E402


def styles(s: str) -> dict[str, str]:
    out = {}
    for part in s.split(";"):
        if part:
            k, _, v = part.partition("=")
            out[k] = v
    return out


def library() -> dict[str, list[ET.Element]]:
    """Tytul elementu -> komorki jego modelu (bez komorek 0 i 1)."""
    root = ET.fromstring(drawio_lib.library(drawio_lib.items()))
    assert root.tag == "mxlibrary"
    out = {}
    for entry in json.loads(root.text):
        model = ET.fromstring(entry["xml"])
        out[entry["title"]] = [c for c in model.iter("mxCell") if c.get("id") not in ("0", "1")]
    return out


def geo(cell: ET.Element) -> tuple[int, int]:
    g = cell.find("mxGeometry")
    return int(g.get("width")), int(g.get("height"))


class LibraryTest(unittest.TestCase):

    @classmethod
    def setUpClass(cls):
        cls.lib = library()

    def first(self, title: str) -> tuple[ET.Element, dict[str, str]]:
        cell = self.lib[title][0]
        return cell, styles(cell.get("style"))

    def test_rings_and_dots_are_52_outside(self):
        """F10: geometria na osi obrysu, wiec 42 + obrys 10 = 52 po zewnetrznej krawedzi (sekcja 09)."""
        titles = ["# Przeplot", "+ Suma", "& Rozplot lewy", "% Rozplot prawy", "- Roznica", "> Przesuniecie",
                  "@ Agse", "min Redukcja (max, avg: zmien glif)", "Sigma Redukcja SUMC",
                  "Efemeryda / rozgalezienie", "Wejscie zewnetrzne", "Pierscien graniczny"]
        for title in titles:
            with self.subTest(title):
                cell, st = self.first(title)
                w, h = geo(cell)
                self.assertEqual((w, h), (2 * render.R, 2 * render.R))
                self.assertEqual(w + int(st["strokeWidth"]), 2 * layout.RING)

    def test_operator_glyphs(self):
        """Glif 20 px polgrubo, trzyliterowy glif redukcji 14 px (D21), minus jak w narzedziu."""
        self.assertEqual(self.first("- Roznica")[0].get("value"), layout.MINUS)
        self.assertEqual(self.first("# Przeplot")[1]["fontSize"], str(render.GLYPH_SIZE))
        self.assertEqual(self.first("min Redukcja (max, avg: zmien glif)")[1]["fontSize"], str(render.GLYPH_SMALL))
        self.assertEqual(self.first("Sigma Redukcja SUMC")[1]["fontSize"], str(render.GLYPH_SIZE))
        self.assertEqual(self.first("# Przeplot")[1]["points"], "[[0.5,0,0],[0.5,1,0],[1,0.5,0]]")

    def test_track_marks(self):
        cell, st = self.first("Stempel tempa")
        self.assertEqual(geo(cell), (layout.STAMP_W, layout.STAMP_H))
        self.assertEqual((st["strokeWidth"], int(st["arcSize"]) // 2), (str(render.STAMP_STROKE), render.STAMP_RX))
        cell, st = self.first("Plakietka parametru")
        self.assertEqual(geo(cell), (layout.BADGE_W, layout.BADGE_H))
        self.assertEqual((st["strokeWidth"], int(st["arcSize"]) // 2), (str(render.BADGE_STROKE), render.BADGE_RX))
        self.assertEqual(geo(self.first("Ujscie (grot)")[0]), (layout.ARROW, layout.ARROW))
        self.assertEqual(geo(self.first("Grot akcji DUMP / SYSTEM")[0]), (state.EXT_HEAD, state.EXT_HEAD))
        line = self.lib["Ukosnik wiazki"][1]
        pts = [(int(p.get("x")), int(p.get("y"))) for p in line.iter("mxPoint")]
        self.assertEqual((pts[1][0] - pts[0][0], pts[1][1] - pts[0][1]), (2 * render.BUNDLE_DX, 2 * render.BUNDLE_DY))

    def test_origin_and_tail_in_pixels(self):
        """D13, D20: odcinki 64 px, wzory w pikselach (fixDash), kontur O na krawedziach toru."""
        cell, st = self.first("Rozbieg O (kontur)")
        self.assertEqual(geo(cell), (layout.RUNUP, 2 * render.CONTOUR_DY))
        self.assertEqual((st["strokeWidth"], st["dashPattern"], st["fixDash"]), (str(render.CONTOUR),
                                                                               render.ORIGIN_DASH, "1"))
        cell, st = self.first("Ogon W (pasy)")
        self.assertEqual(geo(cell), (layout.RUNUP, layout.TRACK))
        self.assertEqual((st["strokeWidth"], st["dashPattern"], st["fixDash"]), (str(layout.TRACK),
                                                                               render.TAIL_DASH, "1"))

    def test_every_dash_is_fixed(self):
        for title, cells in self.lib.items():
            for c in cells:
                st = styles(c.get("style"))
                if st.get("dashed") == "1":
                    with self.subTest(title):
                        self.assertEqual(st.get("fixDash"), "1")

    def test_state_layer(self):
        """D29: romb 52x52 obrys 4, komorka wys. 32 sciecie 12 obrys 3, szyna 64 obrys 2 wzor 6 6."""
        cell, st = self.first("Romb reguly")
        self.assertEqual(geo(cell), (2 * state.ROMB, 2 * state.ROMB))
        self.assertEqual(st["strokeWidth"], str(render.ROMB_STROKE))
        cell, st = self.first("Komorka VAR")
        self.assertEqual((geo(cell)[1], st["size"], st["strokeWidth"], st["flipH"]),
                         (state.CELL_H, str(state.CELL_CUT), str(render.CELL_STROKE), "1"))
        cell, st = self.first("Szyna stanu VAR")
        self.assertEqual((geo(cell)[1], st["strokeWidth"], st["dashPattern"]),
                         (state.BUS_H, str(render.BUS_STROKE), render.BUS_DASH))
        for title in ("Listwa / linia sterowania", "Linia DO SET"):
            self.assertEqual(self.first(title)[1]["strokeWidth"], str(state.LINE))
        st = self.first("Linia DO SET")[1]
        self.assertEqual(int(st["endSize"]) + state.LINE, state.OPEN_HEAD)

    def test_boxes_and_chips(self):
        """D28, D31, D33: tabliczka LET i karta - naglowek, kreska 2 px, wiersze; plakietki 24 px."""
        lets = self.lib["Tabliczka LET"]
        self.assertEqual(geo(lets[0]), (112, state.LET_HEAD_H + 3 * state.LET_ROW + 8))
        self.assertEqual(styles(lets[2].get("style"))["strokeWidth"], str(render.LETS_RULE))
        card = self.lib["Karta pol"]
        self.assertEqual(geo(card[0])[1], state.CARD_HEAD + 3 * state.CARD_ROW + 8)
        self.assertEqual(int(styles(card[0].get("style"))["arcSize"]) // 2, render.CARD_RX)
        self.assertTrue(all(c.get("parent") == card[0].get("id") for c in card[1:]))
        for title in ("Plakietka ?VAR", "Plakietka ?LET"):
            cell, st = self.first(title)
            self.assertEqual((geo(cell)[1], st["strokeWidth"]), (state.CHIP_H, str(render.CHIP_STROKE)))
        self.assertEqual(self.first("Plakietka ?VAR")[1]["size"], str(state.CHIP_CUT))

    def test_four_inks_and_white(self):
        """D19: zadnej szarosci w bibliotece i arkuszu."""
        text = drawio_lib.library(drawio_lib.items()) + drawio_lib.sheet(drawio_lib.items())
        colors = set(re.findall(r"(?:fill|stroke|font)Color=([^;&]*)", text))
        self.assertLessEqual(colors, drawio_lib.COLORS)

    def test_sheet_holds_every_item(self):
        sheet = ET.fromstring(drawio_lib.sheet(drawio_lib.items()))
        texts = {c.get("value") for c in sheet.iter("mxCell")}
        for title in self.lib:
            self.assertIn(title, texts)
        sheet_styles = {c.get("style") for c in sheet.iter("mxCell")}
        for title, cells in self.lib.items():
            for c in cells:
                self.assertIn(c.get("style"), sheet_styles, title)


class CommandTest(unittest.TestCase):

    def test_writes_three_ascii_files_twice_the_same(self):
        with tempfile.TemporaryDirectory() as one, tempfile.TemporaryDirectory() as two:
            for d in (one, two):
                with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                    self.assertEqual(drawio_lib.main([d]), 0)
            names = sorted(os.listdir(one))
            self.assertEqual(names, sorted([drawio_lib.LIBRARY, drawio_lib.LIBRARY_XML, drawio_lib.SHEET]))
            data = {}
            for n in names:
                with open(os.path.join(one, n), "rb") as a, open(os.path.join(two, n), "rb") as b:
                    data[n] = a.read()
                    self.assertEqual(data[n], b.read())
                data[n].decode("ascii")
            self.assertEqual(data[drawio_lib.LIBRARY], data[drawio_lib.LIBRARY_XML])

    def test_refuses_missing_directory(self):
        with contextlib.redirect_stderr(io.StringIO()) as err:
            self.assertEqual(drawio_lib.main(["/nonexistent/dir"]), 2)
        self.assertIn("usage", err.getvalue())


if __name__ == "__main__":
    unittest.main()
