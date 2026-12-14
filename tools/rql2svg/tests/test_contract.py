"""Kontrakt listingu `xretractor -c`, z ktorego rql2svg bierze plan (D45).

`plan.py` czyta listing scisle: nieznany wiersz, atrybut naglowka albo akcja reguly to `PlanError`.
Ten test kompiluje zapytanie syntetyczne CONTRACT_RQL, ktore zawiera kazda konstrukcje czytana przez
`plan.py`, prawdziwym `xretractor` i porownuje model z oczekiwanym. Zmiana formatu jednego wiersza
listingu w `presenter::onlyCompileShowProgram()` daje wiec czerwony wynik: albo parser odmawia, albo
model rozni sie od EXPECTED. MutationTest pokazuje to na kopii zywego listingu, wiersz po wierszu.

Po zamierzonej zmianie formatu listingu poprawia sie `plan.py` i EXPECTED w tym samym pull requescie.
Wymaga `xretractor` (`RQL2SVG_XRETRACTOR` albo `PATH`; ctest wskazuje program z buildu).

Numery Dn, Fn, En, sekcji i regul notacji objasnia README.md narzedzia.
"""

from __future__ import annotations

import os
import re
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
sys.path.insert(0, HERE)

import graph  # noqa: E402
import layout  # noqa: E402
import plan  # noqa: E402
import render  # noqa: E402
import state  # noqa: E402
from test_plan import HAVE_XRETRACTOR  # noqa: E402

# Kazda konstrukcja czytana przez plan.py: dyrektywa :STORAGE, naglowek z plikiem, tail=, origin= i
# timeout=, pola z wymiarem (INTEGER[N], STRING[N]), operatory # + & % - > @ i redukcje
# MIN/MAX/SUMC/AVG, rodzina x[N] (x$k), program pola z PUSH_VAR i WINDOW_MIN, grupa WINDOW, LET jako
# parametr operatora, VAR oraz RULE z akcjami SET, DUMP ... RETENTION i SYSTEM.
CONTRACT_RQL = """\
STORAGE 'store/'
LET LAG = 2
LET HI = 8
VAR LIM = 4
DECLARE a INTEGER, v INTEGER[2], s STRING[3] STREAM A, 1/2 TEXTFILE 'a.txt'
DECLARE b INTEGER, c INTEGER[3] STREAM B, 1 TEXTFILE 'b.txt'
DECLARE d INTEGER, e INTEGER[3] STREAM D, 1 DEVICE 'd.fifo' TIMEOUT 1/2
SELECT * STREAM H FROM B#D
SELECT * STREAM S FROM A+B
SELECT * STREAM L FROM H&1
SELECT * STREAM R FROM H%1
SELECT * STREAM M FROM S-1/2
SELECT * STREAM T FROM S>?LAG
SELECT * STREAM G FROM B@(1,4)
SELECT * STREAM N FROM MIN(B)
SELECT * STREAM X FROM MAX(B)
SELECT * STREAM U FROM SUMC(B)
SELECT * STREAM V FROM AVG(B)
SELECT B[$] STREAM F[2] FROM B
SELECT MIN(B[0] : 3), B[0] + ?LIM STREAM W FROM B
RULE up ON W WHEN W[0] >= ?HI DO SET ?LIM = ?LIM + 1
RULE flush ON W WHEN W[0] > ?LIM DO DUMP -1 TO 2 RETENTION 3
RULE ping ON T WHEN T[0] > 0 DO SYSTEM 'true'
"""

I, R = "INTEGER", "RATIONAL"
WIDE = [("A_0", I, None), ("A_1", I, None), ("A_2", I, None), ("A_3", "STRING", 3),
        ("B_4", I, None), ("B_5", I, None), ("B_6", I, None), ("B_7", I, None)]
HASHED = [("b", I, None), ("c_0", I, None), ("c_1", I, None), ("c_2", I, None)]

# nazwa -> (delta, tail, origin, plik, timeout, program, pola, okna, reguly); kolejnosc strumieni
# w listingu nie jest czescia kontraktu.
EXPECTED = {
    "A": ("1/2", 0, 0, "a.txt", None, [], [("a", I, None), ("v", I, 2), ("s", "STRING", 3)], [], []),
    "B": ("1", 0, 0, "b.txt", None, [], [("b", I, None), ("c", I, 3)], [], []),
    "D": ("1", 0, 0, "d.fifo", "1/2", [], [("d", I, None), ("e", I, 3)], [], []),
    "F$0": ("1", 0, 0, None, None, ["PUSH_STREAM(B)"], [("F$0_0", I, None)], [], []),
    "F$1": ("1", 0, 0, None, None, ["PUSH_STREAM(B)"], [("F$1_0", I, None)], [], []),
    "G": ("1/4", 3, 3, None, None, ["PUSH_STREAM(B)", "STREAM_AGSE(1,4)"],
          [("B_0", I, None), ("B_1", I, None), ("B_2", I, None), ("B_3", I, None)], [], []),
    "H": ("1/2", 1, 0, None, None, ["PUSH_STREAM(B)", "PUSH_STREAM(D)", "STREAM_HASH"], HASHED, [], []),
    "L": ("1", 1, 0, None, None, ["PUSH_STREAM(H)", "PUSH_VAL(1/1)", "STREAM_DEHASH_DIV"], HASHED, [], []),
    "R": ("1", 0, 0, None, None, ["PUSH_STREAM(H)", "PUSH_VAL(1/1)", "STREAM_DEHASH_MOD"], HASHED, [], []),
    "S": ("1/2", 1, 0, None, None, ["PUSH_STREAM(A)", "PUSH_STREAM(B)", "STREAM_ADD"], WIDE, [], []),
    "M": ("1/2", 1, 0, None, None, ["PUSH_STREAM(S)", "STREAM_SUBTRACT(1/2)"], WIDE, [], []),
    "T": ("1/2", 0, 2, None, None, ["PUSH_STREAM(S)", "STREAM_TIMEMOVE(2)"], WIDE, [],
          [("ping", "SYSTEM", None, None, None, "true", None, ["PUSH_ID(T[0])", "PUSH_VAL(0)", "CMP_GT"], [])]),
    "N": ("1", 0, 0, None, None, ["PUSH_STREAM(B)", "STREAM_MIN"], [("min", R, None)], [], []),
    "X": ("1", 0, 0, None, None, ["PUSH_STREAM(B)", "STREAM_MAX"], [("max", R, None)], [], []),
    "U": ("1", 0, 0, None, None, ["PUSH_STREAM(B)", "STREAM_SUM"], [("sum", R, None)], [], []),
    "V": ("1", 0, 0, None, None, ["PUSH_STREAM(B)", "STREAM_AVG"], [("avg", R, None)], [], []),
    "W": ("1", 0, 2, None, None, ["PUSH_STREAM(B)"], [("W_0", R, None), ("W_1", I, None)],
          [(0, "B", 0, 3, [])],
          [("up", "SET", None, None, None, None, "LIM", ["PUSH_ID(W[0])", "PUSH_VAL(8)", "CMP_GE"],
            ["PUSH_VAR(LIM[0])", "PUSH_VAL(1)", "ADD"]),
           ("flush", "DUMP", -1, 2, 3, None, None, ["PUSH_ID(W[0])", "PUSH_VAR(LIM[0])", "CMP_GT"], [])]),
}
EXPECTED_FIELD_PROGRAMS = {("W", "W_0"): ["WINDOW_MIN(0)"],
                           ("W", "W_1"): ["PUSH_ID(W[0])", "PUSH_VAR(LIM[0])", "ADD"],
                           ("F$1", "F$1_0"): ["PUSH_ID(F$1[1])"]}


def summary(p: plan.Plan) -> dict:
    def strs(tokens):
        return [str(t) for t in tokens]

    return {s.name: (str(s.delta), s.tail, s.origin, s.filename, None if s.timeout is None else str(s.timeout),
                     strs(s.program), [(f.name, f.type, f.size) for f in s.fields],
                     [(w.index, w.source, w.slot, w.rows, strs(w.program)) for w in s.windows],
                     [(r.name, r.action, r.dump_back, r.dump_forward, r.retention, r.command, r.target,
                       strs(r.condition), strs(r.value)) for r in s.rules])
            for s in p.streams}


def field_programs(p: plan.Plan) -> dict:
    return {(s.name, f.name): [str(t) for t in f.program] for s in p.streams for f in s.fields}


@unittest.skipUnless(HAVE_XRETRACTOR, "xretractor not installed")
class ContractTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._tmp = tempfile.TemporaryDirectory()
        cls.rql = os.path.join(cls._tmp.name, "contract.rql")
        with open(cls.rql, "w", encoding="ascii") as fh:
            fh.write(CONTRACT_RQL)
        cls.listing = plan.compile_listing(cls.rql)

    @classmethod
    def tearDownClass(cls):
        cls._tmp.cleanup()

    def test_listing_gives_the_expected_model(self):
        p = plan.load(self.rql)
        self.assertEqual(p.directives, {":STORAGE": "store/"})
        got = summary(p)
        self.assertEqual(sorted(got), sorted(EXPECTED))
        for name, want in EXPECTED.items():
            with self.subTest(stream=name):
                self.assertEqual(got[name], want)
        programs = field_programs(p)
        for key, want in EXPECTED_FIELD_PROGRAMS.items():
            self.assertEqual(programs[key], want, key)

    def test_every_construct_is_covered(self):
        """Zapytanie zawiera kazdy operator notacji (graph.GLYPH) i kazda akcje reguly."""
        p = plan.parse(self.listing)
        ops = {t.op for s in p.streams for t in s.operators}
        self.assertEqual(ops, set(graph.GLYPH))
        self.assertEqual({r.action for s in p.streams for r in s.rules}, {"SET", "DUMP", "SYSTEM"})

    def test_drawing_pipeline_accepts_it(self):
        """Caly lancuch rysunku przechodzi bez bledu; ostrzezenia rozkladu nie sa czescia kontraktu."""
        font = render.Font("IBM Plex Mono", "--font", None)
        scene = state.load(self.rql, cards=True)
        self.assertTrue(render.render(scene, font, False, False, "contract").startswith("<?xml"))
        alpha = layout.load(self.rql, alphabet=True)
        self.assertTrue(render.render(alpha, font, False, False, "contract").startswith("<?xml"))


# Jedna zmiana formatu na rodzaj wiersza listingu: (opis, wzorzec, zamiana). Kazda ma dac PlanError
# albo inny model.
MUTATIONS = [
    ("directive", r"^:STORAGE\t", ":STORE\t"),
    ("stream header delta", r"^A\(1/2\)", "A[1/2]"),
    ("tail attribute", r"\ttail=1\n", "\tlatency=1\n"),
    ("origin attribute", r"\torigin=2\n", "\tstart=2\n"),
    ("timeout attribute", r"\ttimeout=1/2", "\ttimeout 1/2"),
    ("file name", r"\tb\.txt\n", "\tfile=b.txt\n"),
    ("stream program", r"\t:- STREAM_ADD\n", "\t:- ADD_STREAM\n"),
    ("program prefix", r"\t:- PUSH_STREAM\(B\)\n", "\t:= PUSH_STREAM(B)\n"),
    ("operator argument", r"STREAM_AGSE\(1,4\)", "STREAM_AGSE(1;4)"),
    ("field dimension", r"\tv: INTEGER\[2\]\n", "\tv: INTEGER(2)\n"),
    ("string length", r"\ts: STRING\[3\]\n", "\ts: STRING\n"),
    ("field separator", r"\tb: INTEGER\n", "\tb INTEGER\n"),
    ("window group", r"\tWINDOW 0: B\[0\] rows=3\n", "\tWINDOW 0: B[0] width=3\n"),
    ("rule header", r"\tRULE up\n", "\tRULE: up\n"),
    ("set action", r"DO SET \?LIM =", "DO SET LIM ="),
    ("dump action", r"DO DUMP -1 TO 2 RETENTION 3", "DO DUMP -1 TO 2 KEEP 3"),
    ("system action", r"DO SYSTEM 'true'", "DO SYSTEM true"),
    ("field program", r"\t\tWINDOW_MIN\(0\)\n", "\t\tWINDOW_MIN 0\n"),
]


@unittest.skipUnless(HAVE_XRETRACTOR, "xretractor not installed")
class MutationTest(unittest.TestCase):
    """Zmiana formatu jednego wiersza zywego listingu czerwieni kontrakt."""

    @classmethod
    def setUpClass(cls):
        with tempfile.TemporaryDirectory() as tmp:
            rql = os.path.join(tmp, "contract.rql")
            with open(rql, "w", encoding="ascii") as fh:
                fh.write(CONTRACT_RQL)
            cls.listing = plan.compile_listing(rql)

    def test_live_listing_matches(self):
        p = plan.parse(self.listing)
        self.assertEqual(summary(p), EXPECTED)

    def test_each_mutation_breaks_the_contract(self):
        for what, pattern, repl in MUTATIONS:
            with self.subTest(what):
                changed, n = re.subn(pattern, repl, self.listing, count=1, flags=re.M)
                self.assertEqual(n, 1, f"pattern not found in the live listing: {pattern}")
                try:
                    p = plan.parse(changed)
                except plan.PlanError:
                    continue
                self.assertNotEqual((p.directives, summary(p), field_programs(p)),
                                    ({":STORAGE": "store/"}, EXPECTED, field_programs(plan.parse(self.listing))))


if __name__ == "__main__":
    unittest.main()
