"""Etap E5a: warstwa stanu - szyna, komorki VAR, tabliczka LET, romby RULE na
listwach, linie DO SET i akcje zewnetrzne (sekcje 08 i 08b, D24-D29).

Testy na tekscie listingu biegna zawsze. Kompilacja przykladow wymaga `xretractor`
(`RQL2SVG_XRETRACTOR` albo `PATH`; ctest wskazuje program z buildu) i jest pomijana, gdy go nie ma.
Listingi przykladow syntetycznych to wyjscie `xretractor -c` (silnik 8f99da95). STATE08 to przyklad z sekcji 08
w wersji, ktora silnik kompiluje (F11), z drugim blokiem jak w 08b.

Numery Dn, Fn, En, sekcji i regul notacji objasnia README.md narzedzia.
"""

from __future__ import annotations

import copy
import os
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
TOOL = os.path.dirname(HERE)
sys.path.insert(0, TOOL)
sys.path.insert(0, HERE)

import graph  # noqa: E402
import layout  # noqa: E402
import state  # noqa: E402
from test_graph import SECTION_04, SECTION_04_RQL, make  # noqa: E402
from test_layout import FAMILY_REVERSED, FAMILY_RQL, FAN, FAN_RQL  # noqa: E402
from test_plan import HAVE_XRETRACTOR  # noqa: E402

STATE08_RQL = """\
LET prog = 100
VAR lim = 2
DECLARE a INTEGER STREAM core0, 1 TEXTFILE 'core0.txt'
DECLARE k INTEGER STREAM tick, 4 TEXTFILE 'tick.txt'
SELECT core0[0], ?lim STREAM str1 FROM core0>2
SELECT tick[0] STREAM tick_s FROM tick
RULE alarm ON str1 WHEN str1[0] > ?prog DO DUMP -1 TO 1
RULE raise ON str1 WHEN str1[0] > ?prog DO SET ?lim = 4
RULE clear ON tick_s WHEN 1 = 1 DO SET ?lim = 2
"""

STATE08 = """\
core0(1/1)\tcore0.txt
\ta: INTEGER
str1(1/1)\torigin=2
\t:- PUSH_STREAM(core0)
\t:- STREAM_TIMEMOVE(2)
\tstr1_0: INTEGER
\t\tPUSH_ID(str1[0])
\tstr1_1: INTEGER
\t\tPUSH_VAR(lim[0])
\tRULE alarm
\t\tPUSH_ID(str1[0])
\t\tPUSH_VAL(100)
\t\tCMP_GT
\t\tDO DUMP -1 TO 1
\tRULE raise
\t\tPUSH_ID(str1[0])
\t\tPUSH_VAL(100)
\t\tCMP_GT
\t\tDO SET ?lim =
\t\tPUSH_VAL(4)
tick(4/1)\ttick.txt
\tk: INTEGER
tick_s(4/1)
\t:- PUSH_STREAM(tick)
\ttick_s_0: INTEGER
\t\tPUSH_ID(tick_s[0])
\tRULE clear
\t\tPUSH_VAL(1)
\t\tDO SET ?lim =
\t\tPUSH_VAL(2)
"""

MULTI_RQL = """\
VAR n = 0
DECLARE a INTEGER STREAM core0, 1 TEXTFILE 'core0.txt'
SELECT core0[0] STREAM s1 FROM core0
SELECT s1[0] STREAM s2 FROM s1>1
RULE r1 ON s1 WHEN s1[0] > 1 DO DUMP -1 TO 1
RULE r2 ON s1 WHEN s1[0] > 2 DO DUMP -2 TO 2
RULE r3 ON s2 WHEN s2[0] > 3 DO SET ?n = 1
RULE r4 ON s1 WHEN s1[0] > 4 DO SET ?n = 0
"""

MULTI = """\
core0(1/1)\tcore0.txt
\ta: INTEGER
s1(1/1)
\t:- PUSH_STREAM(core0)
\ts1_0: INTEGER
\t\tPUSH_ID(s1[0])
\tRULE r1
\t\tPUSH_ID(s1[0])
\t\tPUSH_VAL(1)
\t\tCMP_GT
\t\tDO DUMP -1 TO 1
\tRULE r2
\t\tPUSH_ID(s1[0])
\t\tPUSH_VAL(2)
\t\tCMP_GT
\t\tDO DUMP -2 TO 2
\tRULE r4
\t\tPUSH_ID(s1[0])
\t\tPUSH_VAL(4)
\t\tCMP_GT
\t\tDO SET ?n =
\t\tPUSH_VAL(0)
s2(1/1)\torigin=1
\t:- PUSH_STREAM(s1)
\t:- STREAM_TIMEMOVE(1)
\ts2_0: INTEGER
\t\tPUSH_ID(s2[0])
\tRULE r3
\t\tPUSH_ID(s2[0])
\t\tPUSH_VAL(3)
\t\tCMP_GT
\t\tDO SET ?n =
\t\tPUSH_VAL(1)
"""

NOBUS_RQL = """\
LET lim = 5
DECLARE a INTEGER STREAM core0, 1 TEXTFILE 'core0.txt'
SELECT core0[0] STREAM s1 FROM core0
RULE r1 ON s1 WHEN s1[0] > ?lim DO DUMP -1 TO 1
"""

NOBUS = """\
core0(1/1)\tcore0.txt
\ta: INTEGER
s1(1/1)
\t:- PUSH_STREAM(core0)
\ts1_0: INTEGER
\t\tPUSH_ID(s1[0])
\tRULE r1
\t\tPUSH_ID(s1[0])
\t\tPUSH_VAL(5)
\t\tCMP_GT
\t\tDO DUMP -1 TO 1
"""


def arrange(listing: str, rql: str, cards: bool = False) -> state.State:
    return state.arrange(layout.layout(make(listing, rql)), cards)


def findings(st: state.State) -> list[graph.Finding]:
    return graph.check(st.graph) + layout.check(st.layout) + state.check(st)


def center(i: state.Item) -> tuple[int, int]:
    return i.x + i.w // 2, i.y + i.h // 2


def right_edge(st: state.State, skip: str = "") -> int:
    """Najdalszy prawy brzeg rysunku poza elementami rodzaju `skip`."""
    xs = [st.layout.width - layout.MARGIN] + [i.x + i.w for i in st.items if i.kind not in (skip, "letrow")]
    xs += [x for ln in st.lines for x, _ in ln.points]
    return max(xs)


class State08Test(unittest.TestCase):
    """Przyklad z sekcji 08 (F11) z drugim blokiem: szyna jako os rysunku (08b, D26)."""

    @classmethod
    def setUpClass(cls):
        cls.st = arrange(STATE08, STATE08_RQL)

    def test_no_findings_and_no_collisions(self):
        self.assertEqual(findings(self.st), [])
        self.assertEqual(state.collisions(self.st), [])

    def test_blocks_on_both_sides_of_the_bus(self):
        st = self.st
        self.assertEqual(st.sides, {0: state.BELOW, 1: state.ABOVE})
        bus = st.bus
        self.assertEqual((bus.text, bus.h), ("VAR", state.BUS_H))
        self.assertGreater(st.layout.centers["b:str1"][1], bus.y + bus.h)
        self.assertLess(st.layout.centers["b:tick_s"][1], bus.y)
        self.assertEqual(st.layout.shifts[0][0], 0)  # jeden blok po kazdej stronie: bez przesuniecia w bok

    def test_rail_order_set_before_external(self):
        """D25: na listwie str1 najpierw raise (2, DO SET), potem alarm (1, DO DUMP)."""
        st = self.st
        raise_, alarm = st.items_of("romb", "raise")[0], st.items_of("romb", "alarm")[0]
        self.assertLess(raise_.x, alarm.x)
        self.assertEqual((raise_.text, alarm.text, st.items_of("romb", "clear")[0].text), ("2", "1", "3"))
        rail = st.lines_of("rail", "b:str1")[0]
        cx, cy = st.layout.centers["b:str1"]
        self.assertEqual(rail.points[0], (cx, cy - layout.RING))  # z pierscienia w gore (strona szyny)
        self.assertEqual(rail.points[1][0], cx)
        self.assertEqual(rail.points[2], (alarm.x, center(alarm)[1]))  # do lewego wierzcholka ostatniego rombu
        self.assertEqual(center(raise_)[1], rail.points[1][1])

    def test_last_external_points_right(self):
        st = self.st
        alarm = st.items_of("romb", "alarm")[0]
        ext = st.lines_of("external", "alarm")[0]
        cx, cy = center(alarm)
        self.assertEqual(ext.head, "solid")
        self.assertEqual(ext.points[0], (cx + state.ROMB, cy))
        self.assertEqual(ext.points[-1][1], cy)
        self.assertGreater(ext.points[-1][0], ext.points[0][0])
        label = st.items_of("action", "alarm")[0]
        self.assertEqual(label.text, "DUMP \u22121 TO 1")
        self.assertLess(label.y + label.h, cy)  # nad linia: strona szyny

    def test_set_lines_into_the_cell(self):
        st = self.st
        cell = st.items_of("cell", "lim")[0]
        self.assertEqual(cell.text, "lim = 2")
        bus = st.bus
        self.assertTrue(bus.y <= cell.y and cell.y + cell.h <= bus.y + bus.h)
        up = st.lines_of("set", "raise")[0]
        down = st.lines_of("set", "clear")[0]
        rb = st.items_of("romb", "raise")[0]
        self.assertEqual(up.points[0], (center(rb)[0], rb.y))  # gorny wierzcholek, strona szyny
        self.assertEqual(up.points[-1][1], cell.y + cell.h)
        self.assertEqual(down.points[-1][1], cell.y)
        for ln in (up, down):
            self.assertEqual((ln.head, ln.target), ("open", "lim"))
            for p, q in zip(ln.points, ln.points[1:]):
                self.assertTrue(p[0] == q[0] or p[1] == q[1], ln.points)  # tylko pion i poziom

    def test_names_on_the_track_side(self):
        st = self.st
        for rule, ring in (("raise", "b:str1"), ("clear", "b:tick_s")):
            rb, name = st.items_of("romb", rule)[0], st.items_of("name", rule)[0]
            ring_y = st.layout.centers[ring][1]
            if ring_y > rb.y:
                self.assertGreaterEqual(name.y, rb.y + rb.h)
            else:
                self.assertLessEqual(name.y + name.h, rb.y)

    def test_label_leaves_the_rail_side(self):
        """D29: podpis tick_s stal pod pierscieniem, po stronie listwy; przechodzi nad pierscien."""
        st = self.st
        for sid, above in (("b:tick_s", True), ("b:str1", False)):
            m = st.layout.marks_of(sid, "label")[0]
            cy = st.layout.centers[sid][1]
            self.assertEqual(m.y + m.h <= cy, above, sid)

    def test_let_table_right_of_everything(self):
        st = self.st
        lets = st.items_of("lets")[0]
        self.assertEqual([i.text for i in st.items_of("letrow")], ["prog = 100"])
        self.assertGreater(lets.x, right_edge(st, "lets"))
        self.assertEqual(lets.y, st.bus.y)

    def test_grid_and_integers(self):
        st = self.st
        for i in st.items:
            if i.kind in ("romb", "cell", "bus", "lets"):
                self.assertEqual((i.x % 2, i.y % 2), (0, 0), i)
        for ln in st.lines:
            for x, y in ln.points:
                self.assertIsInstance(x, int)
                self.assertIsInstance(y, int)

    def test_deterministic(self):
        self.assertEqual(state.describe(arrange(STATE08, STATE08_RQL)), state.describe(self.st))

    @unittest.skipUnless(HAVE_XRETRACTOR, "xretractor not installed")
    def test_compiled_example(self):
        for listing, rql in ((STATE08, STATE08_RQL), (MULTI, MULTI_RQL), (NOBUS, NOBUS_RQL)):
            with tempfile.TemporaryDirectory() as tmp:
                path = os.path.join(tmp, "q.rql")
                with open(path, "w", encoding="utf-8") as fh:
                    fh.write(rql)
                self.assertEqual(state.describe(state.load(path)), state.describe(arrange(listing, rql)))


class EmptyStateTest(unittest.TestCase):
    def test_plan_without_rules_is_unchanged(self):
        lay = layout.layout(make(SECTION_04, SECTION_04_RQL))
        st = state.arrange(lay)
        self.assertIs(st.layout, lay)
        self.assertEqual((st.items, st.lines, st.width, st.height), ([], [], lay.width, lay.height))
        self.assertEqual(state.check(st), [])


class MultiTest(unittest.TestCase):
    """Przypadek rzadki: dwa strumienie ON w jednym bloku i dwie akcje zewnetrzne na jednej listwie."""

    @classmethod
    def setUpClass(cls):
        cls.st = arrange(MULTI, MULTI_RQL)

    def test_no_findings(self):
        self.assertEqual(findings(self.st), [])
        self.assertEqual(state.collisions(self.st), [])

    def test_two_rails_in_one_block(self):
        st = self.st
        near = st.lines_of("rail", "b:s2")[0]
        far = st.lines_of("rail", "b:s1")[0]
        self.assertEqual(near.points[1][1] - far.points[1][1], state.LEVEL)  # s2 blizej bloku
        r3 = st.items_of("romb", "r3")[0]
        self.assertTrue(all(i.x > r3.x for i in st.items if i.kind == "romb" and i.owner != "r3"))

    def test_earlier_external_points_to_the_bus(self):
        st = self.st
        r1, r2 = st.lines_of("external", "r1")[0], st.lines_of("external", "r2")[0]
        self.assertEqual(r1.points[0][0], r1.points[-1][0])  # pionowo
        self.assertLess(r1.points[-1][1], r1.points[0][1])  # w strone szyny (w gore)
        self.assertEqual(r2.points[0][1], r2.points[-1][1])  # ostatnia: poziomo w prawo
        self.assertEqual([i.owner for i in sorted(st.items_of("romb"), key=lambda i: (i.y, i.x))
                          if i.y == st.items_of("romb", "r4")[0].y], ["r4", "r1", "r2"])

    def test_stub_action_clears_solid_arrowhead(self):
        ln = self.st.lines_of("external", "r1")[0]
        act = self.st.items_of("action", "r1")[0]
        self.assertFalse(state._hit(state.head_box(ln), state._box(act)))

    def test_three_external_rules_with_long_labels_do_not_collide(self):
        rql = (
            "VAR n = 0\n"
            "LET VERY_LONG_BEFORE_CONST = 10\n"
            "LET VERY_LONG_AFTER_CONST = 20\n"
            "DECLARE a INTEGER STREAM s, 1 TEXTFILE 's.txt'\n"
            "SELECT s[0] STREAM s1 FROM s\n"
            "RULE r1 ON s1 WHEN s1[0] > 1 DO DUMP -?VERY_LONG_BEFORE_CONST TO ?VERY_LONG_AFTER_CONST\n"
            "RULE r2 ON s1 WHEN s1[0] > 2 DO DUMP -?VERY_LONG_BEFORE_CONST TO ?VERY_LONG_AFTER_CONST\n"
            "RULE r3 ON s1 WHEN s1[0] > 3 DO DUMP -1 TO 1\n"
        )
        lst = (
            "s(1/1)\ts.txt\n\ta: INTEGER\n"
            "s1(1/1)\n\t:- PUSH_STREAM(s)\n\ts1_0: INTEGER\n\t\tPUSH_ID(s1[0])\n"
            "\tRULE r1\n\t\tPUSH_ID(s1[0])\n\t\tPUSH_VAL(1)\n\t\tCMP_GT\n\t\tDO DUMP -10 TO 20\n"
            "\tRULE r2\n\t\tPUSH_ID(s1[0])\n\t\tPUSH_VAL(2)\n\t\tCMP_GT\n\t\tDO DUMP -10 TO 20\n"
            "\tRULE r3\n\t\tPUSH_ID(s1[0])\n\t\tPUSH_VAL(3)\n\t\tCMP_GT\n\t\tDO DUMP -1 TO 1\n"
        )
        st = arrange(lst, rql)
        self.assertEqual(findings(st), [])
        self.assertEqual(state.collisions(st), [])

    def test_negative_let_dump_label_has_no_double_minus(self):
        rql = (
            "LET BACK = -1\n"
            "DECLARE a INTEGER STREAM core0, 1 TEXTFILE 'core0.txt'\n"
            "SELECT core0[0] STREAM s1 FROM core0\n"
            "RULE r1 ON s1 WHEN s1[0] > 0 DO DUMP ?BACK TO 0\n"
        )
        lst = (
            "core0(1/1)\tcore0.txt\n\ta: INTEGER\n"
            "s1(1/1)\n\t:- PUSH_STREAM(core0)\n\ts1_0: INTEGER\n\t\tPUSH_ID(s1[0])\n"
            "\tRULE r1\n\t\tPUSH_ID(s1[0])\n\t\tPUSH_VAL(0)\n\t\tCMP_GT\n\t\tDO DUMP -1 TO 0\n"
        )
        st = arrange(lst, rql)
        self.assertEqual(findings(st), [])
        self.assertEqual(st.items_of("action", "r1")[0].text, "DUMP BACK TO 0")
        st_neg = arrange(lst.replace("DO DUMP -1 TO 0", "DO DUMP 1 TO 0"),
                         rql.replace("DO DUMP ?BACK TO 0", "DO DUMP -?BACK TO 0"))
        self.assertEqual(findings(st_neg), [])
        self.assertEqual(st_neg.items_of("action", "r1")[0].text, "DUMP \u2212BACK TO 0")


class EntriesTest(unittest.TestCase):
    """D27: wlot linii DO SET nie stoi na pionie rombu innej reguly; gdy sie nie miesci, komorka
    jest zgloszona do poszerzenia."""

    def rombs(self, xs: dict[str, int]):
        rule = graph.RuleSign("r", "s", None, 1, "SET")
        return {name: (state._Romb(rule, x, state.BAND), 0) for name, x in xs.items()}

    def test_entry_avoids_a_foreign_post(self):
        # b chce wlotu na prawym skraju komorki (340), a tam stoi pion rombu c (336).
        rombs = self.rombs({"a": 152, "b": 400, "c": 336})
        entries, crowded = state._entries({"V": (200, 320)}, {"V": ["a", "b"]}, rombs, {0: state.BELOW})
        self.assertEqual(crowded, ["V"])
        entries, crowded = state._entries({"V": (232, 384)}, {"V": ["a", "b"]}, rombs, {0: state.BELOW})
        self.assertEqual(crowded, [])
        self.assertEqual(entries["a"], 152)
        self.assertGreaterEqual(abs(entries["b"] - 336), 2 * state.GRID)

    def test_entries_keep_their_gap(self):
        rombs = self.rombs({"a": 100, "b": 228, "c": 356})
        entries, crowded = state._entries({"V": (232, 400)}, {"V": ["a", "b", "c"]}, rombs, {0: state.BELOW})
        self.assertEqual(crowded, [])
        xs = [entries[r] for r in "abc"]
        self.assertEqual(xs, sorted(xs))
        self.assertTrue(all(q - p >= state.ENTRY_GAP for p, q in zip(xs, xs[1:])))


class IndependentBlocksTest(unittest.TestCase):
    """D15, D26: dodatkowy strumien bez odbiorcow tworzy osobny blok."""

    def with_source(self, listing, rql, cards):
        return arrange(listing + "core2(3/10)\tsensor_c.txt\n\te: INTEGER\n",
                       rql + "DECLARE e INTEGER STREAM core2, 3/10 TEXTFILE 'sensor_c.txt'\n", cards)

    def test_without_bus_blocks_stack_at_the_same_x(self):
        for listing, rql, first in ((SECTION_04, SECTION_04_RQL, "e:B"), (NOBUS, NOBUS_RQL, "e:core0")):
            for cards in (False, True):
                with self.subTest(first=first, cards=cards):
                    st = self.with_source(listing, rql, cards)
                    x, y = st.layout.centers["e:core2"]
                    self.assertEqual(x, st.layout.centers[first][0])
                    self.assertGreater(y, st.layout.blocks[0].bottom)
                    self.assertEqual(findings(st), [])
                    self.assertEqual(state.collisions(st), [])

    def test_with_bus_third_block_sits_to_the_right_of_the_first(self):
        st = self.with_source(STATE08, STATE08_RQL, cards=True)
        self.assertEqual(st.sides[2], st.sides[0])
        self.assertGreater(st.layout.centers["e:core2"][0], st.layout.centers["s:str1"][0])
        self.assertEqual(findings(st), [])
        self.assertEqual(state.collisions(st), [])


class NoBusTest(unittest.TestCase):
    """Bez VAR nie ma szyny; romb wisi nad pierscieniem, jedna regula ma `?` (08)."""

    def test_no_bus(self):
        st = arrange(NOBUS, NOBUS_RQL)
        self.assertIsNone(st.bus)
        self.assertEqual(findings(st), [])
        self.assertEqual(state.collisions(st), [])
        rb = st.items_of("romb", "r1")[0]
        self.assertEqual(rb.text, "?")
        self.assertLess(rb.y + rb.h, st.layout.centers["b:s1"][1])
        self.assertEqual(st.items_of("lets")[0].y, layout.MARGIN)
        self.assertEqual(st.items_of("action", "r1")[0].text, "DUMP \u22121 TO 1")


class BrokenStateTest(unittest.TestCase):
    """Kazda kontrola E5a zglasza celowo zepsuty rozklad warstwy stanu."""

    def setUp(self):
        self.st = copy.deepcopy(arrange(STATE08, STATE08_RQL))

    def rules(self) -> set[str]:
        return {f.rule for f in state.check(self.st)}

    def replace(self, kind: str, owner: str, **kw) -> None:
        for k, i in enumerate(self.st.items):
            if i.kind == kind and i.owner == owner:
                self.st.items[k] = state.Item(**{**i.__dict__, **kw})
                return
        raise KeyError((kind, owner))

    def test_09_line_crosses_a_track(self):
        ln = self.st.lines_of("set", "raise")[0]
        y = self.st.layout.centers["b:str1"][1]
        x = ln.points[0][0]
        ln.points = [(x, y + 40), (x, y - 40)] + ln.points[1:]
        self.assertIn("09", self.rules())

    def test_09_line_through_a_foreign_item(self):
        ln = self.st.lines_of("set", "clear")[0]
        name = self.st.items_of("name", "raise")[0]  # element innej reguly
        ln.points = [(name.x + name.w // 2, name.y - 8), (name.x + name.w // 2, name.y + name.h + 8)] + ln.points[1:]
        self.assertIn("09", self.rules())

    def test_09_lines_run_together(self):
        self.st.lines.append(copy.deepcopy(self.st.lines_of("set", "raise")[0]))
        found = state.check(self.st)
        self.assertTrue(any(f.rule == "09" and "runs along" in f.message for f in found), found)

    def test_09_diamond_off_the_bus_side(self):
        rb = self.st.items_of("romb", "raise")[0]
        self.replace("romb", "raise", y=rb.y + 400)
        self.assertIn("09", self.rules())

    def test_10_var_without_cell(self):
        self.st.items = [i for i in self.st.items if i.kind != "cell"]
        self.assertIn("10", self.rules())

    def test_10_cell_off_the_bus(self):
        cell = self.st.items_of("cell", "lim")[0]
        self.replace("cell", "lim", y=cell.y - 200)
        self.assertIn("10", self.rules())

    def test_10_let_row_missing(self):
        self.st.items = [i for i in self.st.items if i.kind != "letrow"]
        self.assertIn("10", self.rules())

    def test_11_set_without_line(self):
        self.st.lines = [ln for ln in self.st.lines if ln.owner != "clear"]
        self.assertIn("11", self.rules())

    def test_11_set_line_misses_the_cell(self):
        ln = self.st.lines_of("set", "raise")[0]
        x, y = ln.points[-1]
        ln.points[-1] = (x, y + 8)
        self.assertIn("11", self.rules())

    def test_11_external_without_solid_head(self):
        self.st.lines_of("external", "alarm")[0].head = "open"
        self.assertIn("11", self.rules())

    def test_12_wrong_number(self):
        self.replace("romb", "raise", text="1")
        self.assertIn("12", self.rules())

    def test_collision(self):
        alarm = self.st.items_of("name", "alarm")[0]
        self.replace("name", "raise", x=alarm.x)
        self.assertNotEqual(state.collisions(self.st), [])

    def test_head_collision_detected(self):
        st = copy.deepcopy(arrange(MULTI, MULTI_RQL))
        ln = st.lines_of("external", "r1")[0]
        hb = state.head_box(ln)
        for k, i in enumerate(st.items):
            if i.kind == "action" and i.owner == "r1":
                st.items[k] = state.Item(**{**i.__dict__, "x": hb[0], "y": hb[1]})
                break
        self.assertIn(("head:r1", "action:r1"), state.collisions(st))


# --- karty (etap E5b; D30, D31, D33-D35) ------------------------------------------------------


def card_rows(st: state.State, owner: str) -> list[str]:
    """Wiersze karty jako tekst: odcinki i plakietki wiersza zlaczone wedlug x."""
    rows: dict[int, list[state.Item]] = {}
    for i in st.items:
        if i.parent == owner and i.kind in ("cardtext",) + state.CHIP_KINDS:
            rows.setdefault(i.y + i.h // 2, []).append(i)
    return [" ".join(i.text for i in sorted(r, key=lambda i: i.x)) for _, r in sorted(rows.items())]


def on_grid(test: unittest.TestCase, st: state.State) -> None:
    for i in st.items:
        if i.kind in state.CARD_KINDS:
            test.assertEqual((i.x % 8, i.y % 8, i.w % 16, i.h % 8), (0, 0, 0, 0), i)


class Cards08Test(unittest.TestCase):
    """Przyklad z sekcji 08 (F11) z kartami: karty pol po stronie przeciwnej do szyny, karty regul pod
    nazwami (D31), plakietki `?NAZWA` w wierszach (D30, D33)."""

    @classmethod
    def setUpClass(cls):
        cls.st = arrange(STATE08, STATE08_RQL, cards=True)

    def test_no_findings_and_no_collisions(self):
        self.assertEqual(findings(self.st), [])
        self.assertEqual(state.collisions(self.st), [])
        on_grid(self, self.st)

    def test_field_cards(self):
        self.assertEqual(sorted(i.owner for i in self.st.items_of("card")), ["fields:str1", "fields:tick_s"])
        self.assertEqual(card_rows(self.st, "fields:str1"), ["core0[0]", "?lim"])
        self.assertEqual(card_rows(self.st, "fields:tick_s"), ["tick[0]"])
        heads = {i.parent: i.text for i in self.st.items_of("cardname")}
        deltas = {i.parent: i.text for i in self.st.items_of("carddelta")}
        self.assertEqual(heads, {"fields:str1": "str1", "fields:tick_s": "tick_s"})
        self.assertEqual(deltas, {"fields:str1": "\u0394 = 1", "fields:tick_s": "\u0394 = 4"})
        (chip,) = [i for i in self.st.items_of("varchip", "lim") if i.parent == "fields:str1"]
        self.assertEqual((chip.text, chip.h), ("?lim", state.CHIP_H))
        self.assertEqual(sorted(i.parent for i in self.st.items_of("varchip", "lim")),
                         ["fields:str1", "rule:clear", "rule:raise"])

    def test_cards_opposite_the_bus(self):
        """str1 pod szyna: karta pod blokiem; tick_s nad szyna: karta nad blokiem (D31, 08b)."""
        bus = self.st.bus
        lay = self.st.layout
        (low,) = self.st.items_of("card", "fields:str1")
        (high,) = self.st.items_of("card", "fields:tick_s")
        self.assertGreater(low.y, bus.y + bus.h)
        self.assertGreater(low.y, max(lay.centers[s][1] + layout.RING for s in lay.blocks[0].signs))
        self.assertLess(high.y + high.h, min(lay.centers[s][1] - layout.RING for s in lay.blocks[1].signs))
        for c in (low, high):
            self.assertTrue(c.x + state.STEM_EDGE <= lay.centers["b:" + c.owner.split(":")[1]][0]
                            <= c.x + c.w - state.STEM_EDGE)

    def test_stems_and_labels_left_of_them(self):
        """D35: trzonek od pierscienia do krawedzi karty, podpis po stronie karty na lewo od trzonka."""
        lay = self.st.layout
        for sid, owner in (("b:str1", "fields:str1"), ("b:tick_s", "fields:tick_s")):
            (ln,) = self.st.lines_of("cardstem", sid)
            (card,) = self.st.items_of("card", owner)
            cx, cy = lay.centers[sid]
            self.assertEqual(ln.target, owner)
            self.assertEqual(ln.points[0], (cx, cy + layout.RING) if card.y > cy else (cx, cy - layout.RING))
            self.assertEqual(ln.points[-1], (cx, card.y) if card.y > cy else (cx, card.y + card.h))
            (label,) = lay.marks_of(sid, "label")
            self.assertEqual(label.x + label.w, cx - state.LABEL_GAP)

    def test_rule_cards_under_names(self):
        lay = self.st.layout
        rows = {
            "alarm": ["WHEN str1[0] > ?prog", "DO DUMP -1 TO 1"],
            "raise": ["WHEN str1[0] > ?prog", "DO SET ?lim = 4"],
            "clear": ["WHEN 1 = 1", "DO SET ?lim = 2"],
        }
        for rule, want in rows.items():
            with self.subTest(rule=rule):
                (card,) = self.st.items_of("rulecard", "rule:" + rule)
                (name,) = self.st.items_of("name", rule)
                (rb,) = self.st.items_of("romb", rule)
                self.assertEqual(card_rows(self.st, "rule:" + rule), want)
                self.assertEqual(card.x + card.w // 2, rb.x + rb.w // 2)
                ring = lay.centers[next(r.sign for r in self.st.graph.rules if r.name == rule)][1]
                if ring > rb.y:  # blok pod szyna: nazwa i karta miedzy rombem a torem
                    self.assertGreaterEqual(card.y, name.y + name.h + state.LABEL_GAP)
                    self.assertLess(card.y + card.h, ring - layout.RING)
                else:
                    self.assertLessEqual(card.y + card.h, name.y - state.LABEL_GAP)
                    self.assertGreater(card.y, ring + layout.RING)
        self.assertEqual({i.parent for i in self.st.items_of("letchip", "prog")}, {"rule:alarm", "rule:raise"})

    def test_without_cards_nothing_changes(self):
        plain = arrange(STATE08, STATE08_RQL)
        self.assertEqual(state.describe(arrange(STATE08, STATE08_RQL, cards=False)), state.describe(plain))
        self.assertFalse(any(i.kind in state.CARD_KINDS for i in plain.items))
        self.assertEqual(plain.lines_of("cardstem"), [])

    def test_deterministic(self):
        self.assertEqual(state.describe(arrange(STATE08, STATE08_RQL, cards=True)), state.describe(self.st))


class CardsExamplesTest(unittest.TestCase):
    """Karty na przykladach syntetycznych E2-E5a: bez ostrzezen, bez kolizji, na siatce."""

    def test_examples(self):
        for name, (listing, rql) in {"section04": (SECTION_04, SECTION_04_RQL), "family": (FAMILY_REVERSED, FAMILY_RQL),
                                     "fan": (FAN, FAN_RQL), "multi": (MULTI, MULTI_RQL),
                                     "nobus": (NOBUS, NOBUS_RQL)}.items():
            with self.subTest(example=name):
                st = arrange(listing, rql, cards=True)
                self.assertEqual(findings(st), [])
                self.assertEqual(state.collisions(st), [])
                on_grid(self, st)
                self.assertEqual(len(st.items_of("card")), len(st.graph.text.selections))
                self.assertEqual(len(st.items_of("rulecard")), len(st.graph.rules))

    def test_plan_without_rules_gets_cards(self):
        st = arrange(SECTION_04, SECTION_04_RQL, cards=True)
        self.assertEqual(card_rows(st, "fields:F"), ["*"])
        self.assertEqual(len(st.lines_of("cardstem", "b:F")), 1)
        self.assertIsNone(st.bus)

    def test_family_has_one_card_without_stem(self):
        """D31: rodzina ma jedna karte z naglowkiem `x[0..N-1]`; trzonek do X[0] przecialby X[1], wiec
        karte wiaze naglowek."""
        st = arrange(FAMILY_REVERSED, FAMILY_RQL, cards=True)
        (card,) = st.items_of("card")
        self.assertEqual(card.owner, "fields:X")
        self.assertEqual([i.text for i in st.items_of("cardname")], ["X[0..2]"])
        self.assertEqual(card_rows(st, "fields:X"), ["A[$]"])
        self.assertEqual(st.lines_of("cardstem"), [])
        x0 = next(s.id for s in st.graph.signs if s.family and s.family.index == 0)
        self.assertEqual(card.x + card.w // 2, st.layout.centers[x0][0])

    def test_no_bus_cards_under_the_block(self):
        st = arrange(NOBUS, NOBUS_RQL, cards=True)
        (card,) = st.items_of("card")
        (rb,) = st.items_of("romb")
        self.assertGreater(card.y, st.layout.centers["b:s1"][1] + layout.RING)
        self.assertLess(rb.y, st.layout.centers["b:s1"][1])


class StemPlacementTest(unittest.TestCase):
    """Trzonek tylko wtedy, gdy x pierscienia lezy w karcie i korytarz oraz miejsce na podpis sa wolne."""

    def setUp(self):
        self.lay = layout.layout(make(FAMILY_REVERSED, FAMILY_RQL))
        self.block = self.lay.blocks[0]
        self.ids = sorted((s.id for s in self.lay.graph.signs if s.family), key=lambda s: self.lay.centers[s][1])

    def card(self, owner: str, sid: str) -> state._Card:
        return state._card(owner, sid, (owner, "\u0394 = 1"), ["a, b"])

    def test_shifted_card_loses_its_stem(self):
        """D33: dwie karty przy jednym x; druga przesunieta w prawo nie ma juz pierscienia nad soba."""
        top, bottom = self.card("fields:a", self.ids[-1]), self.card("fields:b", self.ids[-1])
        state._place_field_cards(self.lay, [top, bottom])
        self.assertEqual(bottom.x, top.x + top.w + state.CARD_SPACE)
        state._stems(self.lay, [top, bottom], self.block, True)
        self.assertEqual((top.stem, bottom.stem), (True, False))

    def test_blocked_corridor(self):
        c = self.card("fields:a", self.ids[0])
        state._place_field_cards(self.lay, [c])
        state._stems(self.lay, [c], self.block, True)
        self.assertFalse(c.stem)

    def test_label_without_room_on_the_left_keeps_its_place(self):
        """D35: gdy na lewo od trzonka nie ma miejsca, karta nie ma trzonka, a podpis zostaje."""
        sid = self.ids[-1]
        cx, cy = self.lay.centers[sid]
        (label,) = self.lay.marks_of(sid, "label")
        self.lay.marks.append(layout.Mark("label", "intruder", cx - 80, label.y, 70, label.h, "x", 16))
        c = self.card("fields:a", sid)
        state._place_field_cards(self.lay, [c])
        marks = state._stems(self.lay, [c], self.block, True)
        self.assertFalse(c.stem)
        self.assertIn(label, marks)


class BrokenCardsTest(unittest.TestCase):
    """Kazda kontrola kart (E5b) zglasza celowo zepsuty rozklad."""

    def setUp(self):
        self.st = copy.deepcopy(arrange(STATE08, STATE08_RQL, cards=True))

    def found(self) -> list[graph.Finding]:
        return state.check(self.st)

    def replace(self, which: str, whose: str, inside: str = "", **kw) -> None:
        """Pierwszy element rodzaju `which` i wlasciciela `whose` (w karcie `inside`) z polami `kw`."""
        for k, i in enumerate(self.st.items):
            if i.kind == which and i.owner == whose and (not inside or i.parent == inside):
                self.st.items[k] = state.Item(**{**i.__dict__, **kw})
                return
        raise KeyError((which, whose, inside))

    def assert_10(self, words: str) -> None:
        found = self.found()
        self.assertTrue(any(f.rule == "10" and words in f.message for f in found), found)

    def test_var_badge_drawn_as_let(self):
        self.replace("varchip", "lim", kind="letchip")
        self.assert_10("its declaration needs varchip")

    def test_let_badge_drawn_as_var(self):
        self.replace("letchip", "prog", kind="varchip")
        self.assert_10("its declaration needs letchip")

    def test_badge_without_declaration(self):
        self.replace("varchip", "lim", owner="nope", kind="chip")
        self.assert_10("names no VAR or LET")

    def test_badge_without_cell(self):
        self.st.items = [i for i in self.st.items if i.kind != "cell"]
        self.assert_10("has no VAR cell")

    def test_badge_without_let_row(self):
        self.st.items = [i for i in self.st.items if i.kind != "letrow"]
        self.assert_10("has no LET row")

    def test_missing_field_card(self):
        self.st.items = [i for i in self.st.items if not (i.kind == "card" and i.owner == "fields:str1")]
        self.assert_10("field cards")

    def test_missing_header(self):
        self.st.items = [i for i in self.st.items if not (i.kind == "cardname" and i.parent == "fields:str1")]
        self.assert_10("no header")

    def test_stem_misses_the_card(self):
        ln = self.st.lines_of("cardstem", "b:str1")[0]
        x, y = ln.points[-1]
        ln.points[-1] = (x, y - 8)
        self.assert_10("stem does not join")

    def test_stem_off_the_ring(self):
        ln = self.st.lines_of("cardstem", "b:str1")[0]
        ln.points = [(x + 400, y) for x, y in ln.points]
        self.assert_10("stem does not join")

    def test_stem_too_close_to_the_card_edge(self):
        """D33: trzonek wchodzi w karte najblizej STEM_EDGE od jej bocznej krawedzi."""
        cx = self.st.layout.centers["b:str1"][0]
        self.replace("card", "fields:str1", x=cx - 8)
        self.assert_10("stem does not join")

    def test_missing_rule_card(self):
        self.st.items = [i for i in self.st.items if i.kind != "rulecard" or i.owner != "rule:raise"]
        self.assert_10("no rule card")

    def test_09_stem_crosses_a_track(self):
        ln = self.st.lines_of("cardstem", "b:str1")[0]
        y = self.st.layout.centers["b:str1"][1]
        x = self.st.layout.centers["b:str1"][0] - 60
        ln.points = [(x, y - 40), (x, y + 40)]
        found = self.found()
        self.assertTrue(any(f.rule == "09" and "stem line" in f.message for f in found), found)

    def test_09_set_line_through_a_card(self):
        card = self.st.items_of("rulecard", "rule:alarm")[0]
        ln = self.st.lines_of("set", "raise")[0]
        ln.points = [(card.x + card.w // 2, card.y - 8), (card.x + card.w // 2, card.y + card.h + 8)] + ln.points[1:]
        found = self.found()
        self.assertTrue(any(f.rule == "09" and "rule:alarm" in f.message for f in found), found)

    def test_cards_overlap(self):
        other = self.st.items_of("rulecard", "rule:alarm")[0]
        self.replace("rulecard", "rule:raise", x=other.x + 8)
        self.assertIn(("rulecard:rule:raise", "rulecard:rule:alarm"),
                      [tuple(sorted(p, reverse=True)) for p in state.collisions(self.st)])

    def test_text_out_of_its_card(self):
        self.replace("varchip", "lim", "fields:str1", x=self.st.items_of("card", "fields:str1")[0].x - 40)
        self.assertTrue(any(a == "varchip:lim" for a, _ in state.collisions(self.st)))


# Przyklad z sekcji 08 notacji (D36), slowo w slowo ze
# strony notacji; listing to wyjscie `xretractor -c` (silnik 806a2cce).
PAGE08_RQL = """\
LET prog = 100
LET lag = 2
VAR lim = 2
DECLARE a INTEGER STREAM core0, 1 TEXTFILE 'core0.txt'
SELECT core0[0], ?lim STREAM str1 \\
  FROM core0 > ?lag
RULE raise ON str1 \\
  WHEN str1[0] > ?prog \\
  DO SET ?lim = 4
RULE alarm ON str1 \\
  WHEN str1[0] > ?prog \\
  DO DUMP -1 TO 0
"""

PAGE08 = """\
core0(1/1)\tcore0.txt
\ta: INTEGER
str1(1/1)\torigin=2
\t:- PUSH_STREAM(core0)
\t:- STREAM_TIMEMOVE(2)
\tstr1_0: INTEGER
\t\tPUSH_ID(str1[0])
\tstr1_1: INTEGER
\t\tPUSH_VAR(lim[0])
\tRULE raise
\t\tPUSH_ID(str1[0])
\t\tPUSH_VAL(100)
\t\tCMP_GT
\t\tDO SET ?lim =
\t\tPUSH_VAL(4)
\tRULE alarm
\t\tPUSH_ID(str1[0])
\t\tPUSH_VAL(100)
\t\tCMP_GT
\t\tDO DUMP -1 TO 0
"""


class Page08Test(unittest.TestCase):
    """Regresja wobec opublikowanej sekcji 08 (F11, D36): to, co strona rysuje, narzedzie rysuje tak samo
    - plakietka `m = lag` pod `>`, dwie reguly jako dwa romby na jednej listwie (SET przed DUMP, numery
    w kolejnosci tekstu), linia SET do komorki `lim`, `?lim` w karcie pol `str1`."""

    @classmethod
    def setUpClass(cls):
        cls.st = arrange(PAGE08, PAGE08_RQL)
        cls.cards = arrange(PAGE08, PAGE08_RQL, cards=True)

    def test_no_findings_and_no_collisions(self):
        for st in (self.st, self.cards):
            self.assertEqual(findings(st), [])
            self.assertEqual(state.collisions(st), [])

    def test_badge_names_the_let(self):
        (badge,) = self.st.layout.marks_of("o:str1", "badge")
        self.assertEqual(badge.text, "m = lag")
        self.assertEqual([i.text for i in self.st.items_of("letrow")], ["prog = 100", "lag = 2"])

    def test_two_rules_on_one_rail(self):
        st = self.st
        raise_, alarm = st.items_of("romb", "raise")[0], st.items_of("romb", "alarm")[0]
        self.assertEqual((raise_.text, alarm.text), ("1", "2"))
        self.assertLess(raise_.x, alarm.x)
        self.assertEqual(len(st.lines_of("rail", "b:str1")), 1)
        self.assertEqual(st.items_of("cell", "lim")[0].text, "lim = 2")
        (up,) = st.lines_of("set", "raise")
        self.assertEqual((up.head, up.target), ("open", "lim"))
        self.assertEqual(st.lines_of("set", "alarm"), [])
        (ext,) = st.lines_of("external", "alarm")
        self.assertEqual(ext.head, "solid")
        self.assertEqual(st.lines_of("external", "raise"), [])
        self.assertEqual(st.items_of("action", "alarm")[0].text, "DUMP \u22121 TO 0")

    def test_field_card_reads_the_var(self):
        self.assertEqual(card_rows(self.cards, "fields:str1"), ["core0[0]", "?lim"])
        self.assertEqual(card_rows(self.cards, "rule:raise"), ["WHEN str1[0] > ?prog", "DO SET ?lim = 4"])
        self.assertEqual(card_rows(self.cards, "rule:alarm"), ["WHEN str1[0] > ?prog", "DO DUMP -1 TO 0"])

    @unittest.skipUnless(HAVE_XRETRACTOR, "xretractor not installed")
    def test_compiled_example(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "q.rql")
            with open(path, "w", encoding="utf-8") as fh:
                fh.write(PAGE08_RQL)
            self.assertEqual(state.describe(state.load(path)), state.describe(self.st))


if __name__ == "__main__":
    unittest.main()
