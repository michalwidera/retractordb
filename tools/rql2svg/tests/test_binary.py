"""Zbudowana binarka `rql2svg` (D46): polecenie tak, jak dostaje je uzytkownik.

Sciezke binarki podaje RQL2SVG_BINARY (ctest `rql2svg_binary`, rejestrowany przy RDB_RQL2SVG=ON).
Bez tej zmiennej test jest pomijany, a wskazany i nieistniejacy plik jest bledem. Sprawdza tylko
zachowanie polecenia: logike rysunku pokrywaja testy modulow, ktore biegna na zrodlach.

Numery Dn objasnia README.md narzedzia.
"""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
TOOL = os.path.dirname(HERE)
sys.path.insert(0, TOOL)
sys.path.insert(0, HERE)

import plan  # noqa: E402
from test_graph import SECTION_04_RQL  # noqa: E402
from test_launcher import FONT, clean_env  # noqa: E402
from test_plan import HAVE_XRETRACTOR  # noqa: E402

BINARY_ENV = "RQL2SVG_BINARY"
BINARY = os.environ.get(BINARY_ENV)


def run(exe: str, args: list[str], cwd: str, env: dict[str, str]) -> subprocess.CompletedProcess:
    return subprocess.run([exe] + args, cwd=cwd, env=env, capture_output=True, text=True, check=False)


@unittest.skipUnless(BINARY, BINARY_ENV + " not set")
class BinaryTest(unittest.TestCase):
    def setUp(self):
        self.assertTrue(os.path.isfile(BINARY) and os.access(BINARY, os.X_OK), BINARY)
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = self._tmp.name
        self.rql = os.path.join(self.tmp, "src", "section04.rql")
        os.makedirs(os.path.dirname(self.rql))
        with open(self.rql, "w", encoding="utf-8") as fh:
            fh.write(SECTION_04_RQL)
        self.cwd = os.path.join(self.tmp, "cwd")
        os.makedirs(self.cwd)

    def tearDown(self):
        self._tmp.cleanup()

    def golden(self) -> str:
        with open(os.path.join(HERE, "golden", "section04.svg"), encoding="ascii") as fh:
            data = fh.read()
        return data.replace('aria-label="section04"', 'aria-label="src_section04"').replace(
            "<title>section04</title>", "<title>src_section04</title>")

    def prefix(self, name: str, with_xretractor: bool) -> str:
        """Prefiks instalacji `name` z kopia binarki w bin/ (i dowiazaniem do `xretractor`)."""
        bindir = os.path.join(self.tmp, name, "bin")
        os.makedirs(bindir)
        exe = os.path.join(bindir, "rql2svg")
        shutil.copy2(BINARY, exe)
        if with_xretractor:
            os.symlink(plan.xretractor_path(), os.path.join(bindir, "xretractor"))
        return exe

    def test_help(self):
        r = run(BINARY, ["-h"], self.cwd, clean_env())
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("--outfile", r.stdout)

    def test_version(self):
        """D48: wersja z VERSION wbudowanego w binarke - takze w kopii poza drzewem zrodel."""
        with open(os.path.join(os.path.dirname(os.path.dirname(TOOL)), "VERSION"), encoding="utf-8") as fh:
            expected = "rql2svg " + fh.read().strip() + "\n"
        for exe in (BINARY, self.prefix("copy", with_xretractor=False)):
            r = run(exe, ["--version"], self.cwd, clean_env())
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertEqual(r.stdout, expected)

    def test_no_xretractor_anywhere(self):
        exe = self.prefix("lone", with_xretractor=False)
        r = run(exe, [self.rql, "--outfile", "-"] + FONT, self.cwd, clean_env())
        self.assertEqual(r.returncode, 2)
        self.assertEqual(r.stdout, "")
        self.assertIn("xretractor not found", r.stderr)

    @unittest.skipUnless(HAVE_XRETRACTOR, "xretractor not installed")
    def test_stdout_equals_golden(self):
        r = run(BINARY, [self.rql, "--outfile", "-"] + FONT, self.cwd,
                clean_env(**{plan.XRETRACTOR_ENV: plan.xretractor_path()}))
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(r.stdout, self.golden())
        self.assertEqual(os.listdir(self.cwd), [])

    @unittest.skipUnless(HAVE_XRETRACTOR, "xretractor not installed")
    def test_sibling_xretractor_through_symlink(self):
        """D43: kotwica to rzeczywista sciezka binarki, wiec dowiazanie z innego prefiksu (uklad
        instalatora ze strony: <prefiks>/bin/rql2svg -> versions/<wersja>/bin/rql2svg) prowadzi do
        `xretractor` obok prawdziwego pliku, a nie obok dowiazania."""
        exe = self.prefix("versions", with_xretractor=True)
        link_dir = os.path.join(self.tmp, "prefix", "bin")
        os.makedirs(link_dir)
        link = os.path.join(link_dir, "rql2svg")
        os.symlink(exe, link)
        r = run(link, [self.rql, "--outfile", "-"] + FONT, self.cwd, clean_env())
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(r.stdout, self.golden())

    @unittest.skipUnless(HAVE_XRETRACTOR, "xretractor not installed")
    def test_pythonpath_ignored(self):
        """Moduly pochodza z binarki: obce `plan.py` i `rql2svg.py` w PYTHONPATH niczego nie zmieniaja."""
        fake = os.path.join(self.tmp, "fake")
        os.makedirs(fake)
        for name in ("plan.py", "rql2svg.py"):
            with open(os.path.join(fake, name), "w", encoding="utf-8") as fh:
                fh.write("raise SystemExit('foreign module loaded')\n")
        r = run(BINARY, [self.rql, "--outfile", "-"] + FONT, self.cwd,
                clean_env(PYTHONPATH=fake, **{plan.XRETRACTOR_ENV: plan.xretractor_path()}))
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(r.stdout, self.golden())

    @unittest.skipUnless(HAVE_XRETRACTOR, "xretractor not installed")
    def test_child_environment(self):
        """D47: `xretractor` dostaje LD_LIBRARY_PATH sprzed startu binarki, bez katalogu
        rozpakowania z bibliotekami dolaczonymi do binarki."""
        seen = os.path.join(self.tmp, "seen")
        wrapper = os.path.join(self.tmp, "xretractor-wrapper")
        with open(wrapper, "w", encoding="utf-8") as fh:
            fh.write('#!/bin/sh\nprintf "%%s" "${LD_LIBRARY_PATH-<unset>}" > "%s"\nexec "%s" "$@"\n'
                     % (seen, plan.xretractor_path()))
        os.chmod(wrapper, 0o755)
        for given, expected in ((None, "<unset>"), (self.tmp, self.tmp)):
            env = clean_env(**{plan.XRETRACTOR_ENV: wrapper})
            env.pop("LD_LIBRARY_PATH", None)
            if given is not None:
                env["LD_LIBRARY_PATH"] = given
            r = run(BINARY, [self.rql, "--outfile", "-"] + FONT, self.cwd, env)
            self.assertEqual(r.returncode, 0, r.stderr)
            with open(seen, encoding="utf-8") as fh:
                self.assertEqual(fh.read(), expected)


if __name__ == "__main__":
    unittest.main()
