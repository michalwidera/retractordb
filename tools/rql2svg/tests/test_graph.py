"""Etap E2: graf znakow notacji i kontrole regul 01-12.

Testy na tekscie listingu biegna zawsze. Kompilacja przykladow wymaga `xretractor`
(`RQL2SVG_XRETRACTOR` albo `PATH`; ctest wskazuje program z buildu) i jest pomijana, gdy go nie ma.
Listingi przykladow syntetycznych to wyjscie `xretractor -c` (silnik 8f99da95).

Numery Dn, Fn, En, sekcji i regul notacji objasnia README.md narzedzia.
"""

from __future__ import annotations

import os
import sys
import tempfile
import unittest
from fractions import Fraction
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
TOOL = os.path.dirname(HERE)
sys.path.insert(0, TOOL)
sys.path.insert(0, HERE)

import graph  # noqa: E402
import plan  # noqa: E402
import source  # noqa: E402
from test_plan import HAVE_XRETRACTOR  # noqa: E402

# Przyklad z sekcji 04 notacji: F = ((B#D)+A)>2, B z tempem 1/2, D i A z tempem 1, A z dwoma polami.
# To listing sekcji 04 wiersz w wiersz, a rysunek sekcji 04 to wzorzec
# `golden/section04.svg` osadzony bajtowo, bez wiersza `<?xml ...?>` (DrawTest w test_rql2svg.py).
SECTION_04_RQL = """\
DECLARE b INTEGER STREAM B, 1/2 TEXTFILE 'b.txt'
DECLARE d INTEGER STREAM D, 1 TEXTFILE 'd.txt'
DECLARE a1 INTEGER, a2 INTEGER STREAM A, 1 TEXTFILE 'a.txt'
SELECT * STREAM F FROM ((B#D)+A)>2
"""
SECTION_04 = """\
B(1/2)\tb.txt
\tb: INTEGER
D(1/1)\td.txt
\td: INTEGER
STREAM_HASH_B_D(1/3)\ttail=2
\t:- PUSH_STREAM(B)
\t:- PUSH_STREAM(D)
\t:- STREAM_HASH
\tb: INTEGER
\t\tPUSH_ID(STREAM_HASH_B_D[0])
A(1/1)\ta.txt
\ta1: INTEGER
\ta2: INTEGER
STREAM_ADD_STREAM_HASH_B_D_A(1/3)\ttail=2
\t:- PUSH_STREAM(STREAM_HASH_B_D)
\t:- PUSH_STREAM(A)
\t:- STREAM_ADD
\tSTREAM_HASH_B_D_0: INTEGER
\t\tPUSH_ID(STREAM_ADD_STREAM_HASH_B_D_A[0])
\tA_1: INTEGER
\t\tPUSH_ID(STREAM_ADD_STREAM_HASH_B_D_A[1])
\tA_2: INTEGER
\t\tPUSH_ID(STREAM_ADD_STREAM_HASH_B_D_A[2])
F(1/3)\torigin=2
\t:- PUSH_STREAM(STREAM_ADD_STREAM_HASH_B_D_A)
\t:- STREAM_TIMEMOVE(2)
\tSTREAM_HASH_B_D_0: INTEGER
\t\tPUSH_ID(F[0])
\tA_1: INTEGER
\t\tPUSH_ID(F[1])
\tA_2: INTEGER
\t\tPUSH_ID(F[2])
"""

# Warstwa stanu: LET, VAR, regula SET i regula DUMP na strumieniu projekcji.
STATE_RQL = """\
LET LIMIT = 5
VAR N = 0
DECLARE v INTEGER STREAM s, 1 TEXTFILE 's.txt'
SELECT s[0], ?N STREAM out FROM s
RULE bump ON out WHEN out[0] > ?LIMIT DO SET ?N = ?N + 1
RULE alarm ON out WHEN ?N > ?LIMIT DO DUMP -1 TO 0
"""
STATE = """\
s(1/1)\ts.txt
\tv: INTEGER
out(1/1)
\t:- PUSH_STREAM(s)
\tout_0: INTEGER
\t\tPUSH_ID(out[0])
\tout_1: INTEGER
\t\tPUSH_VAR(N[0])
\tRULE bump
\t\tPUSH_ID(out[0])
\t\tPUSH_VAL(5)
\t\tCMP_GT
\t\tDO SET ?N =
\t\tPUSH_VAR(N[0])
\t\tPUSH_VAL(1)
\t\tADD
\tRULE alarm
\t\tPUSH_VAR(N[0])
\t\tPUSH_VAL(5)
\t\tCMP_GT
\t\tDO DUMP -1 TO 0
"""

# D10, remis w FROM: dwie stale o tej samej wartosci. Kompilator scala A>?M i A>?N w jeden wezel.
TIE_RQL = """\
LET M = 2
LET N = 2
DECLARE a1 INTEGER, a2 INTEGER STREAM A, 1 TEXTFILE 'a.txt'
SELECT * STREAM F FROM (A>?M)+(A>?N)
"""
TIE = """\
A(1/1)\ta.txt
\ta1: INTEGER
\ta2: INTEGER
STREAM_TIMEMOVE_2_A(1/1)\torigin=2
\t:- PUSH_STREAM(A)
\t:- STREAM_TIMEMOVE(2)
\ta1: INTEGER
\t\tPUSH_ID(STREAM_TIMEMOVE_2_A[0])
\ta2: INTEGER
\t\tPUSH_ID(STREAM_TIMEMOVE_2_A[1])
F(1/1)\torigin=2
\t:- PUSH_STREAM(STREAM_TIMEMOVE_2_A)
\t:- PUSH_STREAM(STREAM_TIMEMOVE_2_A)
\t:- STREAM_ADD
\tSTREAM_TIMEMOVE_2_A_0: INTEGER
\t\tPUSH_ID(F[0])
\tSTREAM_TIMEMOVE_2_A_1: INTEGER
\t\tPUSH_ID(F[1])
\tSTREAM_TIMEMOVE_2_A_2: INTEGER
\t\tPUSH_ID(F[2])
\tSTREAM_TIMEMOVE_2_A_3: INTEGER
\t\tPUSH_ID(F[3])
"""


def make(listing: str, rql: str) -> graph.Graph:
    return graph.build(plan.parse(listing), source.parse(rql))


def rules(findings: list[graph.Finding]) -> set[str]:
    return {f.rule for f in findings}


def compiled(rql: str) -> plan.Plan:
    with tempfile.TemporaryDirectory() as tmp:
        path = os.path.join(tmp, "q.rql")
        with open(path, "w", encoding="utf-8") as fh:
            fh.write(rql)
        return plan.load(path)


class Section04Test(unittest.TestCase):
    """Ten sam plan co na rysunku sekcji 04: znaki, porty, stemple, ukosniki, plakietka, rozbieg."""

    def setUp(self):
        self.g = make(SECTION_04, SECTION_04_RQL)

    def test_signs(self):
        g = self.g
        self.assertEqual([(s.id, s.kind, s.label, s.glyph) for s in g.signs], [
            ("e:B", graph.EPHEMERAL, "B", None),
            ("e:D", graph.EPHEMERAL, "D", None),
            ("o:STREAM_HASH_B_D", graph.OPERATOR, None, "#"),
            ("e:A", graph.EPHEMERAL, "A", None),
            ("o:STREAM_ADD_STREAM_HASH_B_D_A", graph.OPERATOR, None, "+"),
            ("o:F", graph.OPERATOR, None, ">"),
            ("b:F", graph.BOUNDARY, "F", None),
            ("s:F", graph.SINK, None, None),
        ])
        self.assertEqual(graph.check(g), [])

    def test_ports_follow_program_order(self):
        g = self.g
        self.assertEqual([(x.src, x.port) for x in g.incoming("o:STREAM_HASH_B_D")], [("e:B", "a"), ("e:D", "b")])
        self.assertEqual([(x.src, x.port) for x in g.incoming("o:STREAM_ADD_STREAM_HASH_B_D_A")],
                         [("o:STREAM_HASH_B_D", "a"), ("e:A", "b")])
        self.assertEqual([(x.src, x.port) for x in g.incoming("o:F")], [("o:STREAM_ADD_STREAM_HASH_B_D_A", "in")])

    def test_stamps_bundles_badge_and_runup(self):
        g = self.g
        track = [(x.src, x.dst, x.delta, x.fields, x.origin, x.stamp, x.bundle) for x in g.segments]
        third = Fraction(1, 3)
        self.assertEqual(track, [
            ("e:B", "o:STREAM_HASH_B_D", Fraction(1, 2), 1, 0, True, True),
            ("e:D", "o:STREAM_HASH_B_D", Fraction(1), 1, 0, True, True),
            ("o:STREAM_HASH_B_D", "o:STREAM_ADD_STREAM_HASH_B_D_A", third, 1, 0, True, True),
            ("e:A", "o:STREAM_ADD_STREAM_HASH_B_D_A", Fraction(1), 2, 0, True, True),
            # Ukosnik 3 za +, stempel 1/3 za + (ten sam co wejscie a, ale + ustala tempo).
            ("o:STREAM_ADD_STREAM_HASH_B_D_A", "o:F", third, 3, 0, True, True),
            # Za > ani stempla, ani ukosnika; zaczyna sie odcinek rozbiegowy O = 2.
            ("o:F", "b:F", third, 3, 2, False, False),
            ("b:F", "s:F", third, 3, 2, False, False),
        ])
        (m,) = g.sign("o:F").params
        self.assertEqual((m.role, m.value, m.let, m.candidates), ("m", 2, None, ()))

    @unittest.skipUnless(HAVE_XRETRACTOR, "xretractor not installed")
    def test_listing_is_the_compiler_output(self):
        self.assertEqual(compiled(SECTION_04_RQL), plan.parse(SECTION_04))

    def test_let_name_goes_to_the_badge(self):
        g = make(SECTION_04, SECTION_04_RQL.replace(">2", ">?SHIFT").replace("DECLARE b", "LET SHIFT = 2\nDECLARE b"))
        (m,) = g.sign("o:F").params
        self.assertEqual((m.value, m.let), (2, "SHIFT"))
        self.assertEqual(graph.check(g), [])

    def test_user_stream_with_STREAM_prefix_keeps_boundary(self):
        rql = "DECLARE a INTEGER STREAM A, 1 TEXTFILE 'a.txt'\nSELECT * STREAM STREAM_CUSTOM FROM A>1\n"
        lst = (
            "A(1/1)\ta.txt\n\ta: INTEGER\n"
            "STREAM_CUSTOM(1/1)\torigin=1\n\t:- PUSH_STREAM(A)\n\t:- STREAM_TIMEMOVE(1)\n"
            "\ta: INTEGER\n\t\tPUSH_ID(STREAM_CUSTOM[0])\n"
        )
        g = make(lst, rql)
        self.assertEqual([(s.id, s.kind, s.label) for s in g.signs], [
            ("e:A", graph.EPHEMERAL, "A"),
            ("o:STREAM_CUSTOM", graph.OPERATOR, None),
            ("b:STREAM_CUSTOM", graph.BOUNDARY, "STREAM_CUSTOM"),
            ("s:STREAM_CUSTOM", graph.SINK, None),
        ])
        self.assertEqual(graph.check(g), [])


class StateTest(unittest.TestCase):
    def test_rules_controls_and_numbers(self):
        g = make(STATE, STATE_RQL)
        self.assertEqual([s.id for s in g.signs], ["e:s", "b:out", "s:out"])
        self.assertEqual([(r.number, r.name, r.sign, r.action, r.target, r.dump, r.external) for r in g.rules], [
            (1, "bump", "b:out", "SET", "N", None, False),
            (2, "alarm", "b:out", "DUMP", None, (-1, 0), True),
        ])
        self.assertTrue(g.numbered)
        self.assertEqual(g.controls, [graph.Control("bump", "N")])
        self.assertEqual([(c.name, c.text) for c in g.lets], [("LIMIT", "5")])
        self.assertEqual([(c.name, c.text) for c in g.vars], [("N", "0")])
        # Projekcja zmienia liczbe pol z 1 na 2: ukosnik za pierscieniem granicznym (D8).
        (out,) = g.outgoing("b:out")
        self.assertEqual((out.fields, out.bundle, out.stamp), (2, True, False))
        self.assertEqual(graph.check(g), [])

    def test_single_rule_shows_a_question_mark(self):
        g = make(STATE.split("\tRULE alarm")[0], STATE_RQL.replace("RULE alarm", "# RULE alarm"))
        self.assertFalse(g.numbered)
        self.assertEqual(graph.check(g), [])

    @unittest.skipUnless(HAVE_XRETRACTOR, "xretractor not installed")
    def test_listings_are_the_compiler_output(self):
        self.assertEqual(compiled(STATE_RQL), plan.parse(STATE))
        self.assertEqual(compiled(TIE_RQL), plan.parse(TIE))


class LetMatchingTest(unittest.TestCase):
    """D10: nazwa LET w obrebie instrukcji; remis i literal obok nazwy daja liczbe i ostrzezenie."""

    def test_tie_in_from_shows_the_number_and_warns(self):
        g = make(TIE, TIE_RQL)
        (m,) = g.sign("o:STREAM_TIMEMOVE_2_A").params
        self.assertEqual((m.let, m.candidates), (None, ("M", "N")))
        # Wezel uzyty dwa razy (a+a) dostaje kropke z dwoma torami do portow a i b.
        self.assertEqual([(x.dst, x.port) for x in g.outgoing("d:STREAM_TIMEMOVE_2_A")], [("o:F", "a"), ("o:F", "b")])
        found = graph.check(g)
        self.assertEqual(rules(found), {"10"})
        self.assertIn("matches M, N", str(found[0]))

    def test_literal_next_to_a_name_warns(self):
        rql = TIE_RQL.replace("LET N = 2\n", "").replace("(A>?M)+(A>?N)", "(A>2)+(A>?M)")
        g = make(TIE, rql)
        (m,) = g.sign("o:STREAM_TIMEMOVE_2_A").params
        self.assertEqual((m.let, m.candidates), (None, ("M", "literal")))
        self.assertEqual(rules(graph.check(g)), {"10"})

    def test_index_in_brackets_is_not_a_parameter(self):
        rql = TIE_RQL.replace("LET N = 2", "LET K = 2").replace("(A>?M)+(A>?N)", "(A>?M)+(A[?K]>?M)")
        (m,) = make(TIE, rql).sign("o:STREAM_TIMEMOVE_2_A").params
        self.assertEqual((m.let, m.candidates), ("M", ()))

    def test_dump_range_by_position(self):
        rql = STATE_RQL.replace("LET LIMIT = 5", "LET LIMIT = 5\nLET BEFORE = 1\nLET AFTER = 0").replace(
            "DUMP -1 TO 0", "DUMP -?BEFORE TO ?AFTER")
        alarm = make(STATE, rql).rules[1]
        self.assertEqual((alarm.dump, alarm.dump_lets), ((-1, 0), ("BEFORE", "AFTER")))
        # Ta sama wartosc obu stalych w jednym DUMP: pozycja rozstrzyga.
        same = rql.replace("LET AFTER = 0", "LET AFTER = 1")
        alarm = make(STATE.replace("DO DUMP -1 TO 0", "DO DUMP -1 TO 1"), same).rules[1]
        self.assertEqual(alarm.dump_lets, ("BEFORE", "AFTER"))
        self.assertEqual(alarm.dump_negated, (True, False))

    def test_negative_let_in_dump_preserves_sign(self):
        rql = STATE_RQL.replace("LET LIMIT = 5", "LET LIMIT = 5\nLET BACK = -1").replace(
            "DUMP -1 TO 0", "DUMP ?BACK TO 0")
        g = make(STATE, rql)
        alarm = g.rules[1]
        self.assertEqual((alarm.dump, alarm.dump_lets, alarm.dump_negated), ((-1, 0), ("BACK", None), (False, False)))
        self.assertEqual(graph.check(g), [])
        # Podwojna negacja `-?BACK` przy wartosci 1 w listingu: znak minus w zrodle jest zachowany.
        neg_rql = rql.replace("DUMP ?BACK TO 0", "DUMP -?BACK TO 0")
        g2 = make(STATE.replace("DO DUMP -1 TO 0", "DO DUMP 1 TO 0"), neg_rql)
        self.assertEqual(g2.rules[1].dump_negated, (True, False))
        self.assertEqual(graph.check(g2), [])
        # Niezgodny znak z listingiem daje ostrzezenie reguly 10.
        self.assertEqual(rules(graph.check(make(STATE, neg_rql))), {"10"})


class FieldDimensionsTest(unittest.TestCase):
    """Regula 04: liczba elementow na torze pochodzi z listingu kompilatora."""

    def test_third_positional_field_argument_is_still_the_program(self):
        program = [plan.Token("PUSH_VAL", "7")]
        f = plan.Field("x", "INTEGER", program)
        self.assertEqual(f.program, program)
        self.assertEqual((f.size, f.width), (None, 1))

    def test_hash_joins_an_array_and_expanded_fields(self):
        rql = (
            "DECLARE b INTEGER[2], s STRING[10] STREAM B, 1/2 TEXTFILE 'b.txt'\n"
            "DECLARE d INTEGER, d2 INTEGER, t STRING[10] STREAM D, 1 TEXTFILE 'd.txt'\n"
            "SELECT * STREAM F FROM B#D\n"
        )
        listing = (
            "B(1/2)\tb.txt\n\tb: INTEGER[2]\n\ts: STRING[10]\n"
            "D(1/1)\td.txt\n\td: INTEGER\n\td2: INTEGER\n\tt: STRING[10]\n"
            "F(1/3)\ttail=2\n\t:- PUSH_STREAM(B)\n\t:- PUSH_STREAM(D)\n\t:- STREAM_HASH\n"
            "\tb_0: INTEGER\n\t\tPUSH_ID(F[0])\n"
            "\tb_1: INTEGER\n\t\tPUSH_ID(F[1])\n"
            "\ts: STRING[10]\n\t\tPUSH_ID(F[2])\n"
        )
        g = make(listing, rql)
        self.assertEqual(graph.check(g), [])
        self.assertEqual([x.fields for x in g.incoming("o:F")], [3, 3])
        self.assertEqual(g.outgoing("b:F")[0].fields, 3)

    @unittest.skipUnless(HAVE_XRETRACTOR, "xretractor not installed")
    def test_compiled_dimensions_through_hash_add_and_shift(self):
        rql = (
            "LET N = 2\n"
            "DECLARE b INTEGER[?N], s STRING[10] STREAM B, 1/2 TEXTFILE 'b.txt'\n"
            "DECLARE d INTEGER, d2 INTEGER, t STRING[10] STREAM D, 1 TEXTFILE 'd.txt'\n"
            "DECLARE a INTEGER STREAM A, 1 TEXTFILE 'a.txt'\n"
            "SELECT * STREAM F FROM ((B#D)+A)>2\n"
        )
        # Sciezka wzgledna musi dzialac takze przy kompilacji w katalogu tymczasowym.
        with mock.patch.dict(os.environ, {plan.XRETRACTOR_ENV: os.path.relpath(plan.xretractor_path())}):
            model = compiled(rql)
        g = graph.build(model, source.parse(rql))
        self.assertEqual(graph.check(g), [])
        self.assertEqual([f.size for f in model.stream("B").fields], [2, 10])
        self.assertEqual([f.size for f in model.stream("F").fields], [None, None, 10, None])
        self.assertEqual({s.name: s.width for s in model.streams}, {
            "B": 3, "D": 3, "STREAM_HASH_B_D": 3, "A": 1, "STREAM_ADD_STREAM_HASH_B_D_A": 4, "F": 4,
        })

    def test_old_compiler_cannot_silently_draw_an_array_as_one_field(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "q.rql")
            with open(path, "w", encoding="utf-8") as fh:
                fh.write("DECLARE a INTEGER[4] STREAM src, 1 TEXTFILE 'src.txt'\n")
            for a, s in (("INTEGER", "STRING"), ("INTEGER[2]", "STRING"), ("INTEGER", "STRING[3]")):
                listing = f"src(1/1)\tsrc.txt\n\ta: {a}\n\ts: {s}\n"
                exe = os.path.join(tmp, f"xretractor-{a}-{s}")
                with self.subTest(a=a, s=s), mock.patch.object(plan, "xretractor_path", return_value=exe), \
                        mock.patch.object(plan, "compile_listing", return_value=listing) as compile_query:
                    for _ in range(2):
                        with self.assertRaisesRegex(plan.PlanError, "field dimensions"):
                            graph.load(path)
                    compile_query.assert_called_once()


class BrokenModelTest(unittest.TestCase):
    """Celowo zepsuty model daje ostrzezenie wlasnej reguly (i tylko jej)."""

    def assertWarns(self, g: graph.Graph, rule: str, text: str):
        found = graph.check(g)
        self.assertEqual(rules(found), {rule}, [str(f) for f in found])
        self.assertTrue(any(text in str(f) for f in found), [str(f) for f in found])

    def test_01_free_end_of_track(self):
        g = make(SECTION_04.replace("PUSH_STREAM(A)", "PUSH_STREAM(X)"), SECTION_04_RQL)
        self.assertWarns(g, "01", "input X is not defined: free end of track")

    def test_01_missing_argument(self):
        g = make(SECTION_04.replace("\t:- PUSH_STREAM(A)\n", ""), SECTION_04_RQL)
        self.assertWarns(g, "01", "missing argument b: free end of track")

    def test_01_not_on_a_path_to_an_outlet(self):
        g = make(SECTION_04, SECTION_04_RQL)
        g.segments = [x for x in g.segments if x.dst != "s:F"]
        found = graph.check(g)
        self.assertEqual(rules(found), {"01"})
        self.assertIn("boundary b:F is not on a path to an outlet", [f.message for f in found])

    def test_02_split_without_structural_dot(self):
        g = make(SECTION_04, SECTION_04_RQL)
        g.segments.append(graph.Segment("e:A", "s:F", "in", "A", Fraction(1), 2, stamp=True, bundle=True))
        self.assertWarns(g, "02", "splits into 2 tracks without a structural dot")

    def test_03_three_inputs_of_a_sum(self):
        listing = SECTION_04.replace("\t:- PUSH_STREAM(A)\n", "\t:- PUSH_STREAM(A)\n\t:- PUSH_STREAM(D)\n")
        self.assertWarns(make(listing, SECTION_04_RQL), "03", "inputs on ports ['a', 'b', 'x3']")

    def test_04_interleave_of_different_schemas(self):
        listing = SECTION_04.replace("\td: INTEGER\n", "\td: INTEGER\n\td2: INTEGER\n", 1)
        rql = SECTION_04_RQL.replace("DECLARE d INTEGER", "DECLARE d INTEGER, d2 INTEGER")
        self.assertWarns(make(listing, rql), "04", "# joins 1 and 2 fields")

    def test_05_tempo_against_the_formula(self):
        g = make(SECTION_04.replace("F(1/3)", "F(1/2)"), SECTION_04_RQL)
        found = graph.check(g)
        self.assertEqual(rules(found), {"05"})
        self.assertIn("tempo 1/2 differs from the section 02 formula (1/3)", [f.message for f in found])
        self.assertIn("tempo changes from 1/3 to 1/2 without a stamp", [f.message for f in found])

    def test_05_non_positive_tempo(self):
        self.assertWarns(make(SECTION_04.replace("D(1/1)", "D(0/1)"), SECTION_04_RQL), "05", "no positive tempo")

    def test_05_dehash_parameter_must_exceed_source_tempo(self):
        rql = "DECLARE a INTEGER STREAM A, 1/2 TEXTFILE 'a.txt'\nSELECT * STREAM G FROM A & 1/4\n"
        lst = (
            "A(1/2)\ta.txt\n\ta: INTEGER\n"
            "G(1/2)\n\t:- PUSH_STREAM(A)\n\t:- PUSH_VAL(1/4)\n\t:- STREAM_DEHASH_DIV\n"
            "\ta: INTEGER\n\t\tPUSH_ID(G[0])\n"
        )
        self.assertIsNone(graph.expected_delta("STREAM_DEHASH_DIV", [Fraction(1, 2)], [1],
                                               [graph.Param("Db", Fraction(1, 4))]))
        self.assertWarns(make(lst, rql), "05", "is not greater than input tempo")

    def test_06_missing_parameter(self):
        g = make(SECTION_04.replace("STREAM_TIMEMOVE(2)", "STREAM_TIMEMOVE"), SECTION_04_RQL)
        self.assertWarns(g, "06", "> has 0 parameters, expected 1")

    def test_06_parameter_as_a_second_input(self):
        listing = SECTION_04.replace("\t:- PUSH_STREAM(A)\n", "\t:- PUSH_STREAM(A)\n\t:- PUSH_VAL(3)\n")
        self.assertWarns(make(listing, SECTION_04_RQL), "06", "+ takes 1 value operands")

    def test_07_cycle(self):
        listing = (
            "A(1/1)\ta.txt\n\ta1: INTEGER\n"
            "X(1/1)\n\t:- PUSH_STREAM(Y)\n\t:- STREAM_TIMEMOVE(1)\n\tx: INTEGER\n\t\tPUSH_ID(X[0])\n"
            "Y(1/1)\n\t:- PUSH_STREAM(X)\n\t:- STREAM_TIMEMOVE(1)\n\ty: INTEGER\n\t\tPUSH_ID(Y[0])\n"
        )
        rql = "DECLARE a1 INTEGER STREAM A, 1 TEXTFILE 'a.txt'\nSELECT * STREAM X FROM Y>1\nSELECT * STREAM Y FROM X>1\n"
        found = graph.check(make(listing, rql))
        self.assertIn("07", rules(found))
        self.assertIn("cycle through streams X, Y", [f.message for f in found])

    def test_10_name_without_definition(self):
        rql = STATE_RQL.replace("WHEN ?N > ?LIMIT", "WHEN ?N > ?LIMIT2")
        self.assertWarns(make(STATE, rql), "10", "?LIMIT2 has no LET or VAR definition")

    def test_10_set_target_is_not_a_var(self):
        g = make(STATE.replace("DO SET ?N =", "DO SET ?LIMIT ="), STATE_RQL.replace("SET ?N =", "SET ?LIMIT ="))
        self.assertWarns(g, "10", "DO SET writes ?LIMIT, which is not a VAR")

    def test_10_named_stream_missing_from_source(self):
        self.assertWarns(make(STATE, STATE_RQL.replace("STREAM out", "STREAM out2")),
                         "10", "out: named stream is not selected in the RQL file")

    def test_11_set_without_control_line(self):
        g = make(STATE, STATE_RQL)
        g.controls = []
        self.assertWarns(g, "11", "DO SET ?N has no control line")

    def test_12_rule_missing_from_source(self):
        self.assertWarns(make(STATE, STATE_RQL.replace("RULE alarm", "# RULE alarm")), "12",
                         "alarm: rule is not in the RQL file, so it has no number")

    def test_12_rule_missing_from_plan(self):
        self.assertWarns(make(STATE.split("\tRULE alarm")[0], STATE_RQL), "12",
                         "alarm: rule of the RQL file is missing from the plan")

    def test_more_than_one_operator_is_refused(self):
        listing = SECTION_04.replace("\t:- STREAM_TIMEMOVE(2)\n", "\t:- STREAM_TIMEMOVE(2)\n\t:- STREAM_SUM\n")
        with self.assertRaises(graph.GraphError):
            make(listing, SECTION_04_RQL)


if __name__ == "__main__":
    unittest.main()
