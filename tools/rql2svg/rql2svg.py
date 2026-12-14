"""Polecenie zbiorcze i galeria (etap E6).

Numery decyzji (Dn), ustalen (Fn), etapow (En), sekcji i regul notacji objasnia README.md w tym katalogu.

`python3 rql2svg.py <plik.rql | katalog>... [--outfile PLIK.svg] [--index] [--alphabet] [--cards]
[--invert] [--mono] [--font RODZINA]` rysuje plan kazdego wejscia (E1-E5, `state.load` i
`render.render`; z `--alphabet` kompaktowy plan z samego alfabetu 02b bez warstwy stanu)
i zapisuje SVG w katalogu wywolania (cwd).

Rozstrzygniecia:
- D6: nazwa wyniku `<rodzina>_<plik>.svg`; rodzina to najblizszy katalog nadrzedny o nazwie `ucNN`,
  a gdy go nie ma, katalog zawierajacy plik. `--outfile` tylko przy jednym pliku wejsciowym;
  dwa wejscia o tej samej nazwie wyniku to odmowa. Obie odmowy zapadaja przed kompilacja.
- D37: wszystko albo nic. Wszystkie wejscia sa kompilowane i rysowane w pamieci; blad ktoregokolwiek
  daje kod 2 i zaden plik nie powstaje. Ostrzezenia kontroli nie wstrzymuja zapisu (kod 1).
  Kazdy plik powstaje jako plik tymczasowy obok celu i przechodzi na miejsce przez `os.replace`.
- D38: `--index` zapisuje w cwd galerie `index.html` (rysunek obok tekstu zrodla); z `--outfile`
  to odmowa. Bez dat i sciezek bezwzglednych, wiec bajtowo powtarzalna.
- D39: katalog na wejsciu to wszystkie `*.rql` w nim i ponizej, posortowane po sciezce; ten sam plik
  podany dwa razy liczy sie raz; katalog bez `*.rql` to odmowa.
- D40: tytul SVG to nazwa domyslna wyniku bez `.svg` (`uc90_query_let`), takze przy `--outfile`.
- D42: `--outfile -` pisze SVG jedynego wejscia na stdout zamiast do pliku (bez wiersza z nazwa
  pliku); odmowy, stderr i kody wyjscia jak przy `--outfile PLIK`. Z tego korzystaja wywolujacy,
  ktorzy nie chca pliku tymczasowego (podglad planu w edytorze).

Kody wyjscia: 0 bez ostrzezen, 1 ostrzezenia kontroli E2, E3 i E5 (pliki zapisane), 2 odmowa albo
blad (nic nie zapisane). Na stdout nazwy zapisanych plikow (z `--outfile -` sam SVG), na stderr kroj
i ostrzezenia.
"""

from __future__ import annotations

import argparse
import os
import re
import sys
from dataclasses import dataclass

import graph
import layout
import plan
import render
import source
import state

FAMILY = re.compile(r"uc\d+")
INDEX = "index.html"
STDOUT = "-"  # `--outfile -`: SVG na stdout (D42)
VERSION_FILE = "VERSION"
UNKNOWN_VERSION = "unknown"


def version() -> str:
    """D48: wersja z pliku VERSION - w binarce z katalogu rozpakowania (`sys._MEIPASS`, plik dolacza
    rql2svg.spec), w drzewie zrodel z korzenia repozytorium; bez pliku `unknown`."""
    base = getattr(sys, "_MEIPASS", None)
    if base is None:
        base = os.path.dirname(os.path.dirname(os.path.dirname(os.path.realpath(__file__))))
    try:
        with open(os.path.join(base, VERSION_FILE), encoding="utf-8") as fh:
            return fh.readline().strip() or UNKNOWN_VERSION
    except OSError:
        return UNKNOWN_VERSION


class Refusal(Exception):
    """Wywolanie, ktorego narzedzie nie wykona (D6, D38, D39); nic nie zostaje zapisane."""


@dataclass(frozen=True)
class Job:
    path: str  # sciezka wejscia tak, jak podana (albo znaleziona w katalogu)
    name: str  # nazwa domyslna wyniku wedlug D6
    label: str  # sciezka zrodla od katalogu nadrzednego rodziny (D38)


def family_dir(path: str) -> str:
    """Katalog rodziny (D6): najblizszy nadrzedny `ucNN`, inaczej katalog zawierajacy plik."""
    parent = os.path.dirname(os.path.abspath(path))
    d = parent
    while True:
        if FAMILY.fullmatch(os.path.basename(d)):
            return d
        up = os.path.dirname(d)
        if up == d:
            return parent
        d = up


def output_name(path: str) -> str:
    """`<rodzina>_<plik>.svg` (D6), np. `zbior/uc90/rql/query_let.rql` -> `uc90_query_let.svg`."""
    fam = os.path.basename(family_dir(path)) or "root"
    stem = os.path.splitext(os.path.basename(path))[0]
    return f"{fam}_{stem}.svg"


def source_label(path: str) -> str:
    """Sciezka zrodla od katalogu nadrzednego rodziny, z jego nazwa (D38), separator `/`.

    `/r/zbior/uc90/rql/query_let.rql` -> `zbior/uc90/rql/query_let.rql`.
    """
    fam = family_dir(path)
    rel = os.path.relpath(os.path.abspath(path), os.path.dirname(os.path.dirname(fam)))
    return rel.replace(os.sep, "/")


def expand(inputs: list[str]) -> list[str]:
    """Pliki wejsciowe: katalogi rozwiniete do `*.rql` (D39), duplikaty po `realpath` raz."""
    files: list[str] = []
    for arg in inputs:
        if os.path.isdir(arg):
            found = []
            for root, _, names in os.walk(arg):
                found += [os.path.join(root, n) for n in names if n.endswith(".rql")]
            if not found:
                raise Refusal(f"{arg}: directory has no *.rql files")
            files += sorted(found)
        elif os.path.isfile(arg):
            files.append(arg)
        else:
            raise Refusal(f"{arg}: no such file or directory")
    seen: set[str] = set()
    out = []
    for f in files:
        real = os.path.realpath(f)
        if real not in seen:
            seen.add(real)
            out.append(f)
    return out


def jobs(inputs: list[str], outfile: str | None, index: bool, alphabet: bool = False,
         cards: bool = False) -> list[Job]:
    """Wejscia i nazwy wynikow; wszystkie odmowy zapadaja tutaj, przed kompilacja."""
    if alphabet and cards:
        raise Refusal("--alphabet cannot be combined with --cards")
    if outfile is not None and index:
        raise Refusal("--index cannot be combined with --outfile")
    files = expand(inputs)
    if outfile is not None and len(files) != 1:
        raise Refusal(f"--outfile needs exactly one input file, got {len(files)}")
    out = [Job(f, output_name(f), source_label(f)) for f in files]
    by_name: dict[str, list[str]] = {}
    for j in out:
        by_name.setdefault(j.name, []).append(j.path)
    clashes = {n: ps for n, ps in by_name.items() if len(ps) > 1}
    if clashes:
        detail = "; ".join(f"{n} <- {', '.join(ps)}" for n, ps in sorted(clashes.items()))
        raise Refusal(f"inputs give the same output name: {detail}")
    return out


def _html(text: str) -> str:
    """Tekst HTML w ASCII jak SVG (`render._xml`), ale nowe linie i tabulatory zostaja doslownie."""
    return "".join(c if c in "\n\t" else render._xml(c) for c in text.replace("\r\n", "\n"))


def gallery(entries: list[tuple[Job, str, list[graph.Finding]]], flags: list[str]) -> str:
    """Galeria `index.html` (D38): na kazdy rysunek nazwa, sciezka zrodla, tekst zrodla i SVG."""
    out = [
        "<!DOCTYPE html>",
        '<html lang="en">',
        "<head>",
        '<meta charset="utf-8">',
        "<title>rql2svg</title>",
        "<style>",
        "body{font-family:monospace;margin:16px;color:#101114;background:#fff}",
        "section{border-top:2px solid #101114;padding:8px 0 24px}",
        ".row{display:flex;gap:16px;align-items:flex-start}",
        "pre{flex:0 0 auto;max-width:48em;overflow:auto;margin:0;font-size:12px}",
        ".fig{flex:1 1 auto;overflow:auto}",
        ".fig img{display:block;max-width:none}",
        ".warn{color:#D33A2C}",
        "</style>",
        "</head>",
        "<body>",
        "<h1>rql2svg</h1>",
        f"<p>{len(entries)} plans; flags: {_html(' '.join(flags) or '(none)')}</p>",
        "<ul>",
    ]
    for job, _, found in entries:
        anchor = job.name[: -len(".svg")]
        note = f" ({len(found)} warnings)" if found else ""
        out.append(f'<li><a href="#{_html(anchor)}">{_html(anchor)}</a>{note}</li>')
    out.append("</ul>")
    for job, text, found in entries:
        anchor = job.name[: -len(".svg")]
        out.append(f'<section id="{_html(anchor)}">')
        out.append(f"<h2>{_html(job.name)}</h2>")
        out.append(f"<p>{_html(job.label)}</p>")
        for f in found:
            out.append(f'<p class="warn">{_html(str(f))}</p>')
        out.append('<div class="row">')
        out.append(f"<pre>{_html(text)}</pre>")
        out.append(f'<div class="fig"><img src="{_html(job.name)}" alt="{_html(anchor)}"></div>')
        out.append("</div>")
        out.append("</section>")
    out += ["</body>", "</html>", ""]
    return "\n".join(out)


def write_all(files: list[tuple[str, str]]) -> None:
    """Zapis przez plik tymczasowy obok celu i `os.replace` (D37)."""
    temps = []
    try:
        for target, content in files:
            tmp = os.path.join(os.path.dirname(os.path.abspath(target)),
                               f".{os.path.basename(target)}.{os.getpid()}.tmp")
            with open(tmp, "w", encoding="ascii", newline="\n") as fh:
                fh.write(content)
            temps.append((tmp, target))
        for tmp, target in temps:
            os.replace(tmp, target)
    finally:
        for tmp, _ in temps:
            if os.path.exists(tmp):
                os.remove(tmp)


def main(argv: list[str], run: render.Runner = render.run_command) -> int:
    ap = argparse.ArgumentParser(prog="rql2svg",
                                 description="Draw RQL query plans as SVG files in the current directory.")
    ap.add_argument("inputs", nargs="+", metavar="FILE.rql|DIR", help="RQL files or directories with *.rql")
    ap.add_argument("--outfile", help="output file, '-' for stdout (only with exactly one input file)")
    ap.add_argument("--index", action="store_true", help="also write index.html, a gallery with the sources")
    ap.add_argument("--alphabet", action="store_true",
                    help="alphabet-only flow plan without state, O/W or port letters (section 02b)")
    ap.add_argument("--cards", action="store_true", help="field and rule cards (sections 06 and 08b)")
    ap.add_argument("--invert", action="store_true", help="white on a black plate (section 02b)")
    ap.add_argument("--mono", action="store_true", help="black test, no accent colours (rule 08)")
    ap.add_argument("--font", help="font family (default: IBM Plex Mono, else fc-match monospace)")
    ap.add_argument("--version", action="version", version=f"rql2svg {version()}")
    args = ap.parse_args(argv)
    flags = [f for f, on in (("--alphabet", args.alphabet), ("--cards", args.cards),
                              ("--invert", args.invert), ("--mono", args.mono)) if on]
    if args.font is not None:
        flags.append(f"--font '{args.font}'")

    try:
        todo = jobs(args.inputs, args.outfile, args.index, args.alphabet, args.cards)
    except Refusal as exc:
        print(f"rql2svg: refused: {exc}", file=sys.stderr)
        return 2
    try:
        font = render.choose_font(args.font, run)
    except render.RenderError as exc:
        print(f"rql2svg: error: {exc}", file=sys.stderr)
        return 2
    print(f"rql2svg: font '{font.family}' ({font.origin})", file=sys.stderr)
    if font.warning:
        print(f"rql2svg: warning: {font.warning}", file=sys.stderr)

    entries: list[tuple[Job, str, list[graph.Finding]]] = []
    files: list[tuple[str, str]] = []
    failed = False
    for job in todo:
        try:
            if args.alphabet:
                scene: layout.Layout | state.State = layout.load(job.path, alphabet=True)
            else:
                scene = state.load(job.path, cards=args.cards)
            with open(job.path, encoding="utf-8") as fh:
                text = fh.read()
        except (plan.PlanError, source.SourceError, graph.GraphError, layout.LayoutError, OSError,
                UnicodeDecodeError) as exc:
            print(f"{job.path}: error: {exc}", file=sys.stderr)
            failed = True
            continue
        if isinstance(scene, layout.Layout):
            found = graph.check(scene.graph) + layout.check(scene)
        else:
            found = graph.check(scene.graph) + layout.check(scene.layout) + state.check(scene)
        for f in found:
            print(f"{job.path}: {f}", file=sys.stderr)
        svg = render.render(scene, font, args.invert, args.mono, job.name[: -len(".svg")])
        files.append((args.outfile or job.name, svg))
        entries.append((job, text, found))
    if failed:
        print("rql2svg: nothing written", file=sys.stderr)
        return 2
    if args.outfile == STDOUT:
        sys.stdout.write(files[0][1])
        sys.stdout.flush()
        return 1 if any(found for _, _, found in entries) else 0
    if args.index:
        files.append((INDEX, gallery(entries, flags)))
    try:
        write_all(files)
    except OSError as exc:
        print(f"rql2svg: error: {exc}", file=sys.stderr)
        return 2
    for target, _ in files:
        print(target)
    return 1 if any(found for _, _, found in entries) else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
