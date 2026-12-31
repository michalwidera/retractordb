"""Records given from Python: push(), close_input() and run(feed=) (#718).

The contract (https://github.com/michalwidera/retractordb/issues/452#issuecomment-8034004647)
has one main rule: the same records give the same results whether Python gives them or
BINFILE reads them, however they are cut into blocks. The tests of that rule compare the
result files byte for byte.

They need an engine built with RDB_HOST_INPUT=ON, as in the wheels; the other variant only
refuses ``inputs``. scripts/check-python.sh builds the ON variant.
"""

from __future__ import annotations

import os
import random
import subprocess
import sys
import threading
import warnings
from fractions import Fraction
from pathlib import Path

import pytest

numpy = pytest.importorskip("numpy")

NO_FILE = "/nonexistent/retractordb-push"

DOUBLING = f"DECLARE a INTEGER STREAM src, 1/2 BINFILE '{NO_FILE}'\nSELECT a*2 STREAM dst FROM src\n"

TWO_RATES = (
    f"DECLARE a INTEGER STREAM fast, 1/2 BINFILE '{NO_FILE}'\n"
    f"DECLARE b INTEGER STREAM slow, 3/2 BINFILE '{NO_FILE}'\n"
    "SELECT a*2 STREAM fast_dst FROM fast\n"
    "SELECT b*2 STREAM slow_dst FROM slow\n"
)

ALL_TYPES = "a BYTE, b INTEGER, c UINT, d FLOAT, e DOUBLE, f INTEGER[3], g STRING[5]"


def plan_of(fields: str) -> str:
    return f"DECLARE {fields} STREAM src, 1 BINFILE '{NO_FILE}'\nSELECT * STREAM dst FROM src\n"


@pytest.fixture
def host(rdb):
    from retractordb import _core

    if not _core.HOST_INPUT:
        pytest.skip("engine built with RDB_HOST_INPUT=OFF; scripts/check-python.sh builds the ON variant")
    return rdb


def values(engine, stream: str) -> list:
    return [row[0] for row in engine.rows(stream)]


def result_files(directory: str | Path, declared) -> dict[str, bytes]:
    """What the plan left behind, without the descriptors of declarations: those name their source."""
    skipped = {f"{name}.desc" for name in declared}
    return {path.name: path.read_bytes() for path in Path(directory).iterdir() if path.name not in skipped}


def test_inputs_are_refused_without_the_build_option(rdb) -> None:
    from retractordb import _core

    if _core.HOST_INPUT:
        pytest.skip("engine built with RDB_HOST_INPUT=ON")
    with rdb.Engine() as engine:
        with pytest.raises(rdb.ConfigError, match="RDB_HOST_INPUT=ON"):
            engine.compile(DOUBLING, inputs=["src"])
        assert not engine.has_plan


def test_push_close_run(host) -> None:
    with host.Engine() as engine:
        engine.compile(DOUBLING, inputs=["src"])
        engine.push("src", numpy.array([1, 2, 3]))
        engine.push("src", [4])
        engine.close_input("src")
        assert engine.run() == 4
        assert engine.end_of_input
        assert values(engine, "dst") == [2, 4, 6, 8]
        assert engine.time == Fraction(2)
        assert engine.record_count("src") == 4


def test_feed_takes_an_array_or_an_iterator_of_blocks(host) -> None:
    def blocks():
        for start in range(0, 10, 3):
            yield numpy.arange(start, min(start + 3, 10))

    expected = [2 * value for value in range(10)]
    with host.Engine() as engine:
        for source in (numpy.arange(10), list(range(10)), blocks(), iter([[], range(10), []])):
            engine.compile(DOUBLING, inputs=["src"])
            assert engine.run(feed={"src": source}) == 10
            assert engine.end_of_input
            assert engine.pending_inputs == []
            assert values(engine, "dst") == expected


def test_a_slot_waits_for_its_record(host) -> None:
    """Closed-loop work: each record comes from the result of the slot before it."""
    with host.Engine() as engine:
        engine.compile(DOUBLING, inputs=["src"])
        value = 1
        for slot in range(5):
            before = (engine.slots_done, engine.time, engine.record_count("dst"))
            for _ in range(2):
                with pytest.raises(host.InputPending, match="src"):
                    engine.step()
                assert engine.pending_inputs == ["src"]
                assert engine.run() == 0
            assert (engine.slots_done, engine.time, engine.record_count("dst")) == before
            assert not engine.failed and not engine.end_of_input
            engine.push("src", [value])
            assert engine.pending_inputs == []
            assert engine.step() == slot
            value = engine.record("dst", -1)[0] + 1
        engine.close_input("src")
        assert engine.step() is None
        assert values(engine, "dst") == [2, 6, 14, 30, 62]
        assert issubclass(host.InputPending, host.RetractorDBError)
        assert not issubclass(host.InputPending, host.ConfigError)


def test_run_stops_where_the_data_stops(host) -> None:
    with host.Engine() as engine:
        engine.compile(TWO_RATES, inputs=["fast", "slow"])
        engine.push("fast", range(10))
        engine.push("slow", [100, 200])
        assert engine.run() == 6
        assert engine.pending_inputs == ["slow"]
        engine.close_input("slow")
        assert engine.end_of_input
        assert values(engine, "slow_dst") == [200, 400]

        engine.compile(TWO_RATES, until_eof=False, inputs=["fast", "slow"])
        engine.push("fast", range(10))
        assert engine.run() == 2, "slow is due only in the third slot"
        # Po ostatnim rekordzie slow daje NULL i nie wstrzymuje planu; ten staje dopiero na fast.
        assert engine.run(feed={"slow": [100]}) == 8
        assert engine.pending_inputs == ["fast"]
        assert not engine.end_of_input
        assert values(engine, "slow_dst") == [200, None, None]


def test_no_records_mean_no_slots(host) -> None:
    with host.Engine() as engine:
        engine.compile(DOUBLING, inputs=["src"])
        assert engine.run(feed={"src": []}) == 0
        assert engine.end_of_input
        assert engine.record_count("dst") == 0


# --- rownowaznosc z plikiem -------------------------------------------------------------------

EQUIVALENCE_SOURCES = {
    "src": ("a INTEGER", "1", [("a", "i4")]),
    "fast": ("b DOUBLE", "1/2", [("b", "f8")]),
    "slow": ("c INTEGER", "3/2", [("c", "i4")]),
    "wide": (ALL_TYPES, "2/3", [("a", "u1"), ("b", "i4"), ("c", "u4"), ("d", "f4"), ("e", "f8"), ("f", "i4", (3,)), ("g", "S5")]),
}

EQUIVALENCE_QUERIES = """SELECT * STREAM o_plain FROM src
SELECT * STREAM o_sum FROM src+fast
SELECT * STREAM o_hash FROM slow#src
SELECT * STREAM o_sub FROM src-2
SELECT * STREAM o_shift FROM src>2
SELECT * STREAM o_win FROM src@(1,3)
SELECT * STREAM o_wide FROM wide
SELECT wide[1]*2, wide[4], src[0] STREAM o_mixed FROM wide+src
SELECT MIN(fast[0] : 3), MAX(fast[0] : 5) STREAM o_reduce FROM fast
"""


def random_records(source: random.Random, layout: list, count: int):
    records = numpy.zeros(count, layout)
    # Dowolne bity, takze NaN i nieskonczonosci: BINFILE oddaje je bez zmian, wiec push() tez musi.
    raw = numpy.frombuffer(source.randbytes(records.nbytes), "u1")
    records.view("u1")[:] = raw
    if "g" in records.dtype.names:
        records["g"] = [bytes(source.choices(b"abcxyz", k=source.randint(0, 5))) for _ in range(count)]
    return records


def as_host_block(source: random.Random, records):
    """The same records in a random shape that push() takes."""
    names = records.dtype.names
    choice = source.randrange(3)
    if choice == 0:
        return records
    if len(names) == 1:
        column = records[names[0]]
        wider = column.astype("i8") if column.dtype.kind == "i" else column
        return wider if choice == 1 else wider.reshape(-1, 1)
    order = source.sample(names, len(names))
    if choice == 1:
        return {name: records[name] for name in order}
    # Inna kolejnosc pol i wyrownanie: liczy sie nazwa, nie polozenie.
    aligned = numpy.zeros(len(records), numpy.dtype([(name, *records.dtype[name].subdtype) if records.dtype[name].subdtype
                                                     else (name, records.dtype[name]) for name in order], align=True))
    for name in order:
        aligned[name] = records[name]
    return aligned


def cut(source: random.Random, records) -> list:
    blocks, start = [], 0
    while start < len(records):
        stop = start + source.randint(1, 7)
        blocks.append(as_host_block(source, records[start:stop]))
        start = stop
    return blocks


def drive_with_push(engine, source: random.Random, data: dict, slots: int) -> None:
    waiting = {name: cut(source, records) for name, records in data.items()}
    while not engine.end_of_input and engine.slots_done < slots:
        if waiting and source.random() < 0.5:
            name = source.choice(list(waiting))
            if waiting[name]:
                engine.push(name, waiting[name].pop(0))
            else:
                engine.close_input(name)
                del waiting[name]
        elif source.random() < 0.5:
            engine.run(slots=min(source.randint(1, 4), slots - engine.slots_done))
        else:
            try:
                engine.step()
            except Exception as error:
                assert type(error).__name__ == "InputPending", error
                assert set(engine.pending_inputs) <= set(waiting)


def drive_with_feed(engine, source: random.Random, data: dict, slots: int) -> None:
    feed = {name: iter(cut(source, records)) if source.random() < 0.7 else records for name, records in data.items()}
    while not engine.end_of_input and engine.slots_done < slots:
        budget = source.choice([None, 1, 2, 5]) if slots == sys.maxsize else min(source.randint(1, 5), slots - engine.slots_done)
        engine.run(slots=budget, feed=feed)
        feed = None


@pytest.mark.parametrize("drive", [drive_with_push, drive_with_feed], ids=["push", "feed"])
@pytest.mark.parametrize("seed", range(12))
def test_same_results_as_binfile(host, tmp_path: Path, drive, seed: int) -> None:
    source = random.Random(seed)
    until_eof = seed % 3 != 0
    slots = sys.maxsize if until_eof else 40
    data, plan = {}, ""
    for name, (fields, interval, layout) in EQUIVALENCE_SOURCES.items():
        # Od osmiu rekordow: krotszy przeplot nie zdazy zapisac wyniku i nie byloby czego porownac.
        data[name] = random_records(source, layout, source.randint(8, 40))
        data[name].tofile(tmp_path / f"{name}.bin")
        # ONESHOT: plik po koncu daje NULL, tak jak wejscie po close_input().
        plan += f"DECLARE {fields} STREAM {name}, {interval} BINFILE '{tmp_path / name}.bin'{'' if until_eof else ' ONESHOT'}\n"
    plan += EQUIVALENCE_QUERIES

    with host.Engine() as from_file, host.Engine() as from_host:
        from_file.compile(plan, until_eof=until_eof)
        from_file.run(slots=None if until_eof else slots)

        # Reszta deklaracji czyta pliki: wejscia mieszane tez sa w kontrakcie.
        pushed = {name: data[name] for name in source.sample(list(data), source.randint(1, len(data)))}
        for name in pushed:
            (tmp_path / f"{name}.bin").unlink()
        # Od jednego rekordu w kolejce wzwyz: podzial duzego bloku tez nie moze zmienic wyniku.
        limit = source.choice([64, 300, 1 << 20]) if drive is drive_with_feed else 1 << 20
        from_host.compile(plan, until_eof=until_eof, inputs=list(pushed), input_limit_bytes=limit)
        for name in pushed:
            assert from_host.input_dtype(name) == numpy.dtype(EQUIVALENCE_SOURCES[name][2])
        drive(from_host, source, pushed, slots)

        assert (from_host.slots_done, from_host.time, from_host.end_of_input) == (
            from_file.slots_done, from_file.time, from_file.end_of_input)
        assert from_host.end_of_input == until_eof
        directories = from_file.storage_dir, from_host.storage_dir
        from_file.close()
        from_host.close()
        expected, actual = (result_files(directory, data) for directory in directories)
        assert expected["o_wide"] and expected["o_hash"]
        assert actual.keys() == expected.keys()
        assert [name for name in expected if actual[name] != expected[name]] == []


NULL_TEXT = "1 1.5 2 3\nNULL 2.5 4 5\n3 NULL 6 7\n4 4.5 NULL NULL\n5 5.5 8 9\n"
NULL_PLAN = (
    "DECLARE a INTEGER, b DOUBLE, c INTEGER[2] STREAM src, 1 TEXTFILE '{}'\n"
    "SELECT * STREAM copy FROM src\n"
    "SELECT a+1, b*2, c[1] STREAM calc FROM src\n"
    "SELECT MIN(a : 2) STREAM low FROM src\n"
)


def null_columns():
    """The records of NULL_TEXT with rubbish under every NULL, and their masks by field."""
    columns = {
        "a": numpy.array([1, 2**40, 3, 4, 5]),
        "b": numpy.array([1.5, 2.5, numpy.nan, 4.5, 5.5]),
        "c": numpy.array([[2, 3], [4, 5], [6, 7], [4, -(2**40)], [8, 9]]),
    }
    masks = {
        "a": numpy.array([False, True, False, False, False]),
        "b": numpy.array([False, False, True, False, False]),
        "c": numpy.array([[False, False]] * 3 + [[False, True]] + [[False, False]]),
    }
    return columns, masks


def null_blocks() -> dict:
    columns, masks = null_columns()
    layout = [("a", "i8"), ("b", "f8"), ("c", "i8", (2,))]
    structured = numpy.zeros(5, layout)
    structured_mask = numpy.zeros(5, [("a", "?"), ("b", "?"), ("c", "?", (2,))])
    for name in columns:
        structured[name] = columns[name]
        structured_mask[name] = masks[name]
    whole_field = dict(masks, c=masks["c"].any(axis=1))
    return {
        "masked columns": ({name: numpy.ma.array(columns[name], mask=masks[name]) for name in columns}, {}),
        "masked structure": (numpy.ma.array(structured, mask=structured_mask), {}),
        "nulls by name": (columns, {"nulls": masks}),
        "nulls by name, whole field": (columns, {"nulls": whole_field}),
        "structured nulls": (structured, {"nulls": structured_mask}),
        "nan_as_null": (columns, {"nulls": {"a": masks["a"], "c": masks["c"]}, "nan_as_null": True}),
        "mask and nulls together": (dict(columns, a=numpy.ma.array(columns["a"], mask=masks["a"])),
                                    {"nulls": {"b": masks["b"], "c": masks["c"]}}),
    }


@pytest.mark.parametrize("kind", ["masked columns", "masked structure", "nulls by name", "nulls by name, whole field",
                                  "structured nulls", "nan_as_null", "mask and nulls together"])
def test_same_nulls_as_textfile(host, tmp_path: Path, kind: str) -> None:
    source = tmp_path / "source.txt"
    source.write_text(NULL_TEXT)
    plan = NULL_PLAN.format(source)
    block, options = null_blocks()[kind]
    with host.Engine() as from_file, host.Engine() as from_host:
        from_file.compile(plan)
        assert from_file.run() == 5
        source.unlink()
        from_host.compile(plan, inputs=["src"])
        from_host.push("src", block, **options)
        from_host.close_input("src")
        assert from_host.run() == 5
        assert tuple(from_host.record("copy", 3)) == (4, 4.5, None, None)
        directories = from_file.storage_dir, from_host.storage_dir
        from_file.close()
        from_host.close()
        expected, actual = (result_files(directory, ["src"]) for directory in directories)
        assert expected["calc"]
        assert actual == expected


def test_dense_nulls_and_nan(host) -> None:
    """NaN is a value unless the caller says otherwise; a masked array works in a feed too."""
    data = numpy.array([[1.0, numpy.nan], [3.0, 4.0]])
    nan = float("nan")

    def outcome(engine) -> list:
        engine.close_input("src")
        engine.run()
        return [tuple(row) for row in engine.rows("dst")]

    with host.Engine() as engine:
        def fresh():
            engine.compile(plan_of("a DOUBLE, b FLOAT"), inputs=["src"])

        fresh()
        engine.push("src", data)
        assert repr(outcome(engine)) == repr([(1.0, nan), (3.0, 4.0)])
        fresh()
        engine.push("src", data, nan_as_null=True)
        assert outcome(engine) == [(1.0, None), (3.0, 4.0)]
        fresh()
        engine.push("src", data, nulls=numpy.array([[True, False], [False, True]]), nan_as_null=True)
        assert outcome(engine) == [(None, None), (3.0, None)]
        fresh()
        engine.run(feed={"src": numpy.ma.masked_invalid(data)})
        assert [tuple(row) for row in engine.rows("dst")] == [(1.0, None), (3.0, 4.0)]


# --- konwersje i odmowy -----------------------------------------------------------------------


@pytest.mark.parametrize(
    ("fields", "block", "expected"),
    [
        ("a BYTE", numpy.array([0, 255]), [(0,), (255,)]),
        ("a INTEGER", numpy.array([-(2**31), 2**31 - 1]), [(-(2**31),), (2**31 - 1,)]),
        ("a UINT", numpy.array([0, 2**32 - 1], "u8"), [(0,), (2**32 - 1,)]),
        ("a INTEGER", numpy.array([1, 2], ">i2"), [(1,), (2,)]),
        ("a FLOAT", numpy.array([0.1, numpy.inf, -1e-300]), [(float(numpy.float32(0.1)),), (float("inf"),), (0.0,)]),
        ("a FLOAT", numpy.array([1, 2]), [(1.0,), (2.0,)]),
        ("a DOUBLE", numpy.array([0.5, 2.0], "f4"), [(0.5,), (2.0,)]),
        ("a DOUBLE", [1, 2], [(1.0,), (2.0,)]),
        ("a STRING[5]", ["ab", "abcde", ""], [("ab",), ("abcde",), ("",)]),
        ("a STRING[5]", numpy.array([b"ab", b"abcde"], "S9"), [("ab",), ("abcde",)]),
        ("a STRING[5]", ["\u017c\u00f3\u0142"[:2]], [("\u017c\u00f3",)]),
        ("a INTEGER[2], b INTEGER", [[1, 2, 3], [4, 5, 6]], [(1, 2, 3), (4, 5, 6)]),
        ("a INTEGER[2]", numpy.array([[1, 2], [3, 4]], order="F"), [(1, 2), (3, 4)]),
        ("a INTEGER", numpy.arange(10)[::4], [(0,), (4,), (8,)]),
        ("a INTEGER, b STRING[2]", {"b": ["x", "yz"], "a": [1, 2]}, [(1, "x"), (2, "yz")]),
    ],
)
def test_accepted_conversions(host, fields: str, block, expected) -> None:
    with warnings.catch_warnings():
        warnings.simplefilter("error")
        with host.Engine() as engine:
            engine.compile(plan_of(fields), inputs=["src"])
            engine.push("src", block)
            engine.close_input("src")
            engine.run()
            assert [tuple(row) for row in engine.rows("dst")] == expected


REFUSED = {
    "byte above": ("a BYTE", [1, 256], "record 1 of the block: 256 is outside 0..255"),
    "byte below": ("a BYTE", [-1], "-1 is outside"),
    "integer above": ("a INTEGER", [0, 0, 2**31], "record 2"),
    "uint64 above": ("a INTEGER", numpy.array([2**64 - 1], "u8"), "outside"),
    "uint below": ("a UINT", [-1], "outside"),
    "whole float in an integer": ("a INTEGER", [1.0, 2.0], "INTEGER and takes integers, not float64"),
    "bool in an integer": ("a INTEGER", [True], "takes integers"),
    "float above": ("a FLOAT", [1.0, 1e300], "record 1 of the block: 1e\\+300 is outside the range of FLOAT"),
    "complex": ("a DOUBLE", [1j], "not complex128"),
    "text in a number": ("a DOUBLE", ["1.5"], "takes integers and floating-point"),
    "number in a text": ("a STRING[2]", [1], "takes text or bytes"),
    "text too long": ("a STRING[2]", ["ab", "abc"], "record 1 of the block: .*longer than 2 bytes"),
    "text too long in bytes": ("a STRING[2]", ["\u017c\u00f3"], "longer than 2 bytes"),
    "array element": ("a INTEGER[2]", [[1, 2], [3, 2**40]], "field 'a', record 1"),
    "objects": ("a INTEGER", [None, 1], "no NumPy type"),
    "scalar": ("a INTEGER", 5, "shape \\(\\)"),
    "one dimension for two fields": ("a INTEGER, b INTEGER", [1, 2], "shape \\(records, 2\\)"),
    "too many values": ("a INTEGER, b INTEGER", [[1, 2, 3]], "shape \\(records, 2\\)"),
    "three dimensions": ("a INTEGER[2]", [[[1, 2]]], "shape \\(1, 1, 2\\)"),
    "dense with text": ("a INTEGER, b STRING[2]", [["1", "x"]], "structured array or a mapping"),
    "ragged": ("a INTEGER[2]", [[1, 2], [3]], "not an array"),
    "missing field": ("a INTEGER, b INTEGER", {"a": [1]}, "has fields \\['a'\\], the stream has \\['a', 'b'\\]"),
    "extra field": ("a INTEGER", {"a": [1], "x": [1]}, "has fields"),
    "missing structured field": ("a INTEGER, b INTEGER", numpy.zeros(1, [("a", "i4")]), "has fields"),
    "uneven columns": ("a INTEGER, b INTEGER", {"a": [1, 2], "b": [1]}, "same number of records"),
    "scalar column": ("a INTEGER, b INTEGER", {"a": 1, "b": 2}, "shape \\(\\)"),
    "flat array column": ("a INTEGER[2], b INTEGER", {"a": [1, 2], "b": [1, 2]}, "expected \\(records, 2\\)"),
}


@pytest.mark.parametrize("case", REFUSED)
def test_refused_blocks_change_nothing(host, case: str) -> None:
    fields, block, message = REFUSED[case]
    with host.Engine() as engine:
        engine.compile(plan_of(fields), inputs=["src"])
        room = engine._input_room("src")
        with pytest.raises(host.ConfigError, match=f"stream 'src'.*{message}"):
            engine.push("src", block)
        assert engine._input_room("src") == room
        assert not engine.failed
        # Ten sam blok w run(feed=): odmowa dochodzi do wolajacego, a wejscie zostaje otwarte.
        with pytest.raises(host.ConfigError, match=message):
            engine.run(feed={"src": iter([block])})
        assert (engine.slots_done, engine.pending_inputs, engine.failed) == (0, ["src"], False)
        engine.push("src", numpy.zeros(2, engine.input_dtype("src")))
        assert engine.run() == 2


@pytest.mark.parametrize(
    ("block", "nulls", "message"),
    [
        ([1, 2], [True], "nulls has shape \\(1,\\), the block has \\(2,\\)"),
        ([1, 2], [0, 1], "not bool"),
        ([1, 2], {"x": [True, False]}, "'x', which is not a field"),
        ([1, 2], {"a": [True]}, "for 2 records"),
        ({"a": [1, 2]}, [True, False], "must name them"),
    ],
)
def test_refused_nulls(host, block, nulls, message: str) -> None:
    with host.Engine() as engine:
        engine.compile(DOUBLING, inputs=["src"])
        with pytest.raises(host.ConfigError, match=message):
            engine.push("src", block, nulls=nulls)
        engine.close_input("src")
        assert engine.run() == 0


def test_only_open_inputs_take_records(host, tmp_path: Path) -> None:
    (tmp_path / "data.txt").write_text("1\n2\n")
    plan = DOUBLING + f"DECLARE b INTEGER STREAM filed, 1/2 TEXTFILE '{tmp_path / 'data.txt'}'\nSELECT b STREAM other FROM filed\n"
    with host.Engine() as engine:
        calls = (
            lambda name: engine.push(name, [1]),
            lambda name: engine.input_dtype(name),
            lambda name: engine.close_input(name),
            lambda name: engine.run(feed={name: [1]}),
        )
        for call in calls:
            with pytest.raises(host.ConfigError, match="no plan"):
                call("src")
        engine.compile(plan, inputs=["src"])
        for call in calls:
            for name in ("typo", "filed", "dst"):
                with pytest.raises(host.ConfigError, match=name):
                    call(name)
        with pytest.raises(TypeError, match="maps stream names"):
            engine.run(feed=[1, 2])
        # Odmowa jednego strumienia nie zostawia drugiego podlaczonego.
        with pytest.raises(host.ConfigError):
            engine.run(feed={"src": [7], "typo": [1]})
        engine.push("src", [1, 2])
        engine.close_input("src")
        engine.close_input("src")
        for call in (lambda: engine.push("src", [3]), lambda: engine.push("src", []), lambda: engine.run(feed={"src": [3]})):
            with pytest.raises(host.ConfigError, match="closed"):
                call()
        engine.run()
        assert values(engine, "dst") == [2, 4]


def test_compile_refuses_inputs_it_cannot_serve(host) -> None:
    with host.Engine() as engine:
        for name in ("typo", "dst"):
            with pytest.raises(host.ConfigError, match=f"'{name}' is not a declared stream"):
                engine.compile(DOUBLING, inputs=[name])
        for option in ("LOOP", "HOLD", "DISPOSABLE"):
            with pytest.raises(host.CompileError, match=option):
                engine.compile(DOUBLING.replace("push'", f"push' {option}"), inputs=["src"])
        with pytest.raises(host.ConfigError, match="smaller than one record"):
            engine.compile(DOUBLING, inputs=["src"], input_limit_bytes=4)
        # Sam napis bylby lista liter; nazwa strumienia w nim to pomylka, nie wejscia s, r i c.
        with pytest.raises(TypeError):
            engine.compile(DOUBLING, inputs="src")
        # Plan dla urzadzenia dziala bez edycji, gdy rekordy daje Python.
        device = DOUBLING.replace("BINFILE", "DEVICE")
        with pytest.raises(host.CompileError, match="DEVICE"):
            engine.compile(device)
        engine.compile(device, inputs=["src"])
        assert engine.run(feed={"src": [21]}) == 1
        assert values(engine, "dst") == [42]


# --- napelnienie, wlasnosc pamieci, przerwania ------------------------------------------------


def test_input_full_takes_nothing(host) -> None:
    with host.Engine() as engine:
        # Rekord INTEGER to 4 bajty i bajt bitow NULL.
        engine.compile(DOUBLING, inputs=["src"], input_limit_bytes=3 * 5)
        engine.push("src", [1, 2])
        with pytest.raises(host.InputFull, match="do not fit"):
            engine.push("src", [3, 4])
        assert issubclass(host.InputFull, host.RetractorDBError)
        assert engine.step() == 0
        engine.push("src", [3, 4])
        engine.close_input("src")
        engine.run()
        assert values(engine, "dst") == [2, 4, 6, 8]


def test_the_caller_keeps_its_array(host) -> None:
    buffer = numpy.array([1, 2, 3], "i4")

    def reused():
        for start in range(3):
            buffer[:] = [10 * start + offset for offset in range(3)]
            yield buffer

    with host.Engine() as engine:
        engine.compile(DOUBLING, inputs=["src"])
        engine.push("src", buffer)
        buffer[:] = 0
        engine.close_input("src")
        engine.run()
        assert values(engine, "dst") == [2, 4, 6]

        # Dwa rekordy w kolejce: reszta bloku czeka po stronie Pythona, tez jako kopia.
        engine.compile(DOUBLING, inputs=["src"], input_limit_bytes=2 * 5)
        structured = numpy.zeros(5, engine.input_dtype("src"))
        structured["a"] = range(5)
        engine.run(slots=1, feed={"src": structured})
        structured["a"] = -1
        engine.run()
        assert values(engine, "dst") == [0, 2, 4, 6, 8]

        engine.compile(DOUBLING, inputs=["src"], input_limit_bytes=2 * 5)
        engine.run(feed={"src": reused()})
        assert values(engine, "dst") == [2 * value for value in (0, 1, 2, 10, 11, 12, 20, 21, 22)]


def test_an_iterator_is_asked_only_when_the_slots_need_it(host) -> None:
    asked = []

    def endless():
        value = 0
        while True:
            asked.append(value)
            yield [value, value + 1]
            value += 2

    with host.Engine() as engine:
        engine.compile(DOUBLING, inputs=["src"])
        assert engine.run(slots=3, feed={"src": endless()}) == 3
        assert asked == [0, 2]
        # To, co nie zdazylo wejsc, zostaje przy planie: dalej ida i run(), i step().
        assert engine.run(slots=2) == 2
        assert engine.step() == 5
        assert engine.step() == 6
        assert asked == [0, 2, 4, 6]
        for call in (lambda: engine.push("src", [1]), lambda: engine.run(feed={"src": [1]})):
            with pytest.raises(host.ConfigError, match="still has records"):
                call()
        engine.close_input("src")
        with pytest.raises(host.ConfigError, match="closed"):
            engine.push("src", [1])
        assert engine.run() == 1, "the record already in the queue is still read"
        assert engine.end_of_input
        assert values(engine, "dst") == [2 * value for value in range(8)]


class Blocks:
    """An iterator of blocks that counts how often it was asked, and may end with an error."""

    def __init__(self, *blocks, error: Exception | None = None) -> None:
        self.blocks = iter(blocks)
        self.error = error
        self.asked = 0

    def __iter__(self) -> Blocks:
        return self

    def __next__(self):
        self.asked += 1
        for block in self.blocks:
            return block
        raise self.error or StopIteration


# Oba wejscia sa potrzebne w kazdym slocie, a silnik pyta je w kolejnosci fast, slow.
SAME_RATE = TWO_RATES.replace("3/2", "1/2")


@pytest.mark.parametrize("error", [None, ValueError("asked after the end of the plan")], ids=["equal", "error"])
@pytest.mark.parametrize("last", ["run", "step"])
def test_no_iterator_is_asked_after_the_plan_ends(host, last: str, error: Exception | None) -> None:
    fast, slow = Blocks([1]), Blocks([2], error=error)
    with host.Engine() as engine:
        engine.compile(SAME_RATE, inputs=["fast", "slow"])
        if last == "run":
            assert engine.run(feed={"fast": fast, "slow": slow}) == 1
        else:
            assert engine.run(slots=1, feed={"fast": fast, "slow": slow}) == 1
            assert not engine.end_of_input, "the end of fast is not known yet"
            assert engine.step() is None
        for _ in range(2):
            assert (engine.slots_done, engine.end_of_input, engine.pending_inputs) == (1, True, [])
            assert (fast.asked, slow.asked) == (2, 1)
            assert engine.run() == 0
            assert engine.step() is None
        assert values(engine, "fast_dst") == [2]
        assert values(engine, "slow_dst") == [4]


def test_an_empty_first_input_leaves_the_second_unasked(host) -> None:
    fast, slow = Blocks(), Blocks([2])
    with host.Engine() as engine:
        engine.compile(SAME_RATE, inputs=["fast", "slow"])
        assert engine.run(feed={"fast": fast, "slow": slow}) == 0
        assert engine.end_of_input
        assert (fast.asked, slow.asked) == (1, 0)


def test_a_closed_input_does_not_stop_the_others_without_until_eof(host) -> None:
    fast, slow = Blocks([1]), Blocks([2], [3], [4], [5])
    with host.Engine() as engine:
        engine.compile(SAME_RATE, until_eof=False, inputs=["fast", "slow"])
        assert engine.run(slots=3, feed={"fast": fast, "slow": slow}) == 3
        assert (fast.asked, slow.asked) == (2, 3)
        assert engine.run(slots=1) == 1, "the block after the slot limit is still there"
        assert not engine.end_of_input
        assert values(engine, "fast_dst") == [2, None, None, None]
        assert values(engine, "slow_dst") == [4, 6, 8, 10]


def test_an_error_before_the_end_of_the_plan_reaches_the_caller(host) -> None:
    fast, slow = Blocks([1], [3]), Blocks([2], error=ValueError("sensor unplugged"))
    with host.Engine() as engine:
        engine.compile(SAME_RATE, inputs=["fast", "slow"])
        with pytest.raises(ValueError, match="sensor unplugged"):
            engine.run(feed={"fast": fast, "slow": slow})
        assert (engine.slots_done, engine.end_of_input, engine.pending_inputs) == (1, False, ["slow"])
        # Rekord fast podany przed wyjatkiem nie przepada.
        engine.push("slow", [4])
        assert engine.run() == 1
        assert values(engine, "fast_dst") == [2, 6]
        assert values(engine, "slow_dst") == [4, 8]


@pytest.mark.parametrize("until_eof", [True, False])
def test_an_iterator_may_close_another_input(host, until_eof: bool) -> None:
    def closing():
        yield [1]
        engine.close_input("slow")
        yield [2]
        yield [3]

    slow = Blocks([10], [20])
    with host.Engine() as engine:
        engine.compile(SAME_RATE, until_eof=until_eof, inputs=["fast", "slow"])
        assert engine.run(slots=3, feed={"fast": closing(), "slow": slow}) == (1 if until_eof else 3)
        assert engine.end_of_input == until_eof
        assert slow.asked == 1
        assert values(engine, "slow_dst") == ([20] if until_eof else [20, None, None])


@pytest.mark.parametrize("ending", ["compile", "close", "with"])
def test_a_new_plan_does_not_inherit_the_feed(host, ending: str) -> None:
    released = []

    def endless():
        try:
            while True:
                yield [1]
        finally:
            released.append(True)

    engine = host.Engine()
    with engine:
        engine.compile(DOUBLING, inputs=["src"])
        engine.run(slots=2, feed={"src": endless()})
        assert not released
        if ending == "close":
            engine.close()
        elif ending == "compile":
            engine.compile(DOUBLING, inputs=["src"])
            assert engine.run() == 0
            assert engine.pending_inputs == ["src"]
    assert released


def test_an_exception_from_the_iterator_leaves_the_plan_usable(host) -> None:
    def failing():
        yield [1, 2]
        raise RuntimeError("sensor unplugged")

    with host.Engine() as engine:
        engine.compile(TWO_RATES, inputs=["fast", "slow"])
        with pytest.raises(RuntimeError, match="sensor unplugged"):
            engine.run(feed={"fast": failing(), "slow": iter([[100], [200]])})
        assert engine.slots_done == 2
        assert not engine.failed and not engine.end_of_input
        # fast wraca do uzytkownika, slow dalej idzie ze swojego iteratora.
        engine.push("fast", [3, 4, 5, 6, 7])
        assert engine.run() == 4
        assert engine.end_of_input
        assert values(engine, "fast_dst") == [2, 4, 6, 8, 10, 12]
        assert values(engine, "slow_dst") == [200, 400]


def test_interrupted_feed_goes_on(host) -> None:
    """The stop button in the middle of a large array loses no record and repeats none."""
    import _thread

    data = numpy.arange(150_000) % 1000
    with host.Engine() as engine:
        engine.compile(DOUBLING, inputs=["src"], input_limit_bytes=1000 * 5)
        timer = threading.Timer(0.1, _thread.interrupt_main)
        timer.start()
        try:
            with pytest.raises(KeyboardInterrupt):
                engine.run(feed={"src": data})
        finally:
            timer.cancel()
        assert 0 < engine.slots_done < len(data)
        engine.run()
        assert engine.end_of_input
        assert numpy.array_equal(engine.to_numpy("dst", dtype="int64")[:, 0], 2 * data)


@pytest.mark.skipif(not sys.platform.startswith("linux"), reason="RLIMIT_AS is enforced on Linux only")
def test_no_memory_in_push_is_a_memory_error(host, module_root: Path) -> None:
    """MemoryError from the queue itself, and the module is not tainted as after a K1."""
    program = f"""
import resource, sys
sys.path.insert(0, {str(module_root)!r})
import numpy
import retractordb as rdb
engine = rdb.Engine()
engine.compile({DOUBLING!r}, inputs=["src"], input_limit_bytes=1 << 30)
engine.push("src", [1, 2])
records = numpy.zeros(200 << 20, "u1")
used = int(open("/proc/self/statm").read().split()[0]) * resource.getpagesize()
hard = resource.getrlimit(resource.RLIMIT_AS)[1]
resource.setrlimit(resource.RLIMIT_AS, (used + (100 << 20), hard))
try:
    engine._push("src", records)
    raise SystemExit("push found the memory")
except MemoryError:
    pass
resource.setrlimit(resource.RLIMIT_AS, (hard, hard))
engine.push("src", [3])
engine.close_input("src")
engine.run()
print([row[0] for row in engine.rows("dst")])
"""
    result = subprocess.run([sys.executable, "-c", program], capture_output=True, text=True, timeout=120, check=False,
                            env=dict(os.environ, OPENBLAS_NUM_THREADS="1"))
    assert result.returncode == 0, f"stdout: {result.stdout}\nstderr: {result.stderr}"
    assert result.stdout.strip() == "[2, 4, 6]"


def test_deprecation_warning_points_at_the_caller(rdb, tmp_path: Path) -> None:
    """Python shows a DeprecationWarning only for code in ``__main__``, so the frame matters."""
    (tmp_path / "data.txt").write_text("1\n")
    with rdb.Engine() as engine:
        with pytest.warns(DeprecationWarning) as caught:
            engine.compile(f"DECLARE a INTEGER STREAM src, 1 FILE '{tmp_path / 'data.txt'}'\nSELECT a STREAM dst FROM src\n")
        assert [item.filename for item in caught] == [__file__]
