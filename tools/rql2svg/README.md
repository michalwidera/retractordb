# rql2svg - RQL query plans as SVG drawings

`rql2svg` draws the execution plan of a RetractorDB query (an `.rql` file) as an SVG figure in the visual notation for the algebra of regular time series described below. It does not parse RQL on its own: the plan comes from the compiler (`xretractor <file> -c`), so the drawing shows what the engine will actually execute, including the intermediate nodes the compiler creates, the interval Δ of every stream, the logical origin O and the start-up tail W.

The tool is written in Python with the standard library only and is installed as a self-contained executable built with PyInstaller, so its users need no Python (D46). It is installed together with `xretractor` and lives in this repository so that a change of the `-c` listing format and the tool that reads it are tested in the same pull request (see [Listing contract](#listing-contract)).

Code comments in the modules are in Polish, like the rest of the repository. They refer to decisions `Dn`, findings `Fn`, stages `En`, notation sections (`02`, `02b`, ...) and rules (`01`..`12`); all of them are defined in this file.

## Requirements

To run the installed command:

- `xretractor` that reports field dimensions in its `-c` listing (`INTEGER[2]`, `STRING[3]`; F1). The installed command uses the `xretractor` next to it (D43).
- An executable temporary directory: the binary unpacks its interpreter into `$TMPDIR` (default `/tmp`) at every start (D46).
- Optional: fontconfig (`fc-list`, `fc-match`) and the IBM Plex Mono font. Without them the SVG asks for the generic `monospace` family (D7).
- Optional: `rsvg-convert` or a browser to look at the result.

To build, test or run from the source tree:

- Python 3.9 or newer, standard library only (D44). The source-tree launcher refuses an older interpreter with exit code 2.
- To build the binary: PyInstaller in the versions pinned in `requirements-build.txt` (`pip install -r tools/rql2svg/requirements-build.txt`; `scripts/buildrdb.sh toolchain` installs them into `~/.venv`, where CMake looks first). On Debian and Ubuntu PyInstaller also needs the shared interpreter library, package `libpythonX.Y`.

## Installation

`rql2svg` belongs to the `portable` install component, the same one as `xretractor`, `xqry` and `xtrdb`:

| Route | Result |
|---|---|
| `ninja install` in `build/Debug` or `build/Release` | `~/.local/bin/rql2svg` |
| portable archive (`ninja package-portable`) | `bin/rql2svg` inside the archive |
| `.deb` | `/usr/bin/rql2svg`, no Python dependency |

Each route installs this file in `share/doc/retractordb/rql2svg/`. The interpreter and library notices are combined with the engine notices in `share/doc/retractordb/THIRD-PARTY-NOTICES.md`.

The binary is built in `all` from `rql2svg.spec`: the entry point is the launcher `bin/rql2svg` and the modules are those of this directory, so the source stays the only one. The CMake option `RDB_RQL2SVG` (default `ON`) controls it. With `ON` and no PyInstaller, configuration stops with an error that names the install command; `-DRDB_RQL2SVG=OFF` builds and installs no `rql2svg`, and `ninja package-portable` then refuses, because a release contains the command.

Run from the source tree, `tools/rql2svg/bin/rql2svg` resolves its own real path (symlinks included) and loads the modules from `tools/rql2svg/`.

## Usage

```bash
rql2svg examples/doc-compiler/ex.1/query.rql --outfile -        # SVG on stdout
rql2svg plan.rql                                                # writes <family>_plan.svg in the current directory
rql2svg queries/ --index --cards                                # every *.rql below queries/, plus a gallery index.html
```

| Option | Meaning |
|---|---|
| `FILE.rql \| DIR ...` | input files; a directory means every `*.rql` below it, sorted by path (D39) |
| `--outfile PATH` | output file; only with exactly one input file (D6) |
| `--outfile -` | the SVG of the single input goes to stdout instead of a file (D42) |
| `--index` | also write `index.html`, a gallery with each drawing next to its source (D38); not with `--outfile` |
| `--cards` | field cards and rule cards (sections 06, 08, 08b; D5, D30-D35) |
| `--alphabet` | compact flow plan from the bare alphabet of section 02b (D50); not with `--cards` |
| `--invert` | white on a black plate (section 02b) |
| `--mono` | black test: accent colours replaced by ink (rule 08) |
| `--font FAMILY` | font family written into the SVG (D7) |
| `--version` | print `rql2svg <version>` and exit (D48) |

Exit codes: 0 - drawings written, no warnings; 1 - drawings written, but the checks of rules 01-12 reported warnings (printed on stderr); 2 - refusal or error, nothing written. The command works all or nothing (D37): every input is compiled, laid out and drawn in memory first, and an error in any of them writes no file. Refusals happen before compilation: `--alphabet` with `--cards`, `--outfile` with more than one input file, `--index` with `--outfile`, two inputs with the same output name, a directory without `*.rql`, a missing input.

Without `--outfile -`, stdout carries the names of the written files and stderr the font in use (`rql2svg: font 'IBM Plex Mono' (fc-list)`) and the warnings. With `--outfile -`, stdout carries the SVG alone and stderr is unchanged; this is the contract used by the plan preview in the RQL editor extension (#681).

Output name (D6): `<family>_<file>.svg`, where the family is the nearest parent directory named `ucNN`, otherwise the directory that contains the file (`set/uc90/rql/query_let.rql` -> `uc90_query_let.svg`, `examples/doc-compiler/ex.1/query.rql` -> `ex.1_query.svg`). The SVG title is the output name without `.svg` (D40). Files are written through a temporary file and `os.replace`; neither the SVG nor the gallery contains dates or absolute paths, so the same input and font give byte-identical output.

### Check commands

Each stage module can be run on its own; they print the warnings of their checks and exit with 1 when there are any. Run them from `tools/rql2svg` (they import each other) without `-I`.

| Command | What it checks |
|---|---|
| `python3 graph.py FILE.rql...` | graph of signs, rules 01-12 without geometry (E2) |
| `python3 layout.py [--alphabet] FILE.rql...` | layout geometry, rules 02, 03, 05 and 07 (E3) |
| `python3 state.py [--cards] FILE.rql...` | everything above plus the state layer and cards, with a summary (E5) |
| `python3 render.py FILE.rql [--alphabet] [--cards] [--invert] [--mono] [--font F]` | one SVG on stdout (E4, D23) |
| `python3 drawio_lib.py DIR` | the draw.io shape library of the notation and a sheet with every shape, built from the same constants as the drawings |

## Tests

```bash
cd build/Debug && ctest -L rql2svg                                  # 10 ctest entries, one per test file
cd tools/rql2svg && RQL2SVG_XRETRACTOR=$PWD/../../build/Debug/src/retractor/xretractor \
    python3 -B -I -m unittest discover -s tests                     # the same tests directly
```

The module tests run on the sources. `tests/test_binary.py` (ctest `rql2svg_binary`, registered with `RDB_RQL2SVG=ON`) runs the built binary given by `RQL2SVG_BINARY`. It checks `-h`, `--version` of the binary and of a copy outside the source tree (D48), `--outfile -` against a golden drawing, exit code 2 without any `xretractor`, the neighbouring `xretractor` through a symlinked install (D43), that `PYTHONPATH` cannot replace the bundled modules, and the environment of child processes (D47). Without `RQL2SVG_BINARY` it is skipped.

ctest points `RQL2SVG_XRETRACTOR` at the `xretractor` of the build and sets `RQL2SVG_REQUIRE_XRETRACTOR=1`, which turns a missing compiler into an error instead of skipped tests. Run directly without a compiler, the tests that compile examples are skipped and the tests on listing text still run.

All test inputs are synthetic queries written in the test files. The golden drawings in `tests/golden/` are compared byte for byte; they are drawn with the font named explicitly (`IBM Plex Mono`), so they do not depend on the fonts of the host. After an intended change of the drawing, refresh them with `RQL2SVG_UPDATE_GOLDEN=1 python3 -B -I -m unittest discover -s tests` and review every changed drawing with the diff. `state08b_cards.svg`, `page08_cards.svg` and `section06_cards.svg` are also embedded byte for byte (without the `<?xml ...?>` line) as the figures of sections 08b, 08 and 06 of the published notation page; after a change they are regenerated with `rql2svg --cards --font "IBM Plex Mono"` and republished with the page.

### Listing contract

`plan.py` reads the `-c` listing strictly: an unknown line, header attribute or rule action is an error. `tests/test_contract.py` (ctest `rql2svg_contract`, D45) compiles a synthetic query that contains every construct `plan.py` reads - the `:STORAGE` directive, a header with a file name, `tail=`, `origin=` and `timeout=`, fields with dimensions, the operators `#`, `+`, `&`, `%`, `-`, `>`, `@`, the reductions MIN, MAX, SUMC and AVG, a stream family `x[N]`, a record window group, LET, VAR and rules with SET, DUMP ... RETENTION and SYSTEM - with the real `xretractor` and compares the model with the expected one. A change of the listing format in `presenter::onlyCompileShowProgram()` (`src/retractor/lib/presenter.cpp`) therefore fails this test in the same pull request; `MutationTest` shows it for one changed line of each kind. An intended format change updates `plan.py` and the expected model together.

## How it works

| Module | Stage | Role |
|---|---|---|
| `plan.py` | E1 | runs `xretractor <file> -c` in an empty temporary directory and parses the listing: streams, Δ (`Fraction`), `origin=` (O), `tail=` (W), stream program, fields with dimensions, record windows, rules |
| `source.py` | E1 | light reading of the RQL source for what the listing does not carry: LET names and values, VAR initial values, rule text, SELECT statements, card text |
| `graph.py` | E2 | graph of notation signs without geometry, checks of rules 01-12 (`graph.Finding` with the rule number) |
| `layout.py` | E3 | layered layout on an 8 px grid, tracks with 45 degree bends, positions of stamps, bundle slashes, run-ups, tails, badges and labels; checks of rules 02, 03, 05, 07 |
| `state.py` | E5 | state layer: VAR bus, LET plate, rule diamonds on rails, DO SET lines, external actions; cards (`--cards`); checks of rules 09-12 and collisions. E5a is the state layer, E5b the cards (D24) |
| `render.py` | E4 | SVG from the layout: palette, `--invert`, `--mono`, font choice |
| `rql2svg.py` | E6 | the command: inputs, output names, refusals, gallery |
| `drawio_lib.py` | - | draw.io library and sheet with the notation shapes, from the constants of `layout`, `render` and `state` (F10) |
| `bin/rql2svg` | - | launcher and entry point of the binary: Python version and module directory (source tree), environment of child processes (binary, D47), default `xretractor` (D43) |
| `rql2svg.spec` | - | PyInstaller build of the binary (D46), with the `VERSION` file inside it (D48) |

Flow: `plan.load` and `source.load` -> `graph.build` -> `layout.layout` -> `state.arrange` -> `render.render`. Every stage has its own check; the command prints the warnings of `graph.check`, `layout.check` and `state.check`.

## The notation

The notation is a visual language for query plans over regular time series. A node is an operator of the algebra; an edge is a stream, the pair (series, Δ) extended by the logical origin O and the start-up tail W. The section numbers below are the numbers of the published notation page; code comments use them.

**01 - three principles.** Shape is role: a blue ring is an operator, a green dot is an ephemeral source (read once per time unit), an ink ring is a named stream. Only a stream may be a line, every line ends in a node, and two streams meet only inside an operator ring (top and bottom ports). The rational argument of `&`, `%`, `-`, `>`, `@` is not a stream, so it is not a line: it hangs under the node as a parameter. Blue (`#6699FF`) is reserved for stream operators; the scalar domain (field lists, parameters) is ink.

**02 - node alphabet.** Interleave `#` (2 -> 1, Δc = ΔaΔb/(Δa+Δb), both inputs must have the same number of fields), sum `+` (2 -> 1, Δc = min(Δa, Δb), schema is the concatenation), left and right de-interleave `&` and `%` (1 + parameter -> 1), difference `-` (1 + parameter; the schema does not change, only the interval), time shift `>` (O -> O+m, W -> max(0, W-m), Δ unchanged), `@(k, L)` (1 + two parameters; window of |L| elements, changes the number of fields), reductions MIN, MAX, SUMC, AVG (1 -> 1, fields -> 1, glyphs `min`, `max`, Σ, `avg`; D3). Track anchors: green dot (ephemeral source at the start of a track, branch point in the middle), red dot with a white core (input from outside the plan), ink ring (passage through a named stream), red arrowhead (outlet, the result leaves the plan).

**02b - track signs.** The track has the weight of the ring outline (10 px), so a node reads as a thickening of the track. A track splits only at a structural dot. Bends are 45 degrees only, and the projection of a bend on each axis is a multiple of 8 px. An outlet is drawn at 45 degrees or perpendicular. On a black plate (`--invert`) ink and white swap; the accents stay. The figure "a plan made of the bare alphabet" of this section is what `--alphabet` draws (D50).

**03 - edge alphabet.** Every edge carries three quantities, each with its own countable carrier: the interval in an oval stamp `Δ = 1/2` right after the node that sets it (a segment without a stamp inherits the interval), the number of fields at a bundle slash (one stroke across the track with the number), and the initial silence: a dotted outline on the track edges for O (records that do not exist) and 4 px stripes across the track for W (records that exist but are not ready yet). A segment without O or W marks has the O and W of its single input; where O or W drops to zero, a plain stretch of track with the label `O = 0` or `W = 0` says so (D49).

**03b - colour register.** Four inks, each with one meaning and each doubled by a shape: `#6699FF` blue - stream operator ring only; `#101114` ink - track, stamps, slashes, badges, names, boundary ring, state layer; `#17A05C` green - ephemeral dot; `#D33A2C` red - contact with the outside (external input, outlet, external action). Five rules: colour never encodes a number; every colour has a shape double (the black test); one value per colour, no tints or transparency; four inks, not five; accents only on dots and arrowheads.

**04 - a whole plan.** `F = ((B#D)+A)>2`, the reference example (`tests/golden/section04.svg`):

```
DECLARE b INTEGER STREAM B, 1/2 TEXTFILE 'b.txt'
DECLARE d INTEGER STREAM D, 1 TEXTFILE 'd.txt'
DECLARE a1 INTEGER, a2 INTEGER STREAM A, 1 TEXTFILE 'a.txt'
SELECT * STREAM F FROM ((B#D)+A)>2
```

Roots stand in one column on the left, the flow always goes right, the number at the slash grows at `+` (1 and 2 in, 3 out), `>2` keeps the stamp and draws the run-up O = +2 followed by `W = 0` (D49), `#` and `+` leave the tail W = 2.

**05 - reversibility arcs.** `&` and `%` undo `#`, `-` undoes `+`. This relation is drawn as a dashed blue arc in a separate diagram, never as a track; `rql2svg` does not draw it.

**06 - the second domain.** Under the result node hangs a field card: the stream name and interval in the header, below one row per item of the SELECT list in the words of the source. The card shows the source text, not the stack program the compiler derives from it. A scalar operator never sits on the track; a blue-ring operator never goes into a card.

**08 - state and rules.** LET, VAR, RULE and DO SET bring no new colour. A rectangle is a fixed value (literal or LET), a cut corner is a value that can change while the plan runs (VAR). A VAR is read by name (`?NAME`) only in the SELECT list, in WHEN and on the right of DO SET; never as an operator parameter, because a parameter fixes the shape of the plan at compile time. Definitions sit on the state bus. A rule creates no stream: it is a diamond on a rail hanging from the ring of its ON stream. DO SET is a 3 px line with an open arrowhead into a VAR cell; DO DUMP and DO SYSTEM end in a red solid arrowhead, like an outlet. A rule has exactly one action, so two actions under one condition are two rules and two diamonds, numbered in text order.

**08b - a state example.** The bus is the axis of the drawing and the blocks of the plan lie on both sides of it; diamonds hang on the bus side, field cards on the opposite side, so no control line crosses a track. The synthetic example of `STATE08B_RQL` in `tests/test_rql2svg.py` (golden `state08b_cards.svg`) uses three LETs, two VARs, rules on two streams of different intervals, two rules writing the same VAR and a DO DUMP.

**09 - geometry.** The dimension table of the shapes, used by the drawings and by the draw.io library: every anchor 52 px across the outer edge (42 + 10 px outline), track 10 px, outlet 28x28, interval stamp 96x40 (radius 20, outline 4), parameter badge 96x32 (radius 4, outline 3) on a 3 px stem 16 px long, bundle slash 5 px in a 16x40 box, run-up O and tail W 64 px long, grid 8 px. State layer: bus dashed 2 px `6 6`, height 64; VAR cell height 32, cut 12, outline 3; rule diamond 52x52, outline 4; rails and control lines 3 px; DO SET arrowhead open 12 px; external action arrowhead red 24x24. LET plate and cards: outline 3, header 32, rows 24 (plate) or 32 (cards), text 14 px. Fonts: IBM Plex Mono; operator glyph 20 px semibold (three-letter glyphs 14 px), stamp 16 px, slash 16 px, badge 14 px, stream label 16 px.

**10 - open points.** Storage MEMORY/VOLATILE, record windows of the SELECT list and ad-hoc queries attached to a running plan have no sign yet; print output with text converted to curves (variant B5) is deferred.

### Rules of a correct drawing

| Rule | Statement |
|---|---|
| 01 Path | every node lies on a path from a root to an outlet; a free track end is an error |
| 02 Branching | a track splits only at a structural dot; two tracks crossing without a dot are a crossing in the drawing plane, not a split of data |
| 03 Binary ports | `#` and `+` have exactly two vertical inlets, a on top and b at the bottom |
| 04 Schema match | at `#` both sides carry the same number of fields |
| 05 Defined interval | every segment has an interval, its own stamp or inherited; stamps only on straight segments |
| 06 Parameter under the node | a scalar value hangs in a badge under the ring, never as a second input line |
| 07 Direction | the flow goes right, roots in one column on the left, outlets on the right; no track goes back left |
| 08 Black test | a drawing without colour stays correct and readable |
| 09 Control line | the 3 px control line may run backwards but never crosses a track; it goes through the state bus |
| 10 Read by name | every cut-corner badge has a cell on the bus, every named rectangular badge a row in the LET plate |
| 11 A rule does not change a track | removing a diamond changes no stream unless its DO SET writes a VAR read in the plan; then the control line is the only record of that dependency and must be drawn |
| 12 Text order | when several rules write the same VAR in one tick, the later one in the text wins; diamonds carry order numbers |

## Mapping: RQL and the `-c` listing to signs

| RQL construct | In the `-c` listing | Sign in the drawing |
|---|---|---|
| `DECLARE ... STREAM x, Δ TEXTFILE ...` | stream with a file, without a program | ephemeral dot labelled `x`, root in the first column |
| `SELECT ... STREAM x FROM ...` | stream with a program `:- ...` | ink boundary ring labelled `x` after the operator ring; a projection without an operator is the boundary ring alone (D8) |
| `SELECT ... STREAM x[N]` | streams `x$0` .. `x$N-1` | N separate tracks labelled `x[k]`, `x[0]` on top (D9, D14) |
| `A # B`, `A + B` | `STREAM_HASH`, `STREAM_ADD` | blue ring `#` / `+`, vertical inlets a on top and b at the bottom |
| `A & Δ`, `A % Δ` | `STREAM_DEHASH_DIV`, `STREAM_DEHASH_MOD` | ring `&` / `%` with a parameter badge |
| `A - Δ` | `STREAM_SUBTRACT` | ring with a minus and a badge; field count unchanged |
| `A > m` | `STREAM_TIMEMOVE(m)` | ring `>`, badge `m = 2` or `m = NAME` for a LET (D10), run-up O after the node |
| `A @ (k, L)` | `STREAM_AGSE(k,L)` | ring `@` with one badge `k = 8, L = 200`; slash with abs(L) fields |
| `MIN(A)`, `MAX(A)`, `SUMC(A)`, `AVG(A)` | `STREAM_MIN`, `STREAM_MAX`, `STREAM_SUM`, `STREAM_AVG` | blue ring with `min` / `max` / Σ / `avg`, slash with 1 (D3, D21) |
| expression in FROM split by the compiler | intermediate stream `STREAM_ADD_x_y`, `STREAM_AGSE_8_200_x` | the operator ring alone, without boundary ring or label (D4) |
| stream read by several consumers | several `PUSH_STREAM(x)` | structural dot (rule 02) |
| stream without a consumer | - | red outlet in the last column (D11, D14) |
| interval | `x(Δ)` in the stream header | oval stamp after the node that sets it, inherited further (rule 05) |
| number of fields | `TYPE[N]` for N > 1 (an array of N numbers is N fields, `STRING[N]` one field of length N) | bundle slash where the number is set (D12); both inputs of `#` always |
| logical origin O | `origin=` | run-up: a gap in the track with a dotted outline and `O = +n` (D13, D20) |
| start-up tail W | `tail=` | dashed stripe in the track axis with `W = n` (D13, D20) |
| O or W dropping to zero | `origin=` or `tail=` missing where the single input had it | plain track with the label `O = 0` or `W = 0` (D49) |
| `LET NAME = v` | the value inlined (`PUSH_VAL(v)`) | row of the LET plate on the right; rectangular badge with the name (D10, D28) |
| `VAR NAME = v` | `PUSH_VAR(NAME[0])` in programs | cell with a cut corner on the state bus; the bus only in plans with VAR (D26, D27) |
| `RULE r ON x WHEN ... DO ...` | `RULE r` under stream `x` | diamond on the rail from the ring of `x`, order number with several rules (D25, D29) |
| `DO SET ?V = ...` | `DO SET ?V =` and its program | 3 px line with an open arrowhead into cell `V` (D27) |
| `DO DUMP a TO b`, `DO SYSTEM '...'` | `DO DUMP a TO b [RETENTION n]`, `DO SYSTEM '...'` | red solid arrowhead with `DUMP a TO b` or `SYSTEM` (D25, D29) |
| SELECT list (`--cards`) | field programs (not drawn) | field card: header `x  Δ = ...`, one row per item, `?NAME` as a badge (VAR cut, LET rectangular) (D30, D31, D33-D35) |
| WHEN and DO of a rule (`--cards`) | condition and action | rule card under the rule name, rows starting with `WHEN` / `AND` / `OR` / `DO` |

Scalar operators (arithmetic, `CALL(...)`, field references `x[i]`) belong to the scalar domain: they are not on the track and appear only in the card text.

## Decisions

- **D1 - Python with the standard library, SVG written directly.** The notation geometry (10 px track, 45 degree bends on an 8 px grid, top and bottom ports) needs its own routing, which Graphviz does not give. Rejected: an `--svg` output of the engine presenter in C++. The tool lives in this repository as the only source and is installed with `xretractor` (#680).
- **D2 - own layered layout.** The column of a sign is its longest path from a root, the order within a column comes from a barycentric heuristic, and the result is deterministic. Rejected: coordinates from `dot -Tplain`, an extra dependency whose tracks would need re-routing anyway.
- **D3 - reduction sign.** MIN, MAX, SUMC and AVG are a blue operator ring with the glyph `min`, `max`, Σ or `avg`, one input, and a slash with 1 after the node.
- **D4 - compiler intermediate nodes** (`STREAM_ADD_x_y`, `STREAM_AGSE_8_200_x`) are the operator ring alone, without boundary ring or label, because the source does not name them. Only a name from `SELECT ... STREAM` gets a boundary ring with a label.
- **D5 - field cards are off by default** and switched on by `--cards`: an `@` window expands a stream to hundreds of fields, and permanent cards would make such plans unreadable.
- **D6 - output location and names.** SVG goes to the current directory, named `<family>_<file>.svg`, because files named `query.rql` from different families would overwrite each other. `--outfile` only with one input; a name clash between inputs is refused before anything is written.
- **D7 - font.** `--font FAMILY`; without it IBM Plex Mono if `fc-list` sees it, else the family from `fc-match monospace`, and without fontconfig plain `monospace`. The font is named in `font-family: '<family>', monospace`, not embedded; its name goes to stderr. The layout measures text with a fixed 0.6 em advance, so every monospaced font gives the same layout. A proportional font, or a family `fc-list` does not know, gets a warning (D23).
- **D8 - a stream with one input and no operator** (a projection `SELECT expressions STREAM x FROM y`) is the boundary ring alone; its field list belongs to the scalar domain and appears in the card. Rejected: a new projection sign (blue is reserved for the stream algebra).
- **D9 - families `x$k`** from `SELECT ... STREAM x[N]` are N separate tracks, one boundary ring per member, labelled `x[k]` as in the source. The graph records family, index and size, so a compact variant can be added later.
- **D10 - matching a listing value to a LET name.** The listing inlines LET values. Candidates are the LET constants with that value whose `?NAME` appears in the same statement and the same part of it (FROM, SELECT list, WHEN, DO); an intermediate node belongs to the statement of its named consumer; in `DO DUMP` the position before and after `TO` decides. A tie is resolved by order where the stack program keeps operand order (fields, WHEN, DO); in FROM a tie gives the number and a warning.
- **D11 - outlet.** Every stream without a consumer ends in a red outlet arrowhead (rules 01 and 07).
- **D12 - bundle slash** where the number of fields is set, inherited further like the interval; both inputs of `#` always carry one (rule 04 must be visible at the ring).
- **D13 - run-up O and tail W** have a fixed length of 64 px with the number in the label (`O = +n`, `W = n`). They stand after every node where (O, W) differs from its input; after a node without inputs or with two inputs (`#`, `+`) inheritance is undefined, so they stand there whenever (O, W) is not (0, 0). Order on a segment: node, run-up O, tail W, stamp, slash, bend. Rejected: length proportional to O (a large O would give drawings over 1000 px wide).
- **D14 - columns.** Every sign, including boundary rings, dots and outlets, gets its own column; the width of a column follows from what its outgoing segments carry. All outlets stand in the last column. Family members stand top to bottom by increasing k.
- **D15 - room for the state layer.** Every connected component of the graph is a block; blocks stand one below another in listing order, and the layout guarantees a free vertical corridor above and below every ring that has a rule, so the state layer can be added by moving whole blocks.
- **D16 - check of rule 02.** A track overlapping another track or passing through a foreign sign (especially a dot, which would read as a split) is a warning, and so is a clean crossing the layout could have avoided.
- **D17 - grid and bends.** All coordinates lie on an 8 px grid; "bend length a multiple of 8 px" means the projection of the bend on each axis (F5). Sizes come from the dimension table of section 09.
- **D18 - forced crossings.** A crossing forced by the topology of the plan (F9) is not a warning if it is clean: two tracks crossing in one point at 45 or 90 degrees, away from signs and track elements. The check counts such crossings against the lower bound of F9 (pairs of binary nodes fed from the same two dots); crossings above the bound, overlaps and tracks through signs stay warnings.
- **D19 - no grey.** All text is ink `#101114`; the SVG contains only the four inks and white.
- **D20 - run-up and tail patterns** after section 03: O is a gap in the track with two 2 px edge lines dashed `2 4`; W is a 10 px stripe in the track axis dashed `4 4`. The two differ in shape, so the black test keeps them apart.
- **D21 - glyph size.** One-character glyphs 20 px semibold; the three-letter glyphs `min`, `max`, `avg` 14 px, so they fit in the 32 px opening of the ring.
- **D22 - cards belong to the state stage**, because their place depends on the side of the state bus.
- **D23 - `render.py`** draws one input to stdout and names the font on stderr; file names, `--outfile` and several inputs belong to the command (D6). A `--font` family unknown to `fc-list` gets a warning.
- **D24 - the state stage in two parts:** E5a the state layer without cards, E5b the cards and `--cards`.
- **D25 - where a rule hangs.** A 3 px rail goes from the ring of the ON stream vertically through the corridor of D15 to a rail band past the block edge on the bus side, then to the right. On the rail stand first the DO SET rules by number, then the external actions (DUMP, SYSTEM) by number; the last external action has a horizontal arrowhead, earlier ones point towards the bus.
- **D26 - bus and blocks.** The state bus exists only in a plan with VAR. Blocks lie alternately below and above the bus in listing order, the first one below; several blocks on one side stand next to each other. Diamonds hang on the bus side; without a bus above the ring.
- **D27 - VAR cells and SET lines.** A cell `NAME = initial value` on the bus, ordered by the mean x of the diamonds that write it; a VAR without writers comes last in source order. A SET line leaves the bus-side vertex of the diamond vertically, bends horizontally on its own channel level when the cell is not above the diamond, and enters the cell vertically with an open arrowhead; several inlets into one cell 16 px apart. Control lines never cross tracks, signs or elements (rule 09).
- **D28 - LET plate.** All LETs in source order, rows `NAME = value` with the value as written in the source; the plate stands on the right of the whole drawing, its top at the bus (or at the top margin without a bus).
- **D29 - texts and sizes of the state layer.** The diamond carries the order number (20 px semibold), `?` when the plan has one rule; the rule name 16 px semibold on the track side; the external action label `DUMP a TO b` with LET names (D10) or `SYSTEM`, 14 px; the SET line has no label. The label of an ON stream on the rail side moves to the opposite side.
- **D30 - card text** is the source text, not the stack program. A field card has a header with the stream name and Δ and one row per item of the SELECT list (split at top-level commas). A rule card has `WHEN ...` broken before top-level AND and OR, then `DO ...`. Every `?NAME` is a badge in the row: VAR with a cut corner, LET rectangular.
- **D31 - card placement.** A field card stands in the card band past the block edge on the side opposite the bus (below the block without a bus), at the x of its ring, shifted right on overlap; a 3 px stem to the ring only through a free corridor, otherwise the header name binds card and ring. A family has one card per statement with header `x[0..N-1]`. A rule card stands under the rule name in the rail band.
- **D32 - acceptance of the state stage** against the figure of section 08b: the comparison uses the `--cards` view, because 08b shows field cards and conditions.
- **D33 - card sizes.** Text 14 px, rows 32 px; badges 24 px high, horizontal margin 8, outline 2, VAR cut 8. Card: white, outline 3, radius 4, inner margin 12; field card header 32 px with a 2 px rule. Rule cards have no header. A field card is centred on its ring; when shifting brings the ring closer than 16 px to the card edge, the card has no stem. Card band 24 px from the block edge, 16 px between cards.
- **D34 - long items are not wrapped:** a long SELECT item or condition row makes the card wider.
- **D35 - label beside the stem.** The label of a stream whose card has a stem moves to the left of the stem; without room on the left the card has no stem and the label stays.
- **D36 - the section 08 example** of the notation was corrected to a query the engine compiles (F11); the engine was not changed: a VAR as an operator parameter and several actions in one rule are refused on purpose.
- **D37 - all or nothing** (see [Usage](#usage)).
- **D38 - gallery `index.html`** only with `--index`: per drawing the SVG name, the source path from the parent of its family, the image and the source text; no dates or absolute paths.
- **D39 - a directory as input** means every `*.rql` below it, sorted by path; a file given twice counts once; a directory without `*.rql` is refused.
- **D40 - SVG title** equals the output name without `.svg`, also with `--outfile`.
- **D41 - batch runs** over a whole set of queries pass `--index` and the drawing flags to the command; several views of one set go to separate directories, because output names do not depend on flags.
- **D42 - `--outfile -`** writes the SVG of the single input to stdout instead of a file and prints no file name; refusals, stderr and exit codes are those of `--outfile PATH`. Callers that do not want a temporary file (the editor preview, #681) use it.
- **D43 - default compiler of the installed command.** The command uses `RQL2SVG_XRETRACTOR` if set, otherwise the `xretractor` in the `bin` directory of its own real path, otherwise `xretractor` from `PATH`. The real path is that of the executable (`sys.executable`) in the binary and that of the launcher file in the source tree; symlinks are resolved, so a link `<prefix>/bin/rql2svg -> versions/<version>/bin/rql2svg` (the layout of the web installer) finds the `xretractor` of that version. An installation thus draws with the engine it was installed with, even when an older `xretractor` comes first in `PATH`.
- **D44 - minimum Python 3.9** for building, testing and running from the source tree (`functools.cache`, `str | None` annotations under `from __future__ import annotations`). Users of the binary need no Python. The launcher itself uses no newer syntax, so an older interpreter reaches its refusal instead of a syntax error.
- **D45 - listing contract in ctest** (see [Listing contract](#listing-contract)): a model comparison on a synthetic query rather than a byte-for-byte listing, so engine optimisation switches (`RDB_OPT_*`) that do not change this plan do not affect it, while a format change does.
- **D46 - installed as a PyInstaller one-file binary.** The portable archive, its checks and the web installer expect single ELF programs in `bin/`, and users should not need a Python of a given version. `rql2svg.spec` builds one executable that contains the interpreter and the modules of this directory, without standard-library modules the tool does not use (OpenSSL, compression, network, `unittest`); `THIRD-PARTY-NOTICES.md` lists what remains. Measured on x86_64 (2026-12-14): 5.6 MB; `-h` takes about 106 ms and a full drawing of `examples/doc-compiler/ex.1` about 246 ms, against 46 ms and 187 ms for the Python launcher, because the one-file binary unpacks itself into a temporary directory at every start. Rejected: a one-directory build (63 ms and 205 ms, but 22 MB in a directory tree next to `bin/`, which the archive and installer model does not allow), and modules under `share/` with a launcher that needs Python. The release binary is built in the `debian:trixie-slim` image of `scripts/release_package/package-portable.sh`, so it runs on the same systems as `xretractor`. The build sets `PYTHONHASHSEED=0` and `SOURCE_DATE_EPOCH` (1980-01-01 unless given), so the same sources and the same toolchain give the same bytes; this is not checked, while the byte equality of the SVG output stays a tested requirement.
- **D47 - environment of child processes.** On Linux the PyInstaller bootloader puts its unpack directory in front of `LD_LIBRARY_PATH` and keeps the original value in `LD_LIBRARY_PATH_ORIG`. Before the first child process (`xretractor`, `fc-list`, `fc-match`) the binary restores the original value, or removes the variable if it holds only the unpack directory, so children load the libraries of the system and not those inside the binary. On macOS the bootloader leaves `LD_LIBRARY_PATH` alone, and so does the binary.
- **D48 - version and command name.** `rql2svg --version` prints `rql2svg <version>` taken from the `VERSION` file at the root of the repository, the single version source of the engine and its packages, so the tool reports the version of the release it came with. `rql2svg.spec` puts a copy of the file into the binary, which reads it from its unpack directory, and the CMake rule lists the file among the inputs of the binary, so a version change rebuilds it. From the source tree the command reads `<repository>/VERSION`; without that file (the tool directory copied alone) it prints `rql2svg unknown`. The usage line and every message name the command `rql2svg`, the name users type, and not the module file `rql2svg.py`.
- **D49 - zero O and W.** A segment without run-up or tail marks inherits O and W from the single input of its source (D13), so a drop to zero needs its own sign: when O or W of a segment is zero and that of the single input of its source is not, the segment carries a plain 64 px stretch of track with the label `O = 0` or `W = 0` at the place of the run-up or tail, without a dotted outline or stripes. Example: `F = ((B#D)+A)>2` has `tail=2` before `>2` and no tail after it, so `W = 0` stands next to `O = +2`; without it the drawing read as W = 2. After a node with no input or two inputs inheritance is undefined (D13), so there a missing mark already means zero. Rejected: drawing O and W after every operator (more repetition, same information) and leaving the drop to the listing.
- **D50 - the `--alphabet` view** draws the figure "a plan made of the bare alphabet" of section 02b and differs from the full drawing in more than the missing state layer, O, W and port letters: sources carry no interval stamp, and a stamp stands only where an operator computes a new interval that no other sign already shows (not after `-`, whose badge carries it, and not after `&` or `%` when the result equals the badge); a bundle slash stands at a multi-field source and where the number of fields changes, but not on the inputs and output of `#`; badges are compact (`m=2`); a source stands in the column just before its first consumer, so roots need not share the first column (rule 07 is relaxed); an outlet follows its branch directly and turns at 45 degrees, down when its track ends lower than it starts and up otherwise, or stays horizontal when the turn has no room; it is labelled `out`; track ends are rounded. Exact intervals, field counts, O and W are read from the full drawing or the `-c` listing.

## Findings

- **F1 - field dimensions in the listing.** Older `-c` listings printed a field as `name: TYPE` without its array size, so an `INTEGER[4]` field looked like one field. The engine prints `TYPE[N]` since 23d14384; `plan.py` checks it once per compiler with a probe query and refuses an older `xretractor` with exit code 2.
- **F4 - tail W in the section 04 example.** The compiler gives `B#D` and `(B#D)+A` the tail W = 2, and `>2` absorbs it; the drawing shows W after `#` and `+` (D13) and `W = 0` after `>2` (D49).
- **F5 - grid.** A 45 degree bend with both ends on the 8 px grid has a length of k·8·√2, so the 8 px rule applies to the projection (D17). The comparison with the section 04 figure is about topology - columns, ports, order of signs - not coordinates.
- **F9 - forced crossing.** When two dots V and C feed two binary nodes, V into port a and C into port b of both, and the results meet again, the tracks form a cycle in which one b port lies inside and the other outside; with inlets a on top and b at the bottom one crossing per such pair of nodes is unavoidable (`CROSS_RQL` in `tests/test_layout.py`, D18).
- **F10 - dimension sources.** The draw.io library, the dimension table of section 09 and the page figures used to disagree (ring 52 px outer edge on the page and in the tool, geometry on the outline axis in draw.io, dash patterns multiplied by line width without `fixDash=1`). The table of section 09 is now the single source, and `drawio_lib.py` builds the library from the constants of the tool, so the two cannot drift apart.
- **F11 - the section 08 example** did not compile (names without `?`, a VAR as a `>` parameter, `DUMP 1 TO 0`, two actions in one rule, continuation lines without `\`); fixed in the notation (D36). `tests/test_state.py` keeps it as a regression test (`PAGE08_RQL`).
- **F12 - state layer sizes** (diamond, VAR cell, LET plate) come from the section 08 and 08b figures, which the library did not have; they are now in section 09.
- **F13 - two kinds of cards.** Section 06 used to show the stack program from `-c`, section 08b the source text; the cards follow 08b (D30), and section 06 was redrawn from `SECTION06_RQL`.

## Known limitations

- **Constructs without a sign** (section 10): storage MEMORY/VOLATILE, record windows of the SELECT list (they look like a plain projection, D8) and ad-hoc queries attached to a running plan.
- **Signs the tool does not use:** the external input dot (RQL has no construct for it) and the reversibility arcs of section 05.
- **Dense fan-out.** A source read by many consumers (the contract query has nine consumers of one stream) or several crossing pairs of binary nodes can give warnings of rules 02 and 09 (exit code 1); the drawing is still written. Three files in `examples/` give such warnings (`examples/rmpy/query5.rql`, `examples/session-record-1/query.rql`, `examples/ecg/rec205/rec205-detect.rql`).
- **Print:** text is not converted to curves (variant B5, D7); without the installed font a viewer substitutes another monospaced one.
- **Long card items are not wrapped** (D34).
- **Temporary directory of the binary** (D46): on a `/tmp` mounted `noexec` the binary cannot start; set `TMPDIR` to an executable directory. A run killed with SIGKILL leaves its `_MEI*` directory behind, so a caller that cancels a run (an editor preview) should send SIGTERM.
