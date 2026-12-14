"""Etap E1: model planu z listingu `xretractor -c` i odczyt zrodla RQL.

Testy na tekscie listingu biegna zawsze. Kompilacja przykladow wymaga `xretractor`
(`RQL2SVG_XRETRACTOR` albo `PATH`; ctest wskazuje program z buildu) i jest pomijana, gdy go nie ma.

Numery Dn, Fn, En, sekcji i regul notacji objasnia README.md narzedzia.
"""

from __future__ import annotations

import os
import shutil
import sys
import tempfile
import unittest
from fractions import Fraction

HERE = os.path.dirname(os.path.abspath(__file__))
TOOL = os.path.dirname(HERE)
sys.path.insert(0, TOOL)

import plan  # noqa: E402
import source  # noqa: E402
from plan import Token as T  # noqa: E402

HAVE_XRETRACTOR = shutil.which(os.environ.get(plan.XRETRACTOR_ENV) or "xretractor") is not None
# Pod ctest (RQL2SVG_REQUIRE_XRETRACTOR=1) brak kompilatora to blad, a nie ciche pominiecie testow.
if os.environ.get("RQL2SVG_REQUIRE_XRETRACTOR") == "1" and not HAVE_XRETRACTOR:
    raise RuntimeError(f"xretractor not found: {os.environ.get(plan.XRETRACTOR_ENV) or 'xretractor'}")


# Listing syntetycznego zapytania: F = ((B#D)+A)>2 z sekcji 04 notacji
# oraz '&' i '%'. Wycinek wyjscia `xretractor -c`.
SYNTHETIC = """\
B(1/2)\tb.txt
\tc: INTEGER
D(1/2)\td.txt
\td: INTEGER
STREAM_HASH_B_D(1/4)\ttail=1
\t:- PUSH_STREAM(B)
\t:- PUSH_STREAM(D)
\t:- STREAM_HASH
\tc: INTEGER
\t\tPUSH_ID(STREAM_HASH_B_D[0])
A(1/1)\ta.txt
\ta: INTEGER
\tb: INTEGER
STREAM_ADD_STREAM_HASH_B_D_A(1/4)\ttail=3
\t:- PUSH_STREAM(STREAM_HASH_B_D)
\t:- PUSH_STREAM(A)
\t:- STREAM_ADD
\tSTREAM_HASH_B_D_0: INTEGER
\t\tPUSH_ID(STREAM_ADD_STREAM_HASH_B_D_A[0])
F(1/4)\ttail=1\torigin=2
\t:- PUSH_STREAM(STREAM_ADD_STREAM_HASH_B_D_A)
\t:- STREAM_TIMEMOVE(2)
\tSTREAM_HASH_B_D_0: INTEGER
\t\tPUSH_ID(F[0])
G(1/2)\ttail=1\torigin=1
\t:- PUSH_STREAM(F)
\t:- PUSH_VAL(1/2)
\t:- STREAM_DEHASH_DIV
\tSTREAM_HASH_B_D_0: INTEGER
\t\tPUSH_ID(G[0])
"""


class ParseListingTest(unittest.TestCase):
    def test_synthetic_hash_add_timemove(self):
        p = plan.parse(SYNTHETIC)
        self.assertEqual(p.names, ["B", "D", "STREAM_HASH_B_D", "A", "STREAM_ADD_STREAM_HASH_B_D_A", "F", "G"])
        self.assertEqual(p.directives, {})
        b = p.stream("B")
        self.assertTrue(b.is_source)
        self.assertEqual((b.delta, b.filename, b.tail, b.origin), (Fraction(1, 2), "b.txt", 0, 0))
        h = p.stream("STREAM_HASH_B_D")
        self.assertFalse(h.is_source)
        self.assertEqual(h.inputs, ["B", "D"])
        self.assertEqual(h.operators, [T("STREAM_HASH")])
        self.assertEqual((h.delta, h.tail, h.filename), (Fraction(1, 4), 1, None))
        f = p.stream("F")
        self.assertEqual((f.tail, f.origin), (1, 2))
        self.assertEqual(f.operators, [T("STREAM_TIMEMOVE", "2")])
        self.assertEqual(f.fields[0].program, [T("PUSH_ID", "F[0]")])

    def test_dehash_argument_is_a_separate_token(self):
        g = plan.parse(SYNTHETIC).stream("G")
        self.assertEqual(g.program, [T("PUSH_STREAM", "F"), T("PUSH_VAL", "1/2"), T("STREAM_DEHASH_DIV")])
        self.assertEqual(g.inputs, ["F"])
        self.assertEqual(g.operators, [T("STREAM_DEHASH_DIV")])

    def test_window_group_system_action_and_timeout(self):
        text = (
            ":STORAGE\ttemp/\n"
            "s(1/10)\ts.txt\n"
            "\tv: INTEGER\n"
            "m(1/10)\torigin=11\ttimeout=3/2\n"
            "\t:- PUSH_STREAM(s)\n"
            "\tavg_0: INTEGER\n"
            "\t\tWINDOW_AVG(0)\n"
            "\tavg_1: INTEGER\n"
            "\t\tWINDOW_MIN(1)\n"
            "\tWINDOW 0: s[0] rows=12\n"
            "\tWINDOW 1: s rows=4\n"
            "\t\tPUSH_ID(s[0])\n"
            "\t\tPUSH_VAL(2)\n"
            "\t\tMULTIPLY\n"
            "\tRULE shell\n"
            "\t\tPUSH_ID(m[0])\n"
            "\t\tPUSH_VAL(5)\n"
            "\t\tCMP_GT\n"
            "\t\tDO SYSTEM 'echo a b'\n"
        )
        p = plan.parse(text)
        self.assertEqual(p.directives, {":STORAGE": "temp/"})
        m = p.stream("m")
        self.assertEqual((m.origin, m.timeout, m.filename), (11, Fraction(3, 2), None))
        self.assertEqual([f.program for f in m.fields], [[T("WINDOW_AVG", "0")], [T("WINDOW_MIN", "1")]])
        w0, w1 = m.windows
        self.assertEqual((w0.index, w0.source, w0.slot, w0.rows, w0.program), (0, "s", 0, 12, []))
        self.assertEqual((w1.index, w1.source, w1.slot, w1.rows), (1, "s", None, 4))
        self.assertEqual(w1.program, [T("PUSH_ID", "s[0]"), T("PUSH_VAL", "2"), T("MULTIPLY")])
        (r,) = m.rules
        self.assertEqual((r.name, r.action, r.command), ("shell", "SYSTEM", "echo a b"))
        self.assertEqual(r.condition, [T("PUSH_ID", "m[0]"), T("PUSH_VAL", "5"), T("CMP_GT")])

    def test_unknown_line_is_refused(self):
        with self.assertRaises(plan.PlanError):
            plan.parse("s(1/1)\ts.txt\n\tsomething odd\n")

    def test_rule_without_action_is_refused(self):
        with self.assertRaises(plan.PlanError):
            plan.parse("s(1/1)\n\t:- PUSH_STREAM(x)\n\tRULE r\n\t\tPUSH_VAL(1)\n")

    def test_token_after_dump_is_refused(self):
        with self.assertRaises(plan.PlanError):
            plan.parse("s(1/1)\n\t:- PUSH_STREAM(x)\n\tRULE r\n\t\tPUSH_VAL(1)\n\t\tDO DUMP -1 TO 1\n\t\tPUSH_VAL(2)\n")

    def test_invalid_header_numbers_raise_plan_error(self):
        for bad in ("s(1/0)\ts.txt\n", "s(1/1)\ttail=abc\n", "s(1/1)\torigin=abc\n", "s(1/1)\ttimeout=1/0\n"):
            with self.subTest(bad=bad), self.assertRaises(plan.PlanError):
                plan.parse(bad)

    def test_field_dimensions_count_flat_elements(self):
        # F1: listing `-c` niesie wymiar tablicy i dlugosc napisu.
        text = (
            "src(1/2)\tx.txt\n"
            "\ta: INTEGER[4]\n"
            "\ts: STRING[10]\n"
            "\tb: BYTE\n"
            "\td: DOUBLE[3]\n"
            "out(1/2)\torigin=1\n"
            "\t:- PUSH_STREAM(src)\n"
            "\t:- STREAM_TIMEMOVE(1)\n"
            "\ts: STRING[10]\n"
            "\t\tPUSH_ID(out[0])\n"
        )
        p = plan.parse(text)
        src = p.stream("src")
        self.assertEqual([(f.name, f.type, f.size, f.width) for f in src.fields], [
            ("a", "INTEGER", 4, 4), ("s", "STRING", 10, 1), ("b", "BYTE", None, 1), ("d", "DOUBLE", 3, 3)])
        self.assertEqual(src.width, 9)
        out = p.stream("out")
        self.assertEqual([(f.name, f.type, f.size, f.width) for f in out.fields], [("s", "STRING", 10, 1)])
        self.assertEqual(out.width, 1)

    def test_invalid_field_dimension_is_refused(self):
        for bad in ("s(1/1)\ts.txt\n\ta: INTEGER[0]\n", "s(1/1)\ts.txt\n\ta: INTEGER[]\n",
                    "s(1/1)\ts.txt\n\ta: INTEGER[n]\n"):
            with self.subTest(bad=bad), self.assertRaises(plan.PlanError):
                plan.parse(bad)


class ParseSourceTest(unittest.TestCase):
    def test_logical_lines_follow_the_engine(self):
        text = (
            "# komentarz\n"
            "   # wciety komentarz\n"
            "LET A = 1/200 // komentarz leksera\n"
            "\n"
            "let b : double = -0.5\n"
            "VAR N = 0 /* blok */\n"
            "SELECT x, 'a//b' STREAM out FROM s \\\n"
            "# komentarz w srodku kontynuacji\n"
            "  + t\n"
            "RULE r ON out \\\n"
            "WHEN out[0] >= ?A \\\n"
            "DO SET ?N = ?N + 1\n"
        )
        lines = source.logical_lines(text)
        self.assertEqual([n for _, n in lines], [3, 5, 6, 7, 10])
        self.assertEqual(lines[3][0], "SELECT x, 'a//b' STREAM out FROM s    + t")
        src = source.parse(text)
        self.assertEqual([(c.name, c.type, c.text, c.value) for c in src.lets],
                         [("A", None, "1/200", Fraction(1, 200)), ("b", "DOUBLE", "-0.5", Fraction(-1, 2))])
        self.assertEqual([(c.name, c.value) for c in src.vars], [("N", 0)])
        self.assertEqual(src.selected, ["out"])
        (r,) = src.rules
        self.assertEqual((r.name, r.stream, r.when, r.action, r.kind, r.line),
                         ("r", "out", "out[0] >= ?A", "SET ?N = ?N + 1", "SET", 10))

    def test_unterminated_continuation_is_dropped_like_the_engine(self):
        self.assertEqual(source.logical_lines("LET A = 1\nLET B = 2 \\"), [("LET A = 1", 1)])

    def test_malformed_let_is_refused(self):
        with self.assertRaises(source.SourceError):
            source.parse("LET A = ?B\n")

    def test_declared_stream_names_are_collected(self):
        text = (
            "DECLARE a INTEGER[4], s STRING[10], b BYTE, d DOUBLE[?N] STREAM src, 1/2 TEXTFILE 'x.txt'\n"
            "LET N = 3\n"
            "declare k integer stream tick, 1 textfile 'k.txt'\n"
        )
        src = source.parse(text)
        self.assertEqual(src.declared, ["src", "tick"])

    def test_selection_splits_columns_and_from(self):
        text = (
            "SELECT x[0], 'a FROM b' STREAM out[?K] FROM s@(?STEP, 4) + t FILE 'out.dat' RETENTION 10\n"
            "SELECT * STREAM y FROM out[0]>?DELAY\n"
        )
        src = source.parse(text)
        out, y = src.selections
        self.assertEqual((out.stream, out.family, out.columns, out.source, out.line),
                         ("out", "?K", "x[0], 'a FROM b'", "s@(?STEP, 4) + t", 1))
        self.assertEqual((y.stream, y.family, y.columns, y.source), ("y", None, "*", "out[0]>?DELAY"))
        self.assertIs(src.selection("y"), y)
        self.assertEqual(src.selected, ["out", "y"])

    def test_const_refs_skip_quoted_text(self):
        self.assertEqual(source.const_refs("?A + x['?B'] - ?C_1 * ?A"), ["A", "C_1", "A"])

    def test_spaced_constants_and_declared_stream(self):
        text = (
            "LET STEP = 1 / 2\n"
            "VAR BIAS = - 5\n"
            "DECLARE a UINT, b INT, c CHAR[4], d STRING[8] STREAM src, 1 TEXTFILE 'x.txt'\n"
        )
        src = source.parse(text)
        self.assertEqual((src.let("STEP").text, src.let("STEP").value), ("1/2", Fraction(1, 2)))
        self.assertEqual((src.var("BIAS").text, src.var("BIAS").value), ("-5", Fraction(-5)))
        self.assertEqual(src.declared, ["src"])

    def test_keywords_inside_string_literals_do_not_split_select_or_rule(self):
        text = (
            "DECLARE a INTEGER STREAM s, 1 TEXTFILE 's.txt'\n"
            "SELECT 'a STREAM fake FROM z', s[0] STREAM real FROM s\n"
            "RULE r ON real WHEN real[0] = 'x DO y' DO DUMP -1 TO 0\n"
        )
        src = source.parse(text)
        self.assertEqual(src.selected, ["real"])
        sel = src.selection("real")
        self.assertEqual((sel.columns, sel.source), ("'a STREAM fake FROM z', s[0]", "s"))
        (r,) = src.rules
        self.assertEqual((r.name, r.stream, r.when, r.action), ("r", "real", "real[0] = 'x DO y'", "DUMP -1 TO 0"))


class CardTextTest(unittest.TestCase):
    """Etap E5b (D30, D33, D34): tekst kart pol i regul ze zrodla."""

    def test_select_items_split_on_top_level_commas(self):
        cases = {
            "*": ["*"],
            "a, b": ["a", "b"],
            "f(a, b), x[0], ?K": ["f(a, b)", "x[0]", "?K"],
            "'x, y', c": ["'x, y'", "c"],
            "  a ,\t  b  ": ["a", "b"],
            "g(h(a, b), [1, 2]), c": ["g(h(a, b), [1, 2])", "c"],
        }
        for text, items in cases.items():
            with self.subTest(text=text):
                self.assertEqual(source.select_items(text), items)

    def test_rule_lines_break_before_top_level_and_or(self):
        rule = source.RuleText("r", "s", "s[0] >= ?T_ON and ?COMP = 0 OR (a OR b)", "SET ?C  =  ?C + 1", 1)
        self.assertEqual(source.rule_lines(rule),
                         ["WHEN s[0] >= ?T_ON", "AND ?COMP = 0", "OR (a OR b)", "DO SET ?C = ?C + 1"])

    def test_rule_lines_keep_words_inside_names_and_quotes(self):
        rule = source.RuleText("r", "s", "s[0] = 'x AND y' AND band_or = 1 ORx", "SYSTEM 'a OR b'", 1)
        self.assertEqual(source.rule_lines(rule), ["WHEN s[0] = 'x AND y'", "AND band_or = 1 ORx", "DO SYSTEM 'a OR b'"])

    def test_single_condition_is_one_line(self):
        rule = source.RuleText("r", "s", "1 = 1", "DUMP -?BEFORE TO ?AFTER", 1)
        self.assertEqual(source.rule_lines(rule), ["WHEN 1 = 1", "DO DUMP -?BEFORE TO ?AFTER"])

    def test_segments_mark_references_outside_quotes(self):
        self.assertEqual(source.segments("SET ?C = ?C + 1"),
                         [("text", "SET "), ("ref", "C"), ("text", " = "), ("ref", "C"), ("text", " + 1")])
        self.assertEqual(source.segments("'?x' ?Y"), [("text", "'?x' "), ("ref", "Y")])
        self.assertEqual(source.segments("?A?B"), [("ref", "A"), ("ref", "B")])
        self.assertEqual(source.segments("*"), [("text", "*")])


@unittest.skipUnless(HAVE_XRETRACTOR, "xretractor not installed")
class CorpusTest(unittest.TestCase):

    def test_compile_error_is_reported(self):
        with tempfile.TemporaryDirectory() as tmp:
            bad = os.path.join(tmp, "bad.rql")
            with open(bad, "w", encoding="utf-8") as fh:
                fh.write("SELECT * STREAM x FROM nowhere\n")
            with self.assertRaises(plan.PlanError):
                plan.load(bad)


if __name__ == "__main__":
    unittest.main()
