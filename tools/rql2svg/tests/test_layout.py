"""Etap E3: rozklad i trasowanie, kontrole geometryczne regul 02, 03, 05 i 07.

Testy na tekscie listingu biegna zawsze. Kompilacja przykladow wymaga `xretractor`
(`RQL2SVG_XRETRACTOR` albo `PATH`; ctest wskazuje program z buildu) i jest pomijana, gdy go nie ma.
Listing przykladu ze skrzyzowaniem to wyjscie `xretractor -c` (silnik 8f99da95).

Numery Dn, Fn, En, sekcji i regul notacji objasnia README.md narzedzia.
"""

from __future__ import annotations

import copy
import os
import sys
import tempfile
import unittest
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
TOOL = os.path.dirname(HERE)
sys.path.insert(0, TOOL)
sys.path.insert(0, HERE)

import graph  # noqa: E402
import layout  # noqa: E402
from test_graph import SECTION_04, SECTION_04_RQL, compiled, make  # noqa: E402
from test_plan import HAVE_XRETRACTOR  # noqa: E402

# Skrzyzowanie wymuszone topologia (F9): kropki V i C zasilaja dwa wezly `+`, V porty a, C porty b. Tory a
# obu wezlow i ich zbieg w F tworza cykl, w ktorym port b jednego wezla lezy wewnatrz, a drugiego
# na zewnatrz, wiec przy wlotach a gora i b dolem jedno skrzyzowanie jest nieuniknione.
CROSS_RQL = """\
DECLARE v INTEGER STREAM V, 1 TEXTFILE 'v.txt'
DECLARE c INTEGER STREAM C, 1 TEXTFILE 'c.txt'
SELECT * STREAM P FROM V+C
SELECT * STREAM Q FROM V+(C>1)
SELECT * STREAM F FROM P+Q
"""
CROSS = """\
C(1/1)\tc.txt
\tc: INTEGER
V(1/1)\tv.txt
\tv: INTEGER
P(1/1)
\t:- PUSH_STREAM(V)
\t:- PUSH_STREAM(C)
\t:- STREAM_ADD
\tV_0: INTEGER
\t\tPUSH_ID(P[0])
\tC_1: INTEGER
\t\tPUSH_ID(P[1])
STREAM_TIMEMOVE_1_C(1/1)\torigin=1
\t:- PUSH_STREAM(C)
\t:- STREAM_TIMEMOVE(1)
\tc: INTEGER
\t\tPUSH_ID(STREAM_TIMEMOVE_1_C[0])
Q(1/1)\torigin=1
\t:- PUSH_STREAM(V)
\t:- PUSH_STREAM(STREAM_TIMEMOVE_1_C)
\t:- STREAM_ADD
\tV_0: INTEGER
\t\tPUSH_ID(Q[0])
\tSTREAM_TIMEMOVE_1_C_1: INTEGER
\t\tPUSH_ID(Q[1])
F(1/1)\torigin=1
\t:- PUSH_STREAM(P)
\t:- PUSH_STREAM(Q)
\t:- STREAM_ADD
\tP_0: INTEGER
\t\tPUSH_ID(F[0])
\tP_1: INTEGER
\t\tPUSH_ID(F[1])
\tQ_2: INTEGER
\t\tPUSH_ID(F[2])
\tQ_3: INTEGER
\t\tPUSH_ID(F[3])
"""

# Oba wejscia obu wezlow `+` z jednej kropki A: tory rozchodza sie wachlarzem (P.a, P.b, Q.a, Q.b
# od gory), wiec skrzyzowanie nie jest wymuszone (warunek a != b w forced_crossings).
FAN_RQL = """\
DECLARE a INTEGER STREAM A, 1 TEXTFILE 'a.txt'
SELECT * STREAM P FROM A+A
SELECT * STREAM Q FROM A+(A>1)
SELECT * STREAM F FROM P+Q
"""
FAN = """\
A(1/1)\ta.txt
\ta: INTEGER
P(1/1)
\t:- PUSH_STREAM(A)
\t:- PUSH_STREAM(A)
\t:- STREAM_ADD
\tA_0: INTEGER
\t\tPUSH_ID(P[0])
\tA_1: INTEGER
\t\tPUSH_ID(P[1])
STREAM_TIMEMOVE_1_A(1/1)\torigin=1
\t:- PUSH_STREAM(A)
\t:- STREAM_TIMEMOVE(1)
\ta: INTEGER
\t\tPUSH_ID(STREAM_TIMEMOVE_1_A[0])
Q(1/1)\torigin=1
\t:- PUSH_STREAM(A)
\t:- PUSH_STREAM(STREAM_TIMEMOVE_1_A)
\t:- STREAM_ADD
\tA_0: INTEGER
\t\tPUSH_ID(Q[0])
\tSTREAM_TIMEMOVE_1_A_1: INTEGER
\t\tPUSH_ID(Q[1])
F(1/1)\torigin=1
\t:- PUSH_STREAM(P)
\t:- PUSH_STREAM(Q)
\t:- STREAM_ADD
\tP_0: INTEGER
\t\tPUSH_ID(F[0])
\tP_1: INTEGER
\t\tPUSH_ID(F[1])
\tQ_2: INTEGER
\t\tPUSH_ID(F[2])
\tQ_3: INTEGER
\t\tPUSH_ID(F[3])
"""

# Krotka galaz: G czyta B i nie ma konsumenta, wiec jego ujscie ma krotsza droge niz ujscie F (D14).
SHORT_RQL = SECTION_04_RQL + "SELECT B[0] STREAM G FROM B\n"
SHORT = SECTION_04 + """\
G(1/2)
\t:- PUSH_STREAM(B)
\tG_0: INTEGER
\t\tPUSH_ID(G[0])
"""

# Rodzina X[3] z jednego zrodla. Kompilator wypisuje tu czlonkow od $0, ale w wiekszych planach
# bywa od konca, wiec listing ponizej ma kolejnosc odwrotna (bloki przestawione recznie).
FAMILY_RQL = """\
DECLARE a1 INTEGER, a2 INTEGER, a3 INTEGER STREAM A, 1 TEXTFILE 'a.txt'
SELECT A[$] STREAM X[3] FROM A
"""
FAMILY_REVERSED = """\
A(1/1)\ta.txt
\ta1: INTEGER
\ta2: INTEGER
\ta3: INTEGER
X$2(1/1)
\t:- PUSH_STREAM(A)
\tX$2_0: INTEGER
\t\tPUSH_ID(X$2[2])
X$1(1/1)
\t:- PUSH_STREAM(A)
\tX$1_0: INTEGER
\t\tPUSH_ID(X$1[1])
X$0(1/1)
\t:- PUSH_STREAM(A)
\tX$0_0: INTEGER
\t\tPUSH_ID(X$0[0])
"""

HASH, ADD = "o:STREAM_HASH_B_D", "o:STREAM_ADD_STREAM_HASH_B_D_A"


def section_04() -> layout.Layout:
    return layout.layout(make(SECTION_04, SECTION_04_RQL))


def rules(found: list[graph.Finding]) -> set[str]:
    return {f.rule for f in found}


def assert_invariants(test: unittest.TestCase, lay: layout.Layout) -> None:
    """Siatka 8 px, skos 45 stopni (rzut wielokrotnoscia 8, D17), pion tylko we wlocie a/b i w
    wyjsciu N/S z kropki, elementy toru w prostej czesci odcinka."""
    for sid, (x, y) in lay.centers.items():
        test.assertEqual((x % 8, y % 8), (0, 0), sid)
    for t in lay.tracks:
        for i, (p, q) in enumerate(zip(t.points, t.points[1:])):
            test.assertTrue(all(v % 8 == 0 for v in p + q), t.id)
            dx, dy = q[0] - p[0], q[1] - p[1]
            test.assertTrue(dx == 0 or dy == 0 or abs(dx) == abs(dy), (t.id, p, q))
            if dx == 0 and dy != 0:
                at_port = i == len(t.points) - 2 and t.port in ("a", "b")
                at_exit = i == 0 and t.exit in ("N", "S")
                test.assertTrue(at_port or at_exit or t.src is None, (t.id, p, q))
        for m in lay.marks_of(t.id):
            x0, x1, y = t.straight
            test.assertTrue(x0 <= m.x and m.x + m.w <= x1 and m.y < y < m.y + m.h, (t.id, m))


class Section04Test(unittest.TestCase):
    """Ten sam plan co na rysunku sekcji 04: kolumny, porty i kolejnosc znakow (topologia, F5)."""

    def setUp(self):
        self.lay = section_04()

    def test_columns(self):
        self.assertEqual(self.lay.columns, {
            "e:B": 0, "e:D": 0, "e:A": 0, HASH: 1, ADD: 2, "o:F": 3, "b:F": 4, "s:F": 5,
        })
        xs = self.lay.xs
        self.assertEqual(len(xs), 6)
        self.assertEqual(xs, sorted(set(xs)))

    def test_order(self):
        c = {k: v[1] for k, v in self.lay.centers.items()}
        self.assertLess(c["e:B"], c["e:D"])
        self.assertLess(c["e:D"], c["e:A"])
        self.assertTrue(c["e:B"] < c[HASH] < c["e:D"])
        self.assertTrue(c[HASH] < c[ADD] < c["e:A"])
        self.assertEqual({c[ADD], c["o:F"], c["b:F"], c["s:F"]}, {c[ADD]})

    def test_ports(self):
        lay = self.lay

        def entry(src, dst):
            (px, py), (x, y) = lay.track(src, dst).points[-2:]
            return ("above" if py < y else "below") if px == x else ("left" if py == y and px < x else "?")

        self.assertEqual(entry("e:B", HASH), "above")
        self.assertEqual(entry("e:D", HASH), "below")
        self.assertEqual(entry(HASH, ADD), "above")
        self.assertEqual(entry("e:A", ADD), "below")
        for src, dst in ((ADD, "o:F"), ("o:F", "b:F"), ("b:F", "s:F")):
            self.assertEqual(entry(src, dst), "left")

    def test_track_marks(self):
        lay = self.lay

        def marks(src, dst):
            return [(m.kind, m.text) for m in lay.marks_of(lay.track(src, dst).id)]

        delta = graph.DELTA
        self.assertEqual(marks("e:B", HASH), [("stamp", f"{delta} = 1/2"), ("bundle", "1")])
        self.assertEqual(marks("e:D", HASH), [("stamp", f"{delta} = 1"), ("bundle", "1")])
        # D13: ogon W = 2 za `#` i za `+` (F4), dalej stempel i ukosnik.
        self.assertEqual(marks(HASH, ADD), [("tail", "W = 2"), ("stamp", f"{delta} = 1/3"), ("bundle", "1")])
        self.assertEqual(marks("e:A", ADD), [("stamp", f"{delta} = 1"), ("bundle", "2")])
        self.assertEqual(marks(ADD, "o:F"), [("tail", "W = 2"), ("stamp", f"{delta} = 1/3"), ("bundle", "3")])
        # Za `>` rozbieg O = 2 i etykieta W = 0: ogon spada z 2 do zera (D49), dalej dziedziczenie.
        self.assertEqual(marks("o:F", "b:F"), [("origin", "O = +2"), ("tail0", "W = 0")])
        self.assertEqual(marks("b:F", "s:F"), [])

    def test_sign_marks(self):
        lay = self.lay
        (badge,) = lay.marks_of("o:F", "badge")
        x, y = lay.centers["o:F"]
        self.assertEqual((badge.text, badge.x + badge.w // 2, badge.y, badge.w, badge.h),
                         ("m = 2", x, y + layout.RING + layout.STEM, 96, 32))
        self.assertEqual([m.text for m in lay.marks_of(HASH, "port")], ["a", "b"])
        self.assertEqual([m.text for m in lay.marks_of("e:B", "label")], ["B"])
        (f,) = lay.marks_of("b:F", "label")
        self.assertGreater(f.y, lay.centers["b:F"][1])  # podpis strumienia nazwanego pod pierscieniem

    def test_no_findings_and_invariants(self):
        self.assertEqual(layout.check(self.lay), [])
        assert_invariants(self, self.lay)

    def test_stamp_sizes_follow_section_09(self):
        stamps = [m for m in self.lay.marks if m.kind == "stamp"]
        self.assertEqual({(m.w, m.h) for m in stamps}, {(96, 40)})

    def test_deterministic(self):
        self.assertEqual(layout.describe(self.lay), layout.describe(section_04()))

    @unittest.skipUnless(HAVE_XRETRACTOR, "xretractor not installed")
    def test_compiled_example(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "q.rql")
            with open(path, "w", encoding="utf-8") as fh:
                fh.write(SECTION_04_RQL)
            self.assertEqual(layout.describe(layout.load(path)), layout.describe(self.lay))


class RunupTest(unittest.TestCase):
    def test_runup_rule(self):
        g = make(SECTION_04, SECTION_04_RQL)
        by = {(s.src, s.dst): s for s in g.segments}
        self.assertIsNone(layout.runup(g, by[("e:B", HASH)]))  # korzen z (0, 0)
        self.assertEqual(layout.runup(g, by[(HASH, ADD)]), (0, 2))  # dwa wejscia: zawsze, gdy niezerowy
        self.assertEqual(layout.runup(g, by[(ADD, "o:F")]), (0, 2))
        self.assertEqual(layout.runup(g, by[("o:F", "b:F")]), (2, 0))  # zmiana przy jedynym wejsciu
        self.assertIsNone(layout.runup(g, by[("b:F", "s:F")]))  # dziedziczenie

    def test_bundle_on_both_inputs_of_hash(self):
        g = make(SECTION_04, SECTION_04_RQL)
        for seg in g.segments:
            if seg.dst == HASH:
                seg.bundle = False
        self.assertTrue(all(layout.shows_bundle(g, s) for s in g.segments if s.dst == HASH))

    def test_reset_to_zero_origin_emits_no_zero_width_mark(self):
        rql = "DECLARE a INTEGER STREAM A, 1 TEXTFILE 'a.txt'\nSELECT * STREAM B FROM A>2\nSELECT * STREAM C FROM B\n"
        lst = (
            "A(1/1)\ta.txt\n\ta: INTEGER\n"
            "B(1/1)\torigin=2\n\t:- PUSH_STREAM(A)\n\t:- STREAM_TIMEMOVE(2)\n\ta: INTEGER\n\t\tPUSH_ID(B[0])\n"
            "C(1/1)\n\t:- PUSH_STREAM(B)\n\ta: INTEGER\n\t\tPUSH_ID(C[0])\n"
        )
        lay = layout.layout(make(lst, rql))
        self.assertEqual([(m.kind, m.w, m.text) for m in lay.marks if m.kind == "origin"], [("origin", 64, "O = +2")])
        # D49: spadek O do zera przy jedynym wejsciu to zwykly tor z etykieta, nie przerwa w torze.
        self.assertEqual([(m.kind, m.w, m.text) for m in lay.marks if m.kind == "origin0"], [("origin0", 64, "O = 0")])

    def test_zero_marks_only_where_value_drops(self):
        """D49: `O = 0` i `W = 0` tylko przy spadku do zera za znakiem z jednym wejsciem."""
        g = make(SECTION_04, SECTION_04_RQL)
        kinds = {(s.src, s.dst): [d.kind for d in layout.decorations(g, s)] for s in g.segments}
        self.assertEqual(kinds[("o:F", "b:F")], ["origin", "tail0"])  # W: 2 -> 0 za `>`
        self.assertEqual(kinds[("b:F", "s:F")], [])  # dziedziczenie, bez etykiety zera
        self.assertNotIn("tail0", kinds[(HASH, ADD)])  # dwa wejscia: dziedziczenie nieokreslone (D13)
        self.assertEqual(layout.runup_input(g, g.segments[0]), None)  # korzen bez wejscia

    def test_dot_diagonal_exit_to_hash_clears_dot_ring(self):
        rql = (
            "DECLARE a INTEGER STREAM A, 1 TEXTFILE 'a.txt'\n"
            "SELECT * STREAM H FROM A#A\n"
            "SELECT * STREAM P FROM A\n"
        )
        lst = (
            "A(1/1)\ta.txt\n\ta: INTEGER\n"
            "H(1/2)\ttail=1\n\t:- PUSH_STREAM(A)\n\t:- PUSH_STREAM(A)\n\t:- STREAM_HASH\n\ta: INTEGER\n\t\tPUSH_ID(H[0])\n"
            "P(1/1)\n\t:- PUSH_STREAM(A)\n\ta: INTEGER\n\t\tPUSH_ID(P[0])\n"
        )
        lay = layout.layout(make(lst, rql))
        dot_x, _ = lay.centers["d:A"]
        for t in lay.tracks:
            if t.src == "d:A":
                for m in lay.marks_of(t.id):
                    self.assertGreaterEqual(m.x, dot_x + layout.START)
        self.assertEqual(layout.check(lay), [])


class TieBreakTest(unittest.TestCase):
    """D14: ujscia w ostatniej kolumnie, czlonkowie rodziny od gory wedlug rosnacego k."""

    def test_outlet_of_a_short_branch_is_in_the_last_column(self):
        lay = layout.layout(make(SHORT, SHORT_RQL))
        last = len(lay.xs) - 1
        self.assertEqual((lay.columns["s:G"], lay.columns["s:F"]), (last, last))
        self.assertEqual(lay.columns["b:G"], 2)  # e:B, kropka, G
        (p, q) = lay.track("b:G", "s:G").points
        self.assertEqual((p[1], q[0]), (q[1], lay.xs[-1]))  # prosto w prawo do ostatniej kolumny
        self.assertEqual(layout.check(lay), [])
        assert_invariants(self, lay)

    def test_family_members_top_down_against_the_listing(self):
        lay = layout.layout(make(FAMILY_REVERSED, FAMILY_RQL))
        ys = [lay.centers[f"b:X${k}"][1] for k in range(3)]
        self.assertEqual(ys, sorted(set(ys)))
        self.assertEqual(layout.check(lay), [])

    @unittest.skipUnless(HAVE_XRETRACTOR, "xretractor not installed")
    def test_listings_are_the_compiler_output(self):
        from test_graph import plan
        self.assertEqual(compiled(SHORT_RQL), plan.parse(SHORT))
        self.assertEqual(sorted(s.name for s in compiled(FAMILY_RQL).streams),
                         sorted(s.name for s in plan.parse(FAMILY_REVERSED).streams))


class CrossingTest(unittest.TestCase):
    """D18: czyste skrzyzowanie wymuszone topologia (F9) jest dozwolone do dolnej granicy."""

    def setUp(self):
        self.lay = layout.layout(make(CROSS, CROSS_RQL))

    def test_forced_crossing_within_the_bound(self):
        lay = self.lay
        self.assertEqual(layout.forced_crossings(lay.graph), 1)
        self.assertEqual([(c.a, c.b, c.clean) for c in layout.crossings(lay)],
                         [("d:C>o:P:b", "d:V>o:Q:a", True)])
        self.assertEqual(layout.check(lay), [])
        assert_invariants(self, lay)

    def test_fan_from_one_dot_is_not_forced(self):
        lay = layout.layout(make(FAN, FAN_RQL))
        self.assertEqual(layout.forced_crossings(lay.graph), 0)
        self.assertEqual(layout.contacts(lay), [])
        self.assertEqual(layout.check(lay), [])
        assert_invariants(self, lay)

    def test_no_forced_crossing_without_the_pattern(self):
        self.assertEqual(layout.forced_crossings(make(SECTION_04, SECTION_04_RQL)), 0)
        self.assertEqual(layout.crossings(section_04()), [])

    def test_crossing_over_the_bound_warns(self):
        with mock.patch.object(layout, "forced_crossings", return_value=0):
            found = layout.check(self.lay)
        self.assertEqual(rules(found), {"02"})
        self.assertIn("1 clean crossings exceed the forced minimum 0", found[0].message)

    def test_crossing_next_to_a_mark_warns(self):
        (c,) = layout.crossings(self.lay)
        self.lay.marks.append(layout.Mark("label", "e:V", c.x - 8, c.y - 8, 16, 16))
        found = layout.check(self.lay)
        self.assertEqual(rules(found), {"02"}, [str(f) for f in found])
        self.assertIn("next to a sign or mark", found[0].message)

    @unittest.skipUnless(HAVE_XRETRACTOR, "xretractor not installed")
    def test_listing_is_the_compiler_output(self):
        from test_graph import plan
        self.assertEqual(compiled(CROSS_RQL), plan.parse(CROSS))
        self.assertEqual(compiled(FAN_RQL), plan.parse(FAN))


class BrokenLayoutTest(unittest.TestCase):
    """Celowo zepsuty rozklad daje ostrzezenie wlasnej reguly (i tylko jej)."""

    def setUp(self):
        self.lay = section_04()

    def assertWarns(self, rule: str, text: str):
        found = layout.check(self.lay)
        self.assertEqual(rules(found), {rule}, [str(f) for f in found])
        self.assertTrue(any(text in str(f) for f in found), [str(f) for f in found])

    def test_02_tracks_run_together(self):
        twin = copy.deepcopy(self.lay.track("e:B", HASH))
        twin.id = "twin"
        self.lay.tracks.append(twin)
        self.assertWarns("02", "track e:B>o:STREAM_HASH_B_D:a runs into track twin")

    def test_02_track_through_a_foreign_sign(self):
        # Efemeryda A na torze # -> + (A nie jest jego koncem); przesuniecie zglasza tez regula 07.
        (x0, y), (x1, _) = self.lay.track(HASH, ADD).points[:2]
        self.lay.centers["e:A"] = ((x0 + x1) // 2 // 8 * 8, y)
        found = layout.check(self.lay)
        self.assertEqual(rules(found), {"02", "07"}, [str(f) for f in found])
        self.assertTrue(any(f.rule == "02" and "passes through e:A" in f.message for f in found),
                        [str(f) for f in found])

    def test_03_port_a_not_vertical(self):
        t = self.lay.track("e:B", HASH)
        x, y = self.lay.centers[HASH]
        t.points = [t.points[0], (x - 40, t.points[0][1]), (x, y - 8), (x, y)]
        self.assertWarns("03", "port a of # is not entered vertically from above")

    def test_03_unary_not_horizontal(self):
        t = self.lay.track(ADD, "o:F")
        x, y = self.lay.centers["o:F"]
        t.points = [t.points[0], (x - 48, y), (x - 24, y - 24), (x, y)]
        self.assertWarns("03", "o:F is not entered horizontally from the left")

    def test_03_badge_off_the_stem(self):
        (badge,) = self.lay.marks_of("o:F", "badge")
        self.lay.marks[self.lay.marks.index(badge)] = layout.Mark(**{**badge.__dict__, "x": badge.x + 8})
        self.assertWarns("03", "badge is not on the stem under the ring")

    def test_05_stamp_on_a_slanted_part(self):
        t = self.lay.track("e:A", ADD)
        (stamp,) = self.lay.marks_of(t.id, "stamp")
        # Koniec poziomej czesci toru A (przed skosem do portu b), stempel wchodzi na skos.
        self.lay.marks[self.lay.marks.index(stamp)] = layout.Mark(**{**stamp.__dict__, "x": t.points[1][0] - 48})
        self.assertWarns("05", "tempo stamp of track e:A>o:STREAM_ADD_STREAM_HASH_B_D_A:b is not on a straight part")

    def test_07_track_turns_left(self):
        t = self.lay.track("e:B", HASH)
        (x0, y0), (x1, _) = t.points[0], t.points[1]
        t.points[1:1] = [(x1 - 40, y0), (x1 - 56, y0)]
        self.assertWarns("07", "track e:B>o:STREAM_HASH_B_D:a turns left")

    def test_07_root_not_in_first_column(self):
        x, y = self.lay.centers["e:D"]
        self.lay.centers["e:D"] = (x + 8, y)
        self.lay.track("e:D", HASH).points[0] = (x + 8, y)
        self.assertWarns("07", "root is not in the first column")

    def test_07_outlet_not_in_last_column(self):
        self.lay.xs[-1] += 8
        self.assertWarns("07", "outlet is not in the last column")

    def test_corridor_blocked(self):
        x, y = self.lay.centers["b:F"]
        self.assertEqual(layout.corridor(self.lay, "b:F"), (True, True))
        self.lay.marks.append(layout.Mark("label", "e:A", x - 4, y - 120, 8, 8))
        self.assertEqual(layout.corridor(self.lay, "b:F"), (False, True))

    def test_03_alphabet_sink_not_at_45_degrees(self):
        lay = layout.layout(make(SECTION_04, SECTION_04_RQL), alphabet=True)
        t = lay.track("b:F", "s:F")
        x, y = lay.centers["s:F"]
        t.points[-2] = (x - 40, y)
        found = layout.check(lay)
        self.assertEqual(rules(found), {"03"}, [str(f) for f in found])
        self.assertIn("45 degrees", found[0].message)


class AlphabetLayoutTest(unittest.TestCase):
    """Tryb `--alphabet` (sekcja 02b): kompaktowy plan bez O/W, liter a/b i powtarzania stempli/ukosnikow."""

    def test_section_04_alphabet(self):
        full = section_04()
        lay = layout.layout(make(SECTION_04, SECTION_04_RQL), alphabet=True)
        self.assertTrue(lay.alphabet)
        self.assertEqual(layout.check(lay), [])
        assert_invariants(self, lay)
        self.assertIsNone(layout._foreign_hit(lay))
        self.assertLess(lay.width, full.width)
        # Brak O, W i liter portow a/b.
        self.assertEqual([m for m in lay.marks if m.kind in ("origin", "tail", "port")], [])
        # Jeden niepowtarzajacy sie stempel po # i ukosniki tylko tam, gdzie wnosza informacje (A: 2, +: 3).
        self.assertEqual([m.text for m in lay.marks if m.kind == "stamp"], [f"{graph.DELTA} = 1/3"])
        self.assertEqual([m.text for m in lay.marks if m.kind == "bundle"], ["2", "3"])
        self.assertEqual([m.text for m in lay.marks if m.kind == "badge"], ["m=2"])
        # Zrodlo A przesuniete do kolumny 1 (pod #) z podpisem pod kropka.
        self.assertEqual(lay.columns["e:A"], 1)
        (lbl_a,) = lay.marks_of("e:A", "label")
        self.assertGreater(lbl_a.y, lay.centers["e:A"][1])
        # Ujscie pod 45 stopni z podpisem `out`.
        self.assertEqual(lay.sink_dirs, {"s:F": "NE"})
        self.assertEqual([m.text for m in lay.marks if m.kind == "out"], ["out"])

    def test_short_branch_sink_terminates_without_stretching(self):
        lay = layout.layout(make(SHORT, SHORT_RQL), alphabet=True)
        self.assertEqual(layout.check(lay), [])
        assert_invariants(self, lay)
        self.assertIsNone(layout._foreign_hit(lay))
        self.assertEqual(lay.columns["s:G"], lay.columns["b:G"] + 1)
        self.assertLess(lay.columns["s:G"], lay.columns["s:F"])

    def test_subtract_dehash_and_add_non_redundant_stamps(self):
        rql = (
            "DECLARE a INTEGER STREAM A, 1/2 TEXTFILE 'a.txt'\n"
            "DECLARE b INTEGER STREAM B, 1 TEXTFILE 'b.txt'\n"
            "SELECT * STREAM SUB FROM A - 1\n"
            "SELECT * STREAM DEH_EQ FROM A & 1\n"
            "SELECT * STREAM DEH_NEW FROM A & 3/2\n"
            "SELECT * STREAM SUM_DIFF FROM A + B\n"
        )
        lst = (
            "A(1/2)\ta.txt\n\ta: INTEGER\n"
            "B(1/1)\tb.txt\n\tb: INTEGER\n"
            "SUB(1/1)\n\t:- PUSH_STREAM(A)\n\t:- STREAM_SUBTRACT(1/1)\n\ta: INTEGER\n\t\tPUSH_ID(SUB[0])\n"
            "DEH_EQ(1/1)\n\t:- PUSH_STREAM(A)\n\t:- PUSH_VAL(1/1)\n\t:- STREAM_DEHASH_DIV\n\ta: INTEGER\n\t\tPUSH_ID(DEH_EQ[0])\n"
            "DEH_NEW(3/4)\n\t:- PUSH_STREAM(A)\n\t:- PUSH_VAL(3/2)\n\t:- STREAM_DEHASH_DIV\n\ta: INTEGER\n\t\tPUSH_ID(DEH_NEW[0])\n"
            "SUM_DIFF(1/2)\n\t:- PUSH_STREAM(A)\n\t:- PUSH_STREAM(B)\n\t:- STREAM_ADD\n"
            "\tA_0: INTEGER\n\t\tPUSH_ID(SUM_DIFF[0])\n\tB_1: INTEGER\n\t\tPUSH_ID(SUM_DIFF[1])\n"
        )
        lay = layout.layout(make(lst, rql), alphabet=True)
        self.assertEqual(layout.check(lay), [])
        stamps = {lay.graph.sign(lay.graph.segments[t.segment].src).stream: m.text
                  for t in lay.tracks for m in lay.marks_of(t.id, "stamp")}
        # SUB (-1) i DEH_EQ (wynik 1 == parametr 1) bez stempla; DEH_NEW (3/4 != 3/2) i SUM_DIFF (1/2 vs 1) ze stemplem.
        self.assertNotIn("SUB", stamps)
        self.assertNotIn("DEH_EQ", stamps)
        self.assertEqual(stamps.get("DEH_NEW"), f"{graph.DELTA} = 3/4")
        self.assertEqual(stamps.get("SUM_DIFF"), f"{graph.DELTA} = 1/2")

    def test_synthetic_examples_have_no_collisions(self):
        for name, (lst, rql) in (("short", (SHORT, SHORT_RQL)), ("cross", (CROSS, CROSS_RQL)),
                                 ("fan", (FAN, FAN_RQL)), ("family", (FAMILY_REVERSED, FAMILY_RQL))):
            with self.subTest(example=name):
                lay = layout.layout(make(lst, rql), alphabet=True)
                self.assertEqual(layout.check(lay), [])
                assert_invariants(self, lay)
                self.assertIsNone(layout._foreign_hit(lay))
                self.assertEqual(layout.describe(layout.layout(make(lst, rql), alphabet=True)), layout.describe(lay))


if __name__ == "__main__":
    unittest.main()
