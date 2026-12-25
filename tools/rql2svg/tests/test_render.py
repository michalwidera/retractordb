"""Etap E4: rysowanie SVG, warianty --invert i --mono, wybor kroju (D7, D19-D23).

Testy na tekscie listingu biegna zawsze. Kompilacja przykladow wymaga `xretractor`
(`RQL2SVG_XRETRACTOR` albo `PATH`; ctest wskazuje program z buildu) i jest pomijana, gdy go nie ma.
Numery Dn, Fn, En, sekcji i regul notacji objasnia README.md narzedzia.

Wzorce `tests/golden/section04*.svg` to przyklad syntetyczny z sekcji 04, a `state08*.svg` przyklad
z sekcji 08 w wersji kompilowalnej z warstwa stanu (E5a, F11); oba syntetyczne, rysowane krojem
IBM Plex Mono podanym jawnie, wiec nie zaleza od fontow hosta. Po zamierzonej
zmianie rysunku wzorce odswieza `RQL2SVG_UPDATE_GOLDEN=1 python3 -I -m unittest discover -s tests`;
nowe wzorce przechodza przeglad czlowieka razem z diffem.
"""

from __future__ import annotations

import contextlib
import io
import os
import re
import sys
import unittest
import xml.etree.ElementTree as ET

HERE = os.path.dirname(os.path.abspath(__file__))
TOOL = os.path.dirname(HERE)
sys.path.insert(0, TOOL)
sys.path.insert(0, HERE)

import graph  # noqa: E402
import layout  # noqa: E402
import render  # noqa: E402
import state  # noqa: E402
from test_graph import SECTION_04, SECTION_04_RQL, make  # noqa: E402
from test_layout import CROSS, CROSS_RQL  # noqa: E402
from test_state import MULTI, MULTI_RQL, NOBUS, NOBUS_RQL, STATE08, STATE08_RQL  # noqa: E402

GOLDEN = os.path.join(HERE, "golden")
UPDATE = os.environ.get("RQL2SVG_UPDATE_GOLDEN") == "1"
NS = "{http://www.w3.org/2000/svg}"
MODES = [(False, False), (True, False), (False, True), (True, True)]  # (invert, mono)
INKS = {render.BLUE, render.INK, render.GREEN, render.RED, render.WHITE}
COLOR = re.compile(r"#[0-9A-Fa-f]{6}")
HAVE_DEJAVU = {"DejaVu Sans", "DejaVu Sans Mono"} <= render._families(render.run_command(["fc-list", ":", "family"]) or "")


def section_04() -> layout.Layout:
    return layout.layout(make(SECTION_04, SECTION_04_RQL))


def cross() -> layout.Layout:
    return layout.layout(make(CROSS, CROSS_RQL))


def draw(lay: layout.Layout, invert: bool = False, mono: bool = False) -> str:
    return render.render(lay, render.PLEX, invert, mono, "section04")


def parse(svg: str) -> ET.Element:
    return ET.fromstring(svg.encode("ascii"))


def elements(root: ET.Element, tag: str, cls: str | None = None) -> list[ET.Element]:
    return [e for e in root.iter(NS + tag) if cls is None or e.get("class") == cls]


def colors(root: ET.Element) -> set[str]:
    return {v for e in root.iter() for k in ("fill", "stroke") if (v := e.get(k)) and v != "none"}


def strokes(root: ET.Element, cls: str) -> set[str]:
    """Kolor obrysu elementow klasy `cls`, takze dziedziczony z grupy (tory)."""
    out = set()
    for parent in root.iter():
        for e in parent:
            if e.get("class") == cls:
                out.add(e.get("stroke") or parent.get("stroke"))
    return out


def text_of(root: ET.Element, cls: str) -> list[str]:
    return [e.text or "" for e in elements(root, "text", cls)]


class FakeRun:
    """Wywolania `fc-list` i `fc-match` bez fontow hosta; None znaczy: polecenia nie ma."""

    def __init__(self, fc_list: str | None = None, fc_match: str | None = None, spacing: str | None = None):
        self.answers = {"fc-list:": fc_list, "fc-match": fc_match, "fc-list:family": spacing}
        self.calls: list[list[str]] = []

    def __call__(self, cmd: list[str]) -> str | None:
        self.calls.append(cmd)
        if cmd[0] == "fc-match":
            return self.answers["fc-match"]
        return self.answers["fc-list:family" if cmd[1].startswith(":family=") else "fc-list:"]


class GoldenTest(unittest.TestCase):
    """Przyklad z sekcji 04 we wzorcach (przeglad czlowieka) i powtarzalnosc bajtowa (D2)."""

    def test_golden(self):
        for name, invert, mono in [("section04", False, False), ("section04_invert", True, False),
                                   ("section04_mono", False, True)]:
            with self.subTest(name=name):
                svg = draw(section_04(), invert, mono)
                path = os.path.join(GOLDEN, name + ".svg")
                if UPDATE:
                    os.makedirs(GOLDEN, exist_ok=True)
                    with open(path, "w", encoding="ascii", newline="\n") as fh:
                        fh.write(svg)
                with open(path, encoding="ascii", newline="") as fh:
                    self.assertEqual(svg, fh.read())

    def test_deterministic(self):
        for invert, mono in MODES:
            self.assertEqual(draw(section_04(), invert, mono), draw(section_04(), invert, mono))

    def test_ascii_and_no_host_details(self):
        svg = draw(section_04())
        self.assertTrue(svg.isascii())
        self.assertIn("&#916; = 1/2", svg)  # Delta jako odwolanie
        self.assertNotIn(TOOL, svg)


class XmlTest(unittest.TestCase):
    def test_examples_parse_in_all_modes(self):
        for name, lay in [("section04", section_04()), ("cross", cross())]:
            for invert, mono in MODES:
                with self.subTest(name=name, invert=invert, mono=mono):
                    root = parse(render.render(lay, render.PLEX, invert, mono, name))
                    self.assertEqual(root.tag, NS + "svg")
                    self.assertEqual(root.get("viewBox"), f"0 0 {lay.width} {lay.height}")

    def test_title_and_font_family_are_escaped(self):
        root = parse(render.render(section_04(), "DejaVu Sans Mono", title="a<b & \u0394"))
        self.assertEqual(root.find(NS + "title").text, "a<b & \u0394")
        group = root.find(NS + "g")
        self.assertEqual(group.get("font-family"), "'DejaVu Sans Mono', monospace")
        generic = parse(render.render(section_04(), render.Font(render.GENERIC, "default")))
        self.assertEqual(generic.find(NS + "g").get("font-family"), "monospace")


class PaletteTest(unittest.TestCase):
    """Rejestr 03b: cztery atramenty i biel, akcent tylko na punktach, bez przezroczystosci (D19)."""

    def test_four_inks_and_white(self):
        root = parse(draw(section_04()))
        self.assertEqual(colors(root), INKS)
        for e in root.iter(NS + "text"):
            self.assertEqual(e.get("fill"), render.INK)  # D19: bez szarosci

    def test_accents_only_on_points(self):
        root = parse(draw(section_04()))
        for e in root.iter():
            if render.BLUE in (e.get("fill"), e.get("stroke")):
                self.assertEqual((e.tag, e.get("class"), e.get("stroke")), (NS + "circle", "operator", render.BLUE))
            if render.GREEN in (e.get("fill"), e.get("stroke")):
                self.assertEqual((e.tag, e.get("fill")), (NS + "circle", render.GREEN))
                self.assertIn(e.get("class"), (graph.EPHEMERAL, graph.DOT))
            if render.RED in (e.get("fill"), e.get("stroke")):
                self.assertEqual((e.tag, e.get("class"), e.get("fill")), (NS + "polygon", "sink", render.RED))

    def test_no_transparency_or_gradients(self):
        for invert, mono in MODES:
            svg = draw(section_04(), invert, mono)
            for word in ("opacity", "rgba", "Gradient", "filter", "transparent", "oklch"):
                self.assertNotIn(word, svg)

    def test_paper_is_opaque(self):
        root = parse(draw(section_04()))
        paper = elements(root, "rect", "paper")
        self.assertEqual(len(paper), 1)
        self.assertEqual((paper[0].get("width"), paper[0].get("fill")), (str(section_04().width), render.WHITE))


class GeometryTest(unittest.TestCase):
    """Gabaryty ze spisu sekcji 09 i z rysunkow strony (F10)."""

    def setUp(self):
        self.lay = section_04()
        self.root = parse(draw(self.lay))

    def test_signs(self):
        circles = elements(self.root, "circle")
        self.assertEqual(len(circles), len([s for s in self.lay.graph.signs if s.kind != graph.SINK]))
        for c in circles:
            self.assertEqual((c.get("r"), c.get("stroke-width")), ("21", "10"))  # 52 px po zewnetrznej krawedzi
            self.assertEqual((int(c.get("cx")), int(c.get("cy"))), self.lay.centers[self.id_of(c)])
        sink = elements(self.root, "polygon", "sink")
        self.assertEqual(len(sink), 1)
        pts = [tuple(map(int, p.split(","))) for p in sink[0].get("points").split()]
        xs, ys = [p[0] for p in pts], [p[1] for p in pts]
        self.assertEqual((max(xs) - min(xs), max(ys) - min(ys)), (28, 28))
        self.assertEqual((max(xs), pts[1][1]), (self.lay.centers["s:F"][0] + 14, self.lay.centers["s:F"][1]))

    def id_of(self, circle: ET.Element) -> str:
        pos = (int(circle.get("cx")), int(circle.get("cy")))
        return next(s.id for s in self.lay.graph.signs if self.lay.centers[s.id] == pos and s.kind != graph.SINK)

    def test_tracks(self):
        group = elements(self.root, "g", "tracks")[0]
        self.assertEqual((group.get("stroke-width"), group.get("fill")), ("10", "none"))
        # Tor konczy sie przy podstawie grotu (x ujscia - 14).
        sink_x, sink_y = self.lay.centers["s:F"]
        self.assertIn(f"H{sink_x - 14}", " ".join(p.get("d") for p in elements(self.root, "path", "track")))
        self.assertNotIn(f"H{sink_x}", " ".join(p.get("d") for p in elements(self.root, "path", "track")
                                                 if p.get("d").endswith(f"{sink_y}")))

    def test_stamps_badges_bundles(self):
        stamps = elements(self.root, "rect", "stamp")
        self.assertEqual(len(stamps), 5)
        for r in stamps:
            self.assertEqual((r.get("height"), r.get("rx"), r.get("stroke-width")), ("40", "20", "4"))
            self.assertGreaterEqual(int(r.get("width")), 96)
        badges = elements(self.root, "rect", "badge")
        self.assertEqual([(b.get("width"), b.get("height"), b.get("rx"), b.get("stroke-width")) for b in badges],
                         [("96", "32", "4", "3")])
        stem = elements(self.root, "path", "stem")[0]
        x, y = self.lay.centers["o:F"]
        self.assertEqual((stem.get("d"), stem.get("stroke-width")), (f"M{x} {y + 26} V{y + 42}", "3"))
        self.assertEqual(text_of(self.root, "badge"), ["m = 2"])
        bundles = elements(self.root, "path", "bundle")
        self.assertEqual(len(bundles), 5)
        for b in bundles:
            x0, y0, x1, y1 = map(int, re.findall(r"-?\d+", b.get("d")))
            self.assertEqual((x1 - x0, y1 - y0, b.get("stroke-width")), (18, 36, "5"))  # w gabarycie 16x40
        self.assertEqual(text_of(self.root, "bundle"), ["1", "1", "1", "2", "3"])

    def test_runup_and_tail_d20(self):
        origin = elements(self.root, "path", "origin")
        tail = elements(self.root, "path", "tail")
        self.assertEqual(len(origin), 1)
        self.assertEqual(len(tail), 2)  # W = 2 za # i za + (D13)
        o = origin[0]
        self.assertEqual((o.get("stroke-width"), o.get("stroke-dasharray")), ("2", "2 4"))
        m = next(m for m in self.lay.marks if m.kind == "origin")
        y = m.y + m.h // 2
        self.assertEqual(o.get("d"), f"M{m.x} {y - 4} H{m.x + m.w} M{m.x} {y + 4} H{m.x + m.w}")
        for t in tail:
            self.assertEqual((t.get("stroke-width"), t.get("stroke-dasharray")), ("10", "4 4"))
        self.assertEqual(text_of(self.root, "origin"), ["O = +2"])
        self.assertEqual(text_of(self.root, "tail"), ["W = 2", "W = 2"])

    def test_track_has_gap_under_runup(self):
        m = next(m for m in self.lay.marks if m.kind == "origin")
        t = next(t for t in self.lay.tracks if t.id == m.owner)
        lines = render.track_lines(self.lay, t)
        self.assertEqual(len(lines), 2)
        self.assertEqual((lines[0][-1][0], lines[1][0][0]), (m.x, m.x + m.w))

    def test_contour_reaches_tail(self):
        """O tuz przed W: kontur siega do poczatku W, bez okruchu pelnego toru miedzy nimi."""
        lay = self.lay
        t = next(t for t in lay.tracks if any(m.kind == "origin" for m in lay.marks_of(t.id)))
        y = t.straight[2]
        x0 = next(m for m in lay.marks_of(t.id) if m.kind == "origin").x
        lay.marks.append(layout.Mark("tail", t.id, x0 + 64 + layout.DECO_GAP, y - 5, 64, 10, "W = 1", 16))
        cuts = render._cuts(lay, t)
        self.assertEqual(cuts, [(x0, x0 + 72, "origin"), (x0 + 72, x0 + 136, "tail")])

    def test_glyphs(self):
        self.assertEqual(text_of(self.root, "glyph"), ["#", "+", ">"])
        for e in elements(self.root, "text", "glyph"):
            self.assertEqual((e.get("font-size"), e.get("font-weight")), ("20", "600"))
        self.assertEqual([render.glyph_size(g) for g in ("#", "\u03a3", "\u2212", "min", "max", "avg")],
                         [20, 20, 20, 14, 14, 14])  # D21

    def test_layer_order(self):
        """Pierscien przeslania tor (02b): znaki po torach, napisy na koncu."""
        order = [e.get("class") for e in self.root.iter() if e.get("class") and e.tag != NS + "text"]
        last_track = max(i for i, c in enumerate(order) if c in ("track", "origin", "tail", "stamp", "bundle"))
        first_sign = min(i for i, c in enumerate(order) if c in (graph.EPHEMERAL, graph.OPERATOR, graph.BOUNDARY))
        first_text = min(i for i, e in enumerate(self.root.iter()) if e.tag == NS + "text")
        self.assertLess(last_track, first_sign)
        self.assertLess(max(i for i, e in enumerate(self.root.iter()) if e.tag != NS + "text"), first_text)

    def test_labels_weight(self):
        """D19: nazwy polgrubo, litery portow i etykiety O/W zwykla grubosca."""
        for e in elements(self.root, "text"):
            heavy = e.get("class") in ("glyph", "label", "stamp", "bundle")
            self.assertEqual(e.get("font-weight"), "600" if heavy else None, e.get("class"))
        self.assertEqual(text_of(self.root, "label"), ["B", "D", "A", "F"])
        self.assertEqual(text_of(self.root, "port"), ["a", "b", "a", "b"])


class InvertTest(unittest.TestCase):
    """02b: czern zamienia sie z biela, wypelnienia kolorem plamy, akcenty zostaja."""

    def test_invert(self):
        root = parse(draw(section_04(), invert=True))
        self.assertEqual(elements(root, "rect", "paper")[0].get("fill"), render.INK)
        self.assertEqual(strokes(root, "track"), {render.WHITE})
        op = elements(root, "circle", graph.OPERATOR)[0]
        self.assertEqual((op.get("fill"), op.get("stroke")), (render.INK, render.BLUE))
        eph = elements(root, "circle", graph.EPHEMERAL)[0]
        self.assertEqual((eph.get("fill"), eph.get("stroke")), (render.GREEN, render.WHITE))
        stamp = elements(root, "rect", "stamp")[0]
        self.assertEqual((stamp.get("fill"), stamp.get("stroke")), (render.INK, render.WHITE))
        self.assertEqual(elements(root, "polygon", "sink")[0].get("fill"), render.RED)
        self.assertEqual({e.get("fill") for e in root.iter(NS + "text")}, {render.WHITE})


def assert_no_loss(test: unittest.TestCase, lay: layout.Layout) -> None:
    """Regula 08: rysunek bez koloru nie traci informacji (w obu tlach)."""
    for invert in (False, True):
        color = render.render(lay, render.PLEX, invert, False)
        mono = render.render(lay, render.PLEX, invert, True)
        # Tylko kolor sie zmienia: po wymazaniu barw dokumenty sa identyczne.
        test.assertEqual(COLOR.sub("#", color), COLOR.sub("#", mono))
        root = parse(mono)
        test.assertEqual(colors(root), {render.INK, render.WHITE})
        # Kazdy rodzaj znaku ma inny podpis ksztaltu bez koloru.
        sigs: dict[str, set] = {}
        glyph_at = [(int(e.get("x")), int(e.get("y"))) for e in elements(root, "text", "glyph")]
        for e in root.iter():
            cls = e.get("class")
            if cls in (graph.EPHEMERAL, graph.DOT, graph.OPERATOR, graph.BOUNDARY, graph.SINK):
                solid = e.get("fill") == (e.get("stroke") or e.get("fill"))
                cx, cy = int(e.get("cx", -1)), int(e.get("cy", -1))
                has_glyph = any(x == cx and abs(y - cy) <= render.R // 2 for x, y in glyph_at)
                kind = "point" if cls in (graph.EPHEMERAL, graph.DOT) else cls  # 02b: jeden znak
                sigs.setdefault(kind, set()).add((e.tag, solid, has_glyph))
        for kind, s in sigs.items():
            test.assertEqual(len(s), 1, kind)
        test.assertEqual(len({next(iter(s)) for s in sigs.values()}), len(sigs))
        # Liczby i nazwy: kazdy napis rozkladu stoi w SVG.
        drawn = [e.text for e in root.iter(NS + "text")]
        for m in lay.marks:
            test.assertIn(m.text, drawn)
        for s in lay.graph.signs:
            if s.glyph:
                test.assertIn(s.glyph, drawn)


class MonoTest(unittest.TestCase):
    """Regula 08: rysunek bez koloru nie traci informacji."""

    def test_section_04(self):
        assert_no_loss(self, section_04())

    def test_cross(self):
        assert_no_loss(self, cross())

    def test_black_points_differ_from_rings(self):
        root = parse(draw(section_04(), mono=True))
        eph = elements(root, "circle", graph.EPHEMERAL)[0]
        bnd = elements(root, "circle", graph.BOUNDARY)[0]
        self.assertEqual(eph.get("fill"), eph.get("stroke"))  # pelne kolko w pierscieniu
        self.assertNotEqual(bnd.get("fill"), bnd.get("stroke"))


class FontTest(unittest.TestCase):
    """D7 i D23: wybor kroju bez zaleznosci od fontow hosta."""

    def test_plex_present(self):
        run = FakeRun(fc_list="DejaVu Sans\nIBM Plex Mono,IBM Plex Mono Text\n", fc_match="DejaVu Sans Mono")
        self.assertEqual(render.choose_font(None, run), render.Font(render.PLEX, "fc-list"))
        self.assertEqual([c[0] for c in run.calls], ["fc-list"])

    def test_plex_absent_uses_fc_match(self):
        run = FakeRun(fc_list="DejaVu Sans\nIBM Plex Sans\n", fc_match="DejaVu Sans Mono")
        self.assertEqual(render.choose_font(None, run), render.Font("DejaVu Sans Mono", "fc-match"))
        self.assertEqual(run.calls[1], ["fc-match", "-f", "%{family}", "monospace"])

    def test_no_fontconfig(self):
        font = render.choose_font(None, FakeRun())
        self.assertEqual(font, render.Font("monospace", "default"))
        self.assertEqual(font.css(), "monospace")

    def test_fc_list_without_fc_match(self):
        self.assertEqual(render.choose_font(None, FakeRun(fc_list="DejaVu Sans\n")),
                         render.Font("monospace", "default"))

    def test_requested_monospace(self):
        run = FakeRun(spacing="DejaVu Sans Mono:spacing=100\n")
        self.assertEqual(render.choose_font("DejaVu Sans Mono", run), render.Font("DejaVu Sans Mono", "--font"))
        self.assertEqual(run.calls, [["fc-list", ":family=DejaVu Sans Mono", "family", "spacing"]])

    def test_requested_proportional_warns(self):
        font = render.choose_font("DejaVu Sans", FakeRun(spacing="DejaVu Sans\nDejaVu Sans,DejaVu Sans Light\n"))
        self.assertEqual(font.family, "DejaVu Sans")
        self.assertIn("proportional", font.warning)

    def test_requested_unknown_warns(self):
        font = render.choose_font("No Such Mono", FakeRun(spacing=""))
        self.assertEqual(font.family, "No Such Mono")
        self.assertIn("not installed", font.warning)

    def test_requested_without_fontconfig(self):
        self.assertEqual(render.choose_font("Fira Mono", FakeRun()), render.Font("Fira Mono", "--font"))

    def test_requested_escaped_for_fontconfig(self):
        run = FakeRun(spacing="A-B:C:spacing=100\n")
        render.choose_font("A-B:C", run)
        self.assertEqual(run.calls[0][1], ":family=A\\-B\\:C")

    def test_requested_unsafe_refused(self):
        for bad in ("", "  ", "Evil'); x", 'a"b', "a<b"):
            with self.assertRaises(render.RenderError):
                render.choose_font(bad, FakeRun())

    @unittest.skipUnless(HAVE_DEJAVU, "fontconfig with DejaVu Sans and DejaVu Sans Mono required")
    def test_real_fontconfig(self):
        """Odpowiedzi prawdziwego `fc-list` (podrobka wyzej nie zastapi formatu wyjscia)."""
        self.assertIsNone(render.choose_font("DejaVu Sans Mono").warning)
        self.assertIn("proportional", render.choose_font("DejaVu Sans").warning)
        self.assertIn("not installed", render.choose_font("No Such Font For rql2svg").warning)

    def test_font_in_svg(self):
        root = parse(render.render(section_04(), render.choose_font(None, FakeRun(fc_match="DejaVu Sans Mono"))))
        self.assertEqual(root.find(NS + "g").get("font-family"), "'DejaVu Sans Mono', monospace")


# --- warstwa stanu (E5a) ----------------------------------------------------------------------


def state_08() -> state.State:
    return state.arrange(layout.layout(make(STATE08, STATE08_RQL)))


def write_or_compare(test: unittest.TestCase, name: str, svg: str) -> None:
    path = os.path.join(GOLDEN, name + ".svg")
    if UPDATE:
        os.makedirs(GOLDEN, exist_ok=True)
        with open(path, "w", encoding="ascii", newline="\n") as fh:
            fh.write(svg)
    with open(path, encoding="ascii", newline="") as fh:
        test.assertEqual(svg, fh.read())


def assert_state_no_loss(test: unittest.TestCase, st: state.State) -> None:
    """Regula 08 dla warstwy stanu: bez koloru nic nie ginie, grot pelny rozni sie od otwartego ksztaltem."""
    for invert in (False, True):
        color = render.render(st, render.PLEX, invert, False)
        mono = render.render(st, render.PLEX, invert, True)
        test.assertEqual(COLOR.sub("#", color), COLOR.sub("#", mono))
        root = parse(mono)
        test.assertEqual(colors(root), {render.INK, render.WHITE})
        drawn = [e.text for e in root.iter(NS + "text")]
        for i in st.items:
            test.assertIn(i.text, drawn)
        heads = {(e.tag, e.get("fill") != "none") for e in root.iter() if e.get("class") in ("open-head", "solid-head")}
        if st.lines_of("set") and [ln for ln in st.lines if ln.head == "solid"]:
            test.assertEqual(heads, {(NS + "polyline", False), (NS + "polygon", True)})


class StateGoldenTest(unittest.TestCase):
    """Przyklad z sekcji 08 (F11) z szyna jako osia (08b) we wzorcach do przegladu czlowieka."""

    def test_golden(self):
        for name, invert, mono in [("state08", False, False), ("state08_invert", True, False),
                                   ("state08_mono", False, True)]:
            with self.subTest(name=name):
                write_or_compare(self, name, render.render(state_08(), render.PLEX, invert, mono, "state08"))

    def test_deterministic(self):
        for invert, mono in MODES:
            self.assertEqual(render.render(state_08(), render.PLEX, invert, mono),
                             render.render(state_08(), render.PLEX, invert, mono))

    def test_plan_without_state_is_byte_identical(self):
        lay = section_04()
        for invert, mono in MODES:
            self.assertEqual(render.render(state.arrange(lay), render.PLEX, invert, mono, "section04"),
                             draw(lay, invert, mono))


class StateShapesTest(unittest.TestCase):
    """Wymiary z rysunkow 08 i 08b (F12, D29) i paleta (D19)."""

    @classmethod
    def setUpClass(cls):
        cls.st = state_08()
        cls.root = parse(render.render(cls.st, render.PLEX))

    def test_xml_ascii_and_palette(self):
        for invert, mono in MODES:
            svg = render.render(self.st, render.PLEX, invert, mono)
            self.assertTrue(svg.isascii())
            self.assertLessEqual(colors(parse(svg)), INKS)

    def test_diamonds(self):
        rombs = elements(self.root, "polygon", "romb")
        self.assertEqual(len(rombs), 3)
        for e in rombs:
            self.assertEqual((e.get("stroke-width"), e.get("fill"), e.get("stroke")), ("4", render.WHITE, render.INK))
            pts = [tuple(map(int, p.split(","))) for p in e.get("points").split()]
            xs, ys = [p[0] for p in pts], [p[1] for p in pts]
            self.assertEqual((max(xs) - min(xs), max(ys) - min(ys)), (52, 52))
        numbers = sorted(e.text for e in elements(self.root, "text", "number"))
        self.assertEqual(numbers, ["1", "2", "3"])
        for e in elements(self.root, "text", "number"):
            self.assertEqual((e.get("font-size"), e.get("font-weight")), ("20", "600"))

    def test_cell_bus_and_let_table(self):
        (cell,) = elements(self.root, "polygon", "cell")
        pts = [tuple(map(int, p.split(","))) for p in cell.get("points").split()]
        self.assertEqual(len(pts), 5)  # sciety naroznik
        self.assertEqual(max(p[1] for p in pts) - min(p[1] for p in pts), 32)
        self.assertEqual(cell.get("stroke-width"), "3")
        (bus,) = elements(self.root, "rect", "bus")
        self.assertEqual((bus.get("fill"), bus.get("stroke"), bus.get("stroke-dasharray")), ("none", render.INK, "6 6"))
        (lets,) = elements(self.root, "rect", "lets")
        self.assertEqual((lets.get("stroke-width"), lets.get("fill")), ("3", render.WHITE))
        self.assertEqual(sorted(text_of(self.root, "head")), ["LET", "VAR"])
        self.assertEqual(text_of(self.root, "letrow"), ["prog = 100"])
        self.assertEqual(text_of(self.root, "cell"), ["lim = 2"])

    def test_lines_and_heads(self):
        for cls in ("rail", "set", "external"):
            for e in elements(self.root, "path", cls):
                self.assertEqual((e.get("stroke-width"), e.get("stroke")), ("3", render.INK), cls)
        self.assertEqual(len(elements(self.root, "polyline", "open-head")), 2)
        (solid,) = elements(self.root, "polygon", "solid-head")
        self.assertEqual(solid.get("fill"), render.RED)
        pts = [tuple(map(int, p.split(","))) for p in solid.get("points").split()]
        self.assertEqual((max(p[0] for p in pts) - min(p[0] for p in pts), max(p[1] for p in pts) - min(p[1] for p in pts)),
                         (24, 24))
        self.assertEqual(text_of(self.root, "action"), ["DUMP \u22121 TO 1"])

    def test_layer_order(self):
        """Szyna pod torami, linie pod rombami i komorkami, znaki nad liniami (pierscien przeslania)."""
        order = [e.get("class") for e in self.root.iter() if e.get("class")]
        self.assertLess(order.index("bus"), order.index("track"))
        self.assertLess(max(i for i, c in enumerate(order) if c in ("rail", "set", "external")), order.index("romb"))
        self.assertLess(order.index("romb"), order.index(graph.BOUNDARY))

    def test_invert(self):
        root = parse(render.render(self.st, render.PLEX, invert=True))
        rb = elements(root, "polygon", "romb")[0]
        self.assertEqual((rb.get("fill"), rb.get("stroke")), (render.INK, render.WHITE))
        self.assertEqual(elements(root, "rect", "bus")[0].get("stroke"), render.WHITE)
        self.assertEqual(elements(root, "polygon", "solid-head")[0].get("fill"), render.RED)

    def test_mono_no_loss(self):
        for listing, rql in ((STATE08, STATE08_RQL), (MULTI, MULTI_RQL), (NOBUS, NOBUS_RQL)):
            assert_state_no_loss(self, state.arrange(layout.layout(make(listing, rql))))


def state_text_hits(st: state.State) -> list[tuple[str, str]]:
    """Napisy rysunku z warstwa stanu nie zachodza na siebie, na znaki, tory ani linie 3 px."""

    def hit(a, b):
        return a[0] < b[2] and b[0] < a[2] and a[1] < b[3] and b[1] < a[3]

    lay = st.layout
    boxes = [(t, t.box()) for t in render.texts(lay) + render.state_texts(st)]
    bad = [(t1.text, t2.text) for i, (t1, b1) in enumerate(boxes) for t2, b2 in boxes[i + 1:] if hit(b1, b2)]
    for sid, (cx, cy) in lay.centers.items():
        r = layout.ARROW // 2 if lay.graph.sign(sid).kind == graph.SINK else layout.RING
        bad += [(t.text, sid) for t, b in boxes
                if not (t.kind == "glyph" and t.owner == sid) and hit(b, (cx - r, cy - r, cx + r, cy + r))]
    free = [(t, b) for t, b in boxes if t.kind not in ("glyph", "stamp", "badge", "number", "cell")]
    for ln in st.lines:
        for p, q in zip(ln.points, ln.points[1:]):
            n = max(abs(q[0] - p[0]), abs(q[1] - p[1])) // 2 + 1
            for i in range(n + 1):
                x = p[0] + (q[0] - p[0]) * i / n
                y = p[1] + (q[1] - p[1]) * i / n
                bad += [(t.text, ln.owner) for t, b in free if hit(b, (x - 2, y - 2, x + 2, y + 2))]
    for tr in lay.tracks:
        for line in render.track_lines(lay, tr):
            for p, q in zip(line, line[1:]):
                n = max(abs(q[0] - p[0]), abs(q[1] - p[1])) // 2 + 1
                for i in range(n + 1):
                    x = p[0] + (q[0] - p[0]) * i / n
                    y = p[1] + (q[1] - p[1]) * i / n
                    bad += [(t.text, tr.id) for t, b in free if t.kind in render.STATE_TEXT_KINDS
                            and hit(b, (x - 5, y - 5, x + 5, y + 5))]
    return bad


class StateTextTest(unittest.TestCase):
    def test_examples(self):
        for listing, rql in ((STATE08, STATE08_RQL), (MULTI, MULTI_RQL), (NOBUS, NOBUS_RQL)):
            self.assertEqual(state_text_hits(state.arrange(layout.layout(make(listing, rql)))), [])


# --- karty (etap E5b; D30, D31, D33) ----------------------------------------------------------

CARD_EXAMPLES = ((STATE08, STATE08_RQL), (MULTI, MULTI_RQL), (NOBUS, NOBUS_RQL), (SECTION_04, SECTION_04_RQL))


def state_08_cards() -> state.State:
    return state.arrange(layout.layout(make(STATE08, STATE08_RQL)), cards=True)


class CardsGoldenTest(unittest.TestCase):
    """Przyklad z sekcji 08 (F11) z kartami we wzorcach do przegladu czlowieka."""

    def test_golden(self):
        for name, invert, mono in [("state08_cards", False, False), ("state08_cards_invert", True, False),
                                   ("state08_cards_mono", False, True)]:
            with self.subTest(name=name):
                write_or_compare(self, name, render.render(state_08_cards(), render.PLEX, invert, mono, "state08"))

    def test_deterministic(self):
        for invert, mono in MODES:
            self.assertEqual(render.render(state_08_cards(), render.PLEX, invert, mono),
                             render.render(state_08_cards(), render.PLEX, invert, mono))


class CardShapesTest(unittest.TestCase):
    """Wymiary kart z D33 i styl 08b (D31): biel, obrys 3 atramentem, zaokraglenie 4."""

    @classmethod
    def setUpClass(cls):
        cls.st = state_08_cards()
        cls.root = parse(render.render(cls.st, render.PLEX))

    def test_cards(self):
        cards = elements(self.root, "rect", "card") + elements(self.root, "rect", "rulecard")
        self.assertEqual(len(cards), 5)
        for e in cards:
            self.assertEqual((e.get("rx"), e.get("stroke-width"), e.get("fill"), e.get("stroke")),
                             ("4", "3", render.WHITE, render.INK))
        rules = elements(self.root, "path", "card-rule")
        self.assertEqual(len(rules), 2)  # naglowek tylko w kartach pol
        for e in rules:
            self.assertEqual(e.get("stroke-width"), "2")

    def test_chips(self):
        var = elements(self.root, "polygon", "varchip")
        let = elements(self.root, "rect", "letchip")
        self.assertEqual((len(var), len(let)), (3, 2))
        for e in var:
            pts = [tuple(map(int, p.split(","))) for p in e.get("points").split()]
            self.assertEqual(len(pts), 5)  # sciety naroznik, jak komorka VAR
            self.assertEqual(max(p[1] for p in pts) - min(p[1] for p in pts), state.CHIP_H)
            self.assertEqual(e.get("stroke-width"), "2")
        for e in let:
            self.assertEqual((e.get("height"), e.get("stroke-width")), (str(state.CHIP_H), "2"))
        self.assertEqual(sorted(text_of(self.root, "chip")), ["?lim", "?lim", "?lim", "?prog", "?prog"])

    def test_texts(self):
        for cls in ("cardname", "carddelta", "cardtext", "chip"):
            for e in elements(self.root, "text", cls):
                self.assertEqual(e.get("font-size"), "14", cls)
        for e in elements(self.root, "text", "cardname"):
            self.assertEqual(e.get("font-weight"), "600")
        self.assertEqual(sorted(text_of(self.root, "cardname")), ["str1", "tick_s"])
        self.assertEqual(sum(t.startswith("WHEN ") for t in text_of(self.root, "cardtext")), 3)

    def test_stems(self):
        stems = elements(self.root, "path", "cardstem")
        self.assertEqual(len(stems), 2)
        for e in stems:
            self.assertEqual((e.get("stroke-width"), e.get("stroke")), ("3", render.INK))

    def test_label_drawn_where_the_layout_put_it(self):
        """D35: podpis przeniesiony na lewo od trzonka rysuje sie tam, a nie nad pierscieniem."""
        (label,) = self.st.layout.marks_of("b:str1", "label")
        (e,) = [e for e in elements(self.root, "text", "label") if e.text == "str1"]
        self.assertEqual(int(e.get("x")), label.x + label.w // 2)
        self.assertLess(int(e.get("x")), self.st.layout.centers["b:str1"][0])

    def test_mono_no_loss_and_texts(self):
        for listing, rql in CARD_EXAMPLES:
            st = state.arrange(layout.layout(make(listing, rql)), cards=True)
            assert_state_no_loss(self, st)
            self.assertEqual(state_text_hits(st), [])
            mono = parse(render.render(st, render.PLEX, mono=True))
            shapes = {(e.tag, e.get("class")) for e in mono.iter() if e.get("class") in ("varchip", "letchip")}
            self.assertLessEqual(shapes, {(NS + "polygon", "varchip"), (NS + "rect", "letchip")})  # regula 10

    def test_invert(self):
        root = parse(render.render(self.st, render.PLEX, invert=True))
        for cls in ("card", "rulecard", "letchip"):
            e = elements(root, "rect", cls)[0]
            self.assertEqual((e.get("fill"), e.get("stroke")), (render.INK, render.WHITE), cls)


# --- plan z samego alfabetu (--alphabet, sekcja 02b) ------------------------------------------

# Przyklad syntetyczny wzorowany na "PLAN ZLOZONY Z SAMEGO ALFABETU" z sekcji 02b: #, rozgalezienie,
# &, drugi #, @(1,4) oraz osobny blok z operatorem roznicy `-`.
ALPHABET02B_RQL = """\
DECLARE a INTEGER STREAM core0, 1/2 TEXTFILE 'core0.txt'
DECLARE b INTEGER STREAM core1, 1 TEXTFILE 'core1.txt'
DECLARE c INTEGER STREAM core2, 1/2 TEXTFILE 'core2.txt'
DECLARE d INTEGER STREAM ext, 1 TEXTFILE 'ext.txt'
SELECT * STREAM str1 FROM (core0 # core1) & 1
SELECT * STREAM str2 FROM ((core0 # core1) # ext) @ (1, 4)
SELECT * STREAM str3 FROM core2 - 1
"""

ALPHABET02B = """\
core0(1/2)\tcore0.txt
\ta: INTEGER
core1(1/1)\tcore1.txt
\tb: INTEGER
STREAM_HASH_core0_core1(1/3)\ttail=2
\t:- PUSH_STREAM(core0)
\t:- PUSH_STREAM(core1)
\t:- STREAM_HASH
\ta: INTEGER
\t\tPUSH_ID(STREAM_HASH_core0_core1[0])
ext(1/1)\text.txt
\td: INTEGER
STREAM_HASH_STREAM_HASH_core0_core1_ext(1/4)\ttail=3
\t:- PUSH_STREAM(STREAM_HASH_core0_core1)
\t:- PUSH_STREAM(ext)
\t:- STREAM_HASH
\ta: INTEGER
\t\tPUSH_ID(STREAM_HASH_STREAM_HASH_core0_core1_ext[0])
str2(1/4)\ttail=3\torigin=3
\t:- PUSH_STREAM(STREAM_HASH_STREAM_HASH_core0_core1_ext)
\t:- STREAM_AGSE(1,4)
\tSTREAM_HASH_STREAM_HASH_core0_core1_ext_0: INTEGER
\t\tPUSH_ID(str2[0])
\tSTREAM_HASH_STREAM_HASH_core0_core1_ext_1: INTEGER
\t\tPUSH_ID(str2[1])
\tSTREAM_HASH_STREAM_HASH_core0_core1_ext_2: INTEGER
\t\tPUSH_ID(str2[2])
\tSTREAM_HASH_STREAM_HASH_core0_core1_ext_3: INTEGER
\t\tPUSH_ID(str2[3])
core2(1/2)\tcore2.txt
\tc: INTEGER
str1(1/2)\ttail=2
\t:- PUSH_STREAM(STREAM_HASH_core0_core1)
\t:- PUSH_VAL(1/1)
\t:- STREAM_DEHASH_DIV
\ta: INTEGER
\t\tPUSH_ID(str1[0])
str3(1/1)
\t:- PUSH_STREAM(core2)
\t:- STREAM_SUBTRACT(1/1)
\tc: INTEGER
\t\tPUSH_ID(str3[0])
"""


class AlphabetRenderTest(unittest.TestCase):
    """Rysowanie trybu `--alphabet` (sekcja 02b): okragle konce torow, groty 45 stopni z `out`,
    kompaktowe plakietki, brak O/W, liter a/b i warstwy stanu."""

    def test_golden(self):
        sec04 = layout.layout(make(SECTION_04, SECTION_04_RQL), alphabet=True)
        for name, invert, mono in [("section04_alphabet", False, False),
                                   ("section04_alphabet_invert", True, False),
                                   ("section04_alphabet_mono", False, True)]:
            with self.subTest(name=name):
                write_or_compare(self, name, render.render(sec04, render.PLEX, invert, mono, "section04"))
        a02b = layout.layout(make(ALPHABET02B, ALPHABET02B_RQL), alphabet=True)
        self.assertEqual(graph.check(a02b.graph) + layout.check(a02b), [])
        assert_no_loss(self, a02b)
        with self.subTest(name="alphabet02b"):
            write_or_compare(self, "alphabet02b", render.render(a02b, render.PLEX, False, False, "alphabet02b"))

    def test_section_04_alphabet_modes_and_shapes(self):
        lay = layout.layout(make(SECTION_04, SECTION_04_RQL), alphabet=True)
        for invert, mono in MODES:
            with self.subTest(invert=invert, mono=mono):
                svg = render.render(lay, render.PLEX, invert, mono, "section04_alphabet")
                self.assertTrue(svg.isascii())
                root = parse(svg)
                self.assertLessEqual(colors(root), INKS)
                self.assertEqual(elements(root, "g", "tracks")[0].get("stroke-linecap"), "round")
        assert_no_loss(self, lay)
        root = parse(render.render(lay, render.PLEX, False, False, "section04_alphabet"))
        for absent in ("origin", "tail", "port", "bus", "romb", "cell", "lets", "card"):
            self.assertEqual(elements(root, "path", absent) + elements(root, "rect", absent)
                             + elements(root, "polygon", absent) + elements(root, "text", absent), [], absent)
        self.assertEqual(text_of(root, "badge"), ["m=2"])
        self.assertEqual(text_of(root, "out"), ["out"])
        self.assertEqual(text_of(root, "stamp"), ["\u0394 = 1/3"])
        self.assertEqual(text_of(root, "bundle"), ["2", "3"])
        # Grot 45 stopni NE: czubek (cx+10, cy-10), tor skrocony do (cx-10, cy+10).
        cx, cy = lay.centers["s:F"]
        (sink,) = elements(root, "polygon", "sink")
        self.assertEqual(sink.get("points"), f"{cx + 10},{cy - 10} {cx - 20},{cy} {cx},{cy + 20}")
        self.assertIn(f"L{cx - 10} {cy + 10}", " ".join(p.get("d") for p in elements(root, "path", "track")))

    def test_se_and_e_sink_orientations(self):
        for direction, want_pts in (("SE", lambda x, y: f"{x + 10},{y + 10} {x},{y - 20} {x - 20},{y}"),
                                    ("E", lambda x, y: f"{x - 14},{y - 14} {x + 14},{y} {x - 14},{y + 14}")):
            with self.subTest(direction=direction):
                lay = layout.layout(make(SECTION_04, SECTION_04_RQL), alphabet=True)
                cx, cy = lay.centers["s:F"]
                lay.sink_dirs["s:F"] = direction
                root = parse(render.render(lay, render.PLEX))
                (sink,) = elements(root, "polygon", "sink")
                self.assertEqual(sink.get("points"), want_pts(cx, cy))

    def test_command_refuses_alphabet_with_cards(self):
        err = io.StringIO()
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(err):
            code = render.main(["dummy.rql", "--alphabet", "--cards"], FakeRun())
        self.assertEqual(code, 2)
        self.assertIn("--alphabet cannot be combined with --cards", err.getvalue())


if __name__ == "__main__":
    unittest.main()
