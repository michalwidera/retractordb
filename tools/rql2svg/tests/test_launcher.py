"""Launcher `bin/rql2svg` uruchamiany z drzewa zrodel: wyszukanie modulow, wybor `xretractor` (D43),
wersja Pythona (D44) i srodowisko procesow potomnych binarki (D47).

Launcher biegnie jako osobny proces tym samym interpreterem co testy, z drzewa zrodel i z jego kopii
w katalogu tymczasowym (`bin/rql2svg` i moduly pietro wyzej). Zbudowana binarke sprawdza
test_binary.py. Przebiegi z kompilacja wymagaja `xretractor` i sa pomijane, gdy go nie ma. Kroj
podaje test (`--font`), wiec wynik nie zalezy od fontow hosta.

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


def source_copy(prefix: str, with_xretractor: bool) -> str:
    """Kopia drzewa narzedzia w `prefix`: launcher w bin/, moduly w `prefix`."""
    bindir = os.path.join(prefix, "bin")
    os.makedirs(bindir)
    shutil.copy2(LAUNCHER, bindir)
    for f in glob.glob(os.path.join(TOOL, "*.py")):
        shutil.copy2(f, prefix)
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

    def test_copy_and_symlink(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = source_copy(os.path.join(tmp, "prefix"), with_xretractor=False)
            link = os.path.join(tmp, "elsewhere", "rql2svg")
            os.makedirs(os.path.dirname(link))
            os.symlink(exe, link)
            tool = os.path.join(tmp, "prefix")
            launcher = load_launcher()
            self.assertEqual(launcher.module_dir(exe), os.path.realpath(tool))
            self.assertEqual(launcher.module_dir(link), os.path.realpath(tool))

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


class ChildEnvironmentTest(unittest.TestCase):
    """D47: LD_LIBRARY_PATH sprzed startu binarki wraca do procesow potomnych."""

    def test_original_value_restored(self):
        env = {"LD_LIBRARY_PATH": "/tmp/_MEIabc:/opt/lib", "LD_LIBRARY_PATH_ORIG": "/opt/lib", "X": "1"}
        load_launcher().restore_child_environment(env, "/tmp/_MEIabc")
        self.assertEqual(env, {"LD_LIBRARY_PATH": "/opt/lib", "X": "1"})

    def test_unset_when_there_was_none(self):
        env = {"LD_LIBRARY_PATH": "/tmp/_MEIabc", "X": "1"}
        load_launcher().restore_child_environment(env, "/tmp/_MEIabc")
        self.assertEqual(env, {"X": "1"})

    def test_untouched_value_kept(self):
        """macOS: bootloader nie ustawia LD_LIBRARY_PATH ani `_ORIG`; wartosc uzytkownika zostaje."""
        env = {"LD_LIBRARY_PATH": "/opt/lib", "X": "1"}
        load_launcher().restore_child_environment(env, "/tmp/_MEIabc")
        self.assertEqual(env, {"LD_LIBRARY_PATH": "/opt/lib", "X": "1"})

    def test_absent_stays_absent(self):
        env = {"X": "1"}
        load_launcher().restore_child_environment(env, "/tmp/_MEIabc")
        self.assertEqual(env, {"X": "1"})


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

    def test_sibling_xretractor(self):
        """D43: bez RQL2SVG_XRETRACTOR i bez `xretractor` w PATH launcher bierze sasiada z bin/."""
        exe = source_copy(os.path.join(self.tmp, "prefix"), with_xretractor=True)
        r = run(exe, [self.rql, "--outfile", "-"] + FONT, self.cwd, clean_env())
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(r.stdout, self.golden())

    def test_no_xretractor_anywhere(self):
        exe = source_copy(os.path.join(self.tmp, "prefix"), with_xretractor=False)
        r = run(exe, [self.rql, "--outfile", "-"] + FONT, self.cwd, clean_env())
        self.assertEqual(r.returncode, 2)
        self.assertEqual(r.stdout, "")
        self.assertIn("xretractor not found", r.stderr)

    def test_environment_wins_over_sibling(self):
        exe = source_copy(os.path.join(self.tmp, "prefix"), with_xretractor=True)
        r = run(exe, [self.rql, "--outfile", "-"] + FONT, self.cwd,
                clean_env(**{plan.XRETRACTOR_ENV: os.path.join(self.tmp, "missing-xretractor")}))
        self.assertEqual(r.returncode, 2)
        self.assertIn("missing-xretractor", r.stderr)


if __name__ == "__main__":
    unittest.main()
