"""Polecenie `bin/rql2svg`: wyszukanie modulow, wybor `xretractor` (D43) i wersja Pythona (D44).

Launcher biegnie jako osobny proces tym samym interpreterem co testy, z drzewa zrodel i z prefiksu
tymczasowego w ukladzie instalacji (`bin/` i `share/retractordb/rql2svg/`). Przebiegi z kompilacja
wymagaja `xretractor` i sa pomijane, gdy go nie ma. Kroj podaje test (`--font`), wiec wynik nie
zalezy od fontow hosta.

Numery Dn, Fn, En, sekcji i regul notacji objasnia README.md narzedzia.
"""

from __future__ import annotations

import ast
import glob
import importlib.machinery
import importlib.util
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
TOOL = os.path.dirname(HERE)
LAUNCHER = os.path.join(TOOL, "bin", "rql2svg")
sys.path.insert(0, TOOL)
sys.path.insert(0, HERE)

import plan  # noqa: E402
from test_graph import SECTION_04_RQL  # noqa: E402
from test_plan import HAVE_XRETRACTOR  # noqa: E402

FONT = ["--font", "IBM Plex Mono"]


def load_launcher():
    loader = importlib.machinery.SourceFileLoader("rql2svg_launcher", LAUNCHER)
    spec = importlib.util.spec_from_loader(loader.name, loader)
    mod = importlib.util.module_from_spec(spec)
    loader.exec_module(mod)
    return mod


def xretractor() -> str:
    return plan.xretractor_path()


def install_tree(prefix: str, with_xretractor: bool) -> str:
    """Uklad instalacji w `prefix`: launcher w bin/, moduly w share/retractordb/rql2svg/."""
    bindir = os.path.join(prefix, "bin")
    share = os.path.join(prefix, "share", "retractordb", "rql2svg")
    os.makedirs(bindir)
    os.makedirs(share)
    shutil.copy2(LAUNCHER, bindir)
    for f in glob.glob(os.path.join(TOOL, "*.py")):
        shutil.copy2(f, share)
    if with_xretractor:
        os.symlink(xretractor(), os.path.join(bindir, "xretractor"))
    return os.path.join(bindir, "rql2svg")


def run(launcher: str, args: list[str], cwd: str, env: dict[str, str]) -> subprocess.CompletedProcess:
    return subprocess.run([sys.executable, launcher] + args, cwd=cwd, env=env, capture_output=True, text=True,
                          check=False)


def clean_env(**extra: str) -> dict[str, str]:
    """Srodowisko bez RQL2SVG_XRETRACTOR i z PATH bez `xretractor`."""
    env = {k: v for k, v in os.environ.items() if k != plan.XRETRACTOR_ENV}
    env["PATH"] = os.pathsep.join(p for p in env.get("PATH", "").split(os.pathsep)
                                  if p and not os.path.exists(os.path.join(p, "xretractor")))
    env.update(extra)
    return env


class VersionTest(unittest.TestCase):
    def test_old_python_refused(self):
        launcher = load_launcher()
        with tempfile.TemporaryFile("w+") as err:
            old, sys.stderr = sys.stderr, err
            try:
                code = launcher.main(["-h"], LAUNCHER, (3, 8, 18, "final", 0))
            finally:
                sys.stderr = old
            err.seek(0)
            text = err.read()
        self.assertEqual(code, 2)
        self.assertEqual(text, "rql2svg: error: Python 3.9 or newer required, found 3.8\n")

    def test_launcher_has_no_modern_syntax(self):
        """Odmowa ma dojsc do starszego interpretera: bez f-napisow i adnotacji w launcherze."""
        with open(LAUNCHER, encoding="utf-8") as fh:
            tree = ast.parse(fh.read(), feature_version=(3, 7))
        modern = [type(n).__name__ for n in ast.walk(tree)
                  if isinstance(n, (ast.JoinedStr, ast.AnnAssign, ast.NamedExpr))
                  or (isinstance(n, ast.FunctionDef) and (n.returns is not None
                                                          or any(a.annotation for a in n.args.args)))]
        self.assertEqual(modern, [])


class LocateTest(unittest.TestCase):
    def test_source_tree(self):
        self.assertEqual(load_launcher().module_dir(LAUNCHER), TOOL)

    def test_install_tree_and_symlink(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = install_tree(os.path.join(tmp, "prefix"), with_xretractor=False)
            link = os.path.join(tmp, "elsewhere", "rql2svg")
            os.makedirs(os.path.dirname(link))
            os.symlink(exe, link)
            share = os.path.join(tmp, "prefix", "share", "retractordb", "rql2svg")
            launcher = load_launcher()
            self.assertEqual(launcher.module_dir(exe), share)
            self.assertEqual(launcher.module_dir(link), share)

    def test_missing_modules(self):
        with tempfile.TemporaryDirectory() as tmp:
            os.makedirs(os.path.join(tmp, "bin"))
            lone = os.path.join(tmp, "bin", "rql2svg")
            shutil.copy2(LAUNCHER, lone)
            r = run(lone, ["-h"], tmp, clean_env())
        self.assertEqual(r.returncode, 2)
        self.assertIn("rql2svg modules not found", r.stderr)

    def test_help(self):
        with tempfile.TemporaryDirectory() as tmp:
            r = run(LAUNCHER, ["-h"], tmp, clean_env())
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("--outfile", r.stdout)


@unittest.skipUnless(HAVE_XRETRACTOR, "xretractor not installed")
class RunTest(unittest.TestCase):
    def setUp(self):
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

    def test_stdout_from_source_tree(self):
        r = run(LAUNCHER, [self.rql, "--outfile", "-"] + FONT, self.cwd,
                clean_env(**{plan.XRETRACTOR_ENV: xretractor()}))
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(r.stdout, self.golden())
        self.assertEqual(os.listdir(self.cwd), [])

    def test_sibling_xretractor_in_install_tree(self):
        """D43: bez RQL2SVG_XRETRACTOR i bez `xretractor` w PATH launcher bierze sasiada z bin/."""
        exe = install_tree(os.path.join(self.tmp, "prefix"), with_xretractor=True)
        r = run(exe, [self.rql, "--outfile", "-"] + FONT, self.cwd, clean_env())
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(r.stdout, self.golden())

    def test_no_xretractor_anywhere(self):
        exe = install_tree(os.path.join(self.tmp, "prefix"), with_xretractor=False)
        r = run(exe, [self.rql, "--outfile", "-"] + FONT, self.cwd, clean_env())
        self.assertEqual(r.returncode, 2)
        self.assertEqual(r.stdout, "")
        self.assertIn("xretractor not found", r.stderr)

    def test_environment_wins_over_sibling(self):
        exe = install_tree(os.path.join(self.tmp, "prefix"), with_xretractor=True)
        r = run(exe, [self.rql, "--outfile", "-"] + FONT, self.cwd,
                clean_env(**{plan.XRETRACTOR_ENV: os.path.join(self.tmp, "missing-xretractor")}))
        self.assertEqual(r.returncode, 2)
        self.assertIn("missing-xretractor", r.stderr)


if __name__ == "__main__":
    unittest.main()
