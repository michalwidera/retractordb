"""Etap E6: polecenie zbiorcze `rql2svg.py` i galeria (D6, D37-D41).

Nazwy wynikow, rozwijanie katalogow i odmowy biegna zawsze: zapadaja przed kompilacja, wiec nie
potrzebuja `xretractor`. Rysunki z syntetycznych zapytan (sekcje 04, 06, 08 i 08b) wymagaja
`xretractor` i sa pomijane, gdy go nie ma. Kroj podaje test (atrapa `fc-list`), wiec wyniki nie
zaleza od fontow hosta.

Numery Dn, Fn, En, sekcji i regul notacji objasnia README.md narzedzia.
"""

from __future__ import annotations

import contextlib
import io
import os
import sys
import tempfile
import unittest
import xml.etree.ElementTree as ET
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
TOOL = os.path.dirname(HERE)
sys.path.insert(0, TOOL)
sys.path.insert(0, HERE)

import graph  # noqa: E402
import rql2svg  # noqa: E402
from test_graph import SECTION_04_RQL  # noqa: E402
from test_plan import HAVE_XRETRACTOR  # noqa: E402
from test_render import ALPHABET02B_RQL  # noqa: E402
from test_state import PAGE08_RQL, STATE08_RQL  # noqa: E402

GOLDEN = os.path.join(HERE, "golden")
# Przyklad sekcji 08b notacji (syntetyczny). Wzorzec `state08b_cards.svg` jest rysunkiem sekcji 08b
# na stronie notacji - osadzonym bajtowo, bez wiersza `<?xml ...?>`. Tak samo
# `page08_cards.svg` (F12): rysunek glowny sekcji 08 z listingu PAGE08_RQL, ktory stoi pod nim.
STATE08B_RQL = """\
# przyklad syntetyczny: histereza z licznikiem przelaczen
LET HI = 8
LET LO = 3
LET MAX_N = 4
VAR UP = 0
VAR N = 0
DECLARE a INTEGER STREAM core0, 1 TEXTFILE 'core0.txt'
DECLARE k INTEGER STREAM tick, 16 TEXTFILE 'tick.txt'
SELECT core0[0], ?UP, ?N STREAM str1 FROM core0
SELECT tick[0] STREAM tick_s FROM tick
RULE count ON str1 WHEN str1[0] >= ?HI AND ?UP = 0 DO SET ?N = ?N + 1
RULE rise ON str1 WHEN str1[0] >= ?HI DO SET ?UP = 1
RULE fall ON str1 WHEN str1[0] <= ?LO DO SET ?UP = 0
RULE reset ON tick_s WHEN 1 = 1 DO SET ?N = 0
RULE burst ON str1 WHEN ?N > ?MAX_N DO DUMP -16 TO 0
"""
# Przyklad sekcji 06 notacji (F13); wzorzec `section06_cards.svg` jest rysunkiem sekcji 06 na stronie notacji, osadzonym bajtowo jak `state08b_cards.svg`.
SECTION06_RQL = """\
DECLARE a INTEGER STREAM core0, 1/10 TEXTFILE 'datafile1.dat'
SELECT core0[0] + 1 STREAM str1 FROM core0 > 2
"""
BROKEN_RQL = "DECLARE a INTEGER STREAM A, 1 TEXTFILE 'a.txt'\nSELECT * STREAM B FROM A >>> 2\n"


def plex(cmd: list[str]) -> str | None:
    """Atrapa fontconfig: IBM Plex Mono zainstalowany, o stalej szerokosci."""
    if cmd == ["fc-list", ":", "family"]:
        return "IBM Plex Mono\n"
    return "IBM Plex Mono:spacing=100\n" if cmd[0] == "fc-list" else None


def put(root: str, rel: str, text: str = "") -> str:
    path = os.path.join(root, rel)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8") as fh:
        fh.write(text)
    return path


@contextlib.contextmanager
def chdir(path: str):
    """`contextlib.chdir` z Pythona 3.11; testy maja dzialac od 3.9."""
    old = os.getcwd()
    os.chdir(path)
    try:
        yield
    finally:
        os.chdir(old)


def run(argv: list[str], cwd: str, fonts=plex) -> tuple[int, str, str]:
    out, err = io.StringIO(), io.StringIO()
    with chdir(cwd), contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
        code = rql2svg.main(argv, fonts)
    return code, out.getvalue(), err.getvalue()


def snapshot(d: str) -> dict[str, bytes]:
    out = {}
    for root, _, names in os.walk(d):
        for n in names:
            p = os.path.join(root, n)
            with open(p, "rb") as fh:
                out[os.path.relpath(p, d)] = fh.read()
    return out


class NamesTest(unittest.TestCase):
    """D6: `<rodzina>_<plik>.svg`; D38: sciezka zrodla od katalogu nadrzednego rodziny."""

    def test_corpus_like_family(self):
        self.assertEqual(rql2svg.output_name("zbior/uc90/rql/query_let.rql"), "uc90_query_let.svg")
        self.assertEqual(rql2svg.output_name("/x/zbior-b/uc91/rql/query.rql"), "uc91_query.svg")

    def test_nearest_family_wins(self):
        self.assertEqual(rql2svg.output_name("/a/uc01/b/uc02/rql/q.rql"), "uc02_q.svg")

    def test_without_family_the_containing_directory(self):
        self.assertEqual(rql2svg.output_name("/tmp/demo/plan.rql"), "demo_plan.svg")
        self.assertEqual(rql2svg.output_name("/a/ucx/plan.rql"), "ucx_plan.svg")
        self.assertEqual(rql2svg.output_name("/a/uc/plan.rql"), "uc_plan.svg")
        self.assertEqual(rql2svg.output_name("/a/uc/rql/plan.rql"), "rql_plan.svg")
        self.assertEqual(rql2svg.output_name("/a/ucx/rql/plan.rql"), "rql_plan.svg")

    def test_source_label(self):
        self.assertEqual(rql2svg.source_label("/r/zbior/uc90/rql/query_let.rql"), "zbior/uc90/rql/query_let.rql")
        self.assertEqual(rql2svg.source_label("/tmp/demo/plan.rql"), "tmp/demo/plan.rql")
        self.assertEqual(rql2svg.source_label("/uc01/q.rql"), "uc01/q.rql")


class InputsTest(unittest.TestCase):
    """D39: katalogi rozwijane rekurencyjnie i sortowane, duplikaty raz, katalog pusty to odmowa."""

    def test_directory_sorted_and_recursive(self):
        with tempfile.TemporaryDirectory() as tmp:
            b = put(tmp, "uc02/rql/query.rql")
            a2 = put(tmp, "uc01/rql/query_let.rql")
            a1 = put(tmp, "uc01/rql/query.rql")
            put(tmp, "uc01/rql/notes.txt")
            self.assertEqual(rql2svg.expand([tmp]), [a1, a2, b])

    def test_directory_order_does_not_depend_on_creation(self):
        # Tyle plikow, ze kolejnosc os.walk zgodna z posortowana przez przypadek jest nieprawdopodobna.
        names = [f"uc{f:02d}/rql/q{k:02d}.rql" for f in (7, 3, 9, 1, 5) for k in (13, 2, 11, 5, 8, 1)]
        with tempfile.TemporaryDirectory() as tmp:
            paths = [put(tmp, n) for n in names]
            self.assertEqual(rql2svg.expand([tmp]), sorted(paths))

    def test_arguments_keep_their_order(self):
        with tempfile.TemporaryDirectory() as tmp:
            a = put(tmp, "uc01/q.rql")
            b = put(tmp, "uc02/q.rql")
            self.assertEqual(rql2svg.expand([b, a]), [b, a])

    def test_duplicates_once(self):
        with tempfile.TemporaryDirectory() as tmp:
            a = put(tmp, "uc01/q.rql")
            same = os.path.join(tmp, "uc01", ".", "q.rql")
            self.assertEqual(rql2svg.expand([a, tmp, same]), [a])

    def test_empty_directory_refused(self):
        with tempfile.TemporaryDirectory() as tmp:
            put(tmp, "uc01/readme.txt")
            with self.assertRaisesRegex(rql2svg.Refusal, "no \\*.rql"):
                rql2svg.expand([tmp])

    def test_missing_input_refused(self):
        with tempfile.TemporaryDirectory() as tmp:
            with self.assertRaisesRegex(rql2svg.Refusal, "no such file"):
                rql2svg.expand([os.path.join(tmp, "nope.rql")])


class RefusalTest(unittest.TestCase):
    """D6, D38, D39: odmowa przed kompilacja (state.load nie jest wolany) i bez zadnego zapisu."""

    def refused(self, argv_of, pattern: str) -> None:
        with tempfile.TemporaryDirectory() as src, tempfile.TemporaryDirectory() as cwd:
            put(cwd, "uc01_q.svg", "old")
            argv = argv_of(src)
            with mock.patch.object(rql2svg.state, "load", side_effect=AssertionError("compiled")):
                code, out, err = run(argv, cwd)
            self.assertEqual(code, 2, err)
            self.assertRegex(err, "refused: .*" + pattern)
            self.assertEqual(out, "")
            self.assertEqual(snapshot(cwd), {"uc01_q.svg": b"old"})

    def test_outfile_with_two_inputs(self):
        self.refused(lambda s: [put(s, "uc01/q.rql"), put(s, "uc02/q.rql"), "--outfile", "x.svg"],
                     "--outfile needs exactly one input file, got 2")

    def test_outfile_with_directory_of_two(self):
        def argv(s):
            put(s, "uc01/q.rql")
            put(s, "uc02/q.rql")
            return [s, "--outfile", "x.svg"]
        self.refused(argv, "got 2")

    def test_name_collision(self):
        def argv(s):
            return [put(s, "a/uc01/rql/q.rql"), put(s, "b/uc01/q.rql")]
        self.refused(argv, "same output name: uc01_q.svg <- .*a/uc01/rql/q.rql, .*b/uc01/q.rql")

    def test_index_with_outfile(self):
        self.refused(lambda s: [put(s, "uc01/q.rql"), "--outfile", "x.svg", "--index"], "--index cannot")

    def test_stdout_with_two_inputs(self):
        self.refused(lambda s: [put(s, "uc01/q.rql"), put(s, "uc02/q.rql"), "--outfile", "-"],
                     "--outfile needs exactly one input file, got 2")

    def test_stdout_with_index(self):
        self.refused(lambda s: [put(s, "uc01/q.rql"), "--outfile", "-", "--index"], "--index cannot")

    def test_empty_directory(self):
        self.refused(lambda s: [os.path.dirname(put(s, "uc01/readme.txt"))], "no \\*.rql")

    def test_missing_file(self):
        self.refused(lambda s: [put(s, "uc01/q.rql"), os.path.join(s, "missing.rql")], "no such file")

    def test_alphabet_with_cards_refused(self):
        self.refused(lambda s: [put(s, "uc01/q.rql"), "--alphabet", "--cards"],
                     "--alphabet cannot be combined with --cards")


class CommandTest(unittest.TestCase):
    """D48: wersja z pliku VERSION i nazwa polecenia `rql2svg` w usage i komunikatach."""

    def version_line(self) -> str:
        out = io.StringIO()
        with contextlib.redirect_stdout(out), self.assertRaises(SystemExit) as stop:
            rql2svg.main(["--version"], plex)
        self.assertEqual(stop.exception.code, 0)
        return out.getvalue()

    def test_version_from_repository(self):
        with open(os.path.join(os.path.dirname(os.path.dirname(TOOL)), "VERSION"), encoding="utf-8") as fh:
            expected = fh.read().strip()
        self.assertRegex(expected, r"^\d+\.\d+\.\d+$")
        self.assertEqual(self.version_line(), f"rql2svg {expected}\n")

    def test_version_from_bundle(self):
        """W binarce plik lezy w katalogu rozpakowania (`sys._MEIPASS`), nie w repozytorium."""
        with tempfile.TemporaryDirectory() as bundle:
            put(bundle, "VERSION", "9.8.7\n")
            with mock.patch.object(sys, "_MEIPASS", bundle, create=True):
                self.assertEqual(self.version_line(), "rql2svg 9.8.7\n")

    def test_version_unknown_without_file(self):
        with tempfile.TemporaryDirectory() as bundle, mock.patch.object(sys, "_MEIPASS", bundle, create=True):
            self.assertEqual(self.version_line(), "rql2svg unknown\n")

    def test_usage_names_the_command(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out), self.assertRaises(SystemExit):
            rql2svg.main(["-h"], plex)
        self.assertTrue(out.getvalue().startswith("usage: rql2svg ["), out.getvalue())
        self.assertIn("--version", out.getvalue())

    def test_messages_name_the_command(self):
        with tempfile.TemporaryDirectory() as src, tempfile.TemporaryDirectory() as cwd:
            code, _, err = run([put(src, "uc01/q.rql"), "--outfile", "x.svg", "--index"], cwd)
            self.assertEqual(code, 2)
            self.assertTrue(err.startswith("rql2svg: refused: "), err)
            with mock.patch.object(rql2svg.state, "load", side_effect=rql2svg.plan.PlanError("broken")):
                code, _, err = run([put(src, "uc01/q.rql")], cwd)
            self.assertEqual(code, 2)
            self.assertIn("rql2svg: font 'IBM Plex Mono' (fc-list)\n", err)
            self.assertTrue(err.endswith("rql2svg: nothing written\n"), err)
            self.assertNotIn("rql2svg.py", err)


@unittest.skipUnless(HAVE_XRETRACTOR, "xretractor not installed")
class DrawTest(unittest.TestCase):
    """Rysunki syntetycznych zapytan: zapis, D37, D38, D40, powtarzalnosc."""

    def setUp(self):
        self._src = tempfile.TemporaryDirectory()
        self.src = self._src.name
        self.s04 = put(self.src, "uc90/rql/section04.rql", SECTION_04_RQL)
        self.s08 = put(self.src, "uc90/rql/state08.rql", STATE08_RQL)
        self.s08b = put(self.src, "uc90/rql/state08b.rql", STATE08B_RQL)
        # Poza katalogiem uc90, zeby nie zmieniac zawartosci katalogu w test_writes_and_matches_golden.
        self.p08 = put(self.src, "page/uc90/rql/page08.rql", PAGE08_RQL)
        self.a02b = put(self.src, "alpha/uc90/rql/alphabet02b.rql", ALPHABET02B_RQL)
        self.s06 = put(self.src, "s06/uc90/rql/section06.rql", SECTION06_RQL)

    def tearDown(self):
        self._src.cleanup()

    def golden(self, name: str, variant: str = "") -> bytes:
        """Wzorzec E4/E5 z tytulem rownym nazwie wyniku (D40), jedyna roznica wobec `render.py`."""
        with open(os.path.join(GOLDEN, f"{name}{variant}.svg"), "rb") as fh:
            data = fh.read()
        data = data.replace(f'aria-label="{name}"'.encode(), f'aria-label="uc90_{name}"'.encode())
        return data.replace(f"<title>{name}</title>".encode(), f"<title>uc90_{name}</title>".encode())

    def test_writes_and_matches_golden(self):
        with tempfile.TemporaryDirectory() as cwd:
            code, out, err = run([os.path.join(self.src, "uc90"), "--index"], cwd)
            self.assertEqual(code, 0, err)
            self.assertEqual(out.split(), ["uc90_section04.svg", "uc90_state08.svg", "uc90_state08b.svg",
                                           "index.html"])
            self.assertIn("font 'IBM Plex Mono' (fc-list)", err)
            got = snapshot(cwd)
        self.assertEqual(sorted(got), ["index.html", "uc90_section04.svg", "uc90_state08.svg", "uc90_state08b.svg"])
        for name in ("section04", "state08", "state08b"):
            self.assertEqual(got[f"uc90_{name}.svg"], self.golden(name))

    def test_variants_match_golden(self):
        cases = [("section04", "_invert", ["--invert"]), ("section04", "_mono", ["--mono"]),
                 ("section04", "_alphabet", ["--alphabet"]),
                 ("section04", "_alphabet_invert", ["--alphabet", "--invert"]),
                 ("section04", "_alphabet_mono", ["--alphabet", "--mono"]),
                 ("state08", "_invert", ["--invert"]), ("state08", "_mono", ["--mono"]),
                 ("state08", "_cards", ["--cards"]), ("state08", "_cards_invert", ["--cards", "--invert"]),
                 ("state08", "_cards_mono", ["--cards", "--mono"]), ("state08b", "_cards", ["--cards"]),
                 ("state08b", "_alphabet", ["--alphabet"]), ("page08", "_cards", ["--cards"]),
                 ("alphabet02b", "", ["--alphabet"]), ("section06", "_cards", ["--cards"])]
        source = {"section04": self.s04, "state08": self.s08, "state08b": self.s08b, "page08": self.p08,
                  "alphabet02b": self.a02b, "section06": self.s06}
        for name, variant, flags in cases:
            with self.subTest(name + variant), tempfile.TemporaryDirectory() as cwd:
                code, _, err = run([source[name]] + flags, cwd)
                self.assertEqual(code, 0, err)
                self.assertEqual(snapshot(cwd)[f"uc90_{name}.svg"], self.golden(name, variant))

    def test_font_reaches_svg(self):
        with tempfile.TemporaryDirectory() as cwd:
            code, _, err = run([self.s04, "--font", "DejaVu Sans Mono", "--index"], cwd)
            self.assertEqual(code, 0, err)
            self.assertIn("font 'DejaVu Sans Mono' (--font)", err)
            got = snapshot(cwd)
        self.assertIn(b"font-family=\"'DejaVu Sans Mono', monospace\"", got["uc90_section04.svg"])
        self.assertIn(b"flags: --font 'DejaVu Sans Mono'</p>", got["index.html"])

    def test_outfile(self):
        with tempfile.TemporaryDirectory() as cwd:
            os.mkdir(os.path.join(cwd, "sub"))
            code, out, err = run([self.s04, "--outfile", "sub/x.svg"], cwd)
            self.assertEqual(code, 0, err)
            self.assertEqual(out.split(), ["sub/x.svg"])
            got = snapshot(cwd)
        self.assertEqual(list(got), [os.path.join("sub", "x.svg")])
        self.assertIn(b"<title>uc90_section04</title>", got[os.path.join("sub", "x.svg")])

    def test_outfile_stdout(self):
        """D42: `--outfile -` daje na stdout sam SVG (ten sam co plik), w cwd nic nie powstaje."""
        with tempfile.TemporaryDirectory() as cwd:
            code, out, err = run([self.s04, "--outfile", "-"], cwd)
            self.assertEqual(code, 0, err)
            self.assertEqual(snapshot(cwd), {})
        self.assertEqual(out.encode("ascii"), self.golden("section04"))
        self.assertIn("font 'IBM Plex Mono' (fc-list)", err)

    def test_outfile_stdout_variants(self):
        with tempfile.TemporaryDirectory() as cwd:
            code, out, err = run([self.s08, "--outfile", "-", "--cards", "--mono"], cwd)
            self.assertEqual(code, 0, err)
        self.assertEqual(out.encode("ascii"), self.golden("state08", "_cards_mono"))

    def test_outfile_stdout_warnings(self):
        finding = graph.Finding("01", "F", "synthetic warning")
        with tempfile.TemporaryDirectory() as cwd:
            with mock.patch.object(rql2svg.graph, "check", return_value=[finding]):
                code, out, err = run([self.s04, "--outfile", "-"], cwd)
            self.assertEqual(snapshot(cwd), {})
        self.assertEqual(code, 1)
        self.assertIn(f"{self.s04}: [01] F: synthetic warning", err)
        self.assertTrue(out.startswith("<?xml"))

    def test_outfile_stdout_error_prints_nothing(self):
        bad = put(self.src, "uc91/rql/broken.rql", BROKEN_RQL)
        with tempfile.TemporaryDirectory() as cwd:
            code, out, err = run([bad, "--outfile", "-"], cwd)
            self.assertEqual(snapshot(cwd), {})
        self.assertEqual(code, 2)
        self.assertEqual(out, "")
        self.assertIn("nothing written", err)

    def test_rerun_is_byte_identical(self):
        with tempfile.TemporaryDirectory() as one, tempfile.TemporaryDirectory() as two:
            argv = [os.path.join(self.src, "uc90"), "--index", "--cards"]
            self.assertEqual(run(argv, one)[0], 0)
            first = snapshot(one)
            self.assertEqual(run(argv, one)[0], 0)
            self.assertEqual(snapshot(one), first)
            self.assertEqual(run(argv, two)[0], 0)
            self.assertEqual(snapshot(two), first)

    def test_one_bad_input_writes_nothing(self):
        bad = put(self.src, "uc91/rql/broken.rql", BROKEN_RQL)
        with tempfile.TemporaryDirectory() as cwd:
            put(cwd, "uc90_section04.svg", "old")
            code, out, err = run([self.s04, bad, "--index"], cwd)
            self.assertEqual(code, 2)
            self.assertIn(f"{bad}: error:", err)
            self.assertIn("nothing written", err)
            self.assertEqual(out, "")
            self.assertEqual(snapshot(cwd), {"uc90_section04.svg": b"old"})

    def test_warnings_still_written(self):
        finding = graph.Finding("01", "F", "synthetic warning")
        with tempfile.TemporaryDirectory() as cwd:
            with mock.patch.object(rql2svg.graph, "check", return_value=[finding]):
                code, out, err = run([self.s04, "--index"], cwd)
            self.assertEqual(code, 1)
            self.assertIn(f"{self.s04}: [01] F: synthetic warning", err)
            got = snapshot(cwd)
        self.assertEqual(sorted(got), ["index.html", "uc90_section04.svg"])
        self.assertIn(b'<p class="warn">[01] F: synthetic warning</p>', got["index.html"])
        self.assertIn(b"(1 warnings)", got["index.html"])

    def test_bad_font_writes_nothing(self):
        with tempfile.TemporaryDirectory() as cwd:
            code, _, err = run([self.s04, "--font", "x'y"], cwd)
            self.assertEqual(code, 2)
            self.assertIn("cannot be written to SVG", err)
            self.assertEqual(snapshot(cwd), {})

    def test_gallery(self):
        with tempfile.TemporaryDirectory() as cwd:
            code, _, err = run([self.s04, self.s08, "--index", "--cards"], cwd)
            self.assertEqual(code, 0, err)
            html = snapshot(cwd)["index.html"].decode("ascii")
        self.assertNotIn(self.src, html)
        self.assertNotIn(cwd, html)
        self.assertIn("<p>2 plans; flags: --cards</p>", html)
        self.assertIn('<img src="uc90_section04.svg" alt="uc90_section04">', html)
        self.assertIn('<img src="uc90_state08.svg" alt="uc90_state08">', html)
        self.assertLess(html.index('id="uc90_section04"'), html.index('id="uc90_state08"'))
        self.assertIn(f"<p>{os.path.basename(self.src)}/uc90/rql/section04.rql</p>", html)
        # Tekst zrodla w <pre> z nowymi liniami doslownie i znakami specjalnymi jako encje.
        self.assertIn("<pre>DECLARE b INTEGER STREAM B, 1/2 TEXTFILE 'b.txt'\n", html)
        self.assertIn("SELECT * STREAM F FROM ((B#D)+A)&gt;2\n</pre>", html)
        self.assertIn("WHEN str1[0] &gt; ?prog", html)
        self.assertNotIn("<h2>index.html</h2>", html)

    def test_svg_and_gallery_are_xml_and_ascii(self):
        with tempfile.TemporaryDirectory() as cwd:
            self.assertEqual(run([self.s04, self.s08, "--index"], cwd)[0], 0)
            for name, data in snapshot(cwd).items():
                data.decode("ascii")
                if name.endswith(".svg"):
                    ET.fromstring(data)

    def test_alphabet_mode_and_gallery(self):
        with tempfile.TemporaryDirectory() as one, tempfile.TemporaryDirectory() as two:
            argv = [self.s04, self.s08b, "--alphabet", "--index"]
            code, out, err = run(argv, one)
            self.assertEqual(code, 0, err)
            self.assertEqual(out.split(), ["uc90_section04.svg", "uc90_state08b.svg", "index.html"])
            first = snapshot(one)
            self.assertEqual(run(argv, two)[0], 0)
            self.assertEqual(snapshot(two), first)
        self.assertIn(b"<p>2 plans; flags: --alphabet</p>", first["index.html"])
        for name in ("uc90_section04.svg", "uc90_state08b.svg"):
            data = first[name]
            data.decode("ascii")
            ET.fromstring(data)
            self.assertIn(b'stroke-linecap="round"', data)
            self.assertIn(b'class="out"', data)
            for absent in (b'class="bus"', b'class="romb"', b'class="origin"', b'class="tail"', b'class="port"'):
                self.assertNotIn(absent, data, name)


if __name__ == "__main__":
    unittest.main()
