"""DeviceWindowLoader: the windows of ``Engine.window()``, cut on the device instead of the host.

The CPU is a device like any other for the loader, so every machine checks the contract.
The same tests run a second time on the accelerator this torch can use (CUDA, MPS).
``RDB_TORCH_DEVICE`` names a device that has to be there: its absence is then a failure,
not a skip.
"""

from __future__ import annotations

import gc
import os
import warnings
from pathlib import Path
from types import SimpleNamespace

import pytest

numpy = pytest.importorskip("numpy")
torch = pytest.importorskip("torch")

SOURCE_ROWS = 60
FIELDS = ["dst_0", "dst_1"]
ITEM_BYTES = 2 * 4  # dwie wartosci float32 na rekord


def pair_plan(directory: Path) -> str:
    # Dwie wartosci na rekord, druga niecalkowita: w float32 kazdy rekord ma inne bity, wiec
    # zamiana kolejnosci okien albo rekordow nie przejdzie niezauwazona.
    source = directory / "pairs.txt"
    source.write_text("".join(f"{value} {value * 0.37:.4f}\n" for value in range(1, SOURCE_ROWS + 1)))
    return f"DECLARE a INTEGER, b DOUBLE STREAM src, 1/2 TEXTFILE '{source}'\nSELECT a*2, b/3 STREAM dst FROM src\n"


def accelerator() -> torch.device | None:
    name = os.environ.get("RDB_TORCH_DEVICE")
    if name:
        # Jawnie nazwane urzadzenie musi dzialac: wyjatek stad to blad odbioru, nie skip.
        torch.empty(1, device=name)
        return torch.device(name)
    return torch.accelerator.current_accelerator() if torch.accelerator.is_available() else None


@pytest.fixture
def accelerated() -> torch.device:
    found = accelerator()
    if found is None:
        pytest.skip("this torch has no accelerator (CUDA, MPS); RDB_TORCH_DEVICE names one that must be there")
    return found


@pytest.fixture(params=["cpu", "accelerator"])
def device(request) -> torch.device:
    return torch.device("cpu") if request.param == "cpu" else request.getfixturevalue("accelerated")


@pytest.fixture
def engine(rdb, tmp_path: Path):
    # until_eof=False: zrodlo zawija sie, wiec test sam decyduje, ile rekordow powstalo.
    with rdb.Engine() as engine:
        engine.compile(pair_plan(tmp_path), until_eof=False)
        yield engine


def loader_for(engine, device, **options):
    from retractordb.torch import DeviceWindowLoader

    options.setdefault("fields", FIELDS)
    options.setdefault("shuffle", False)
    return DeviceWindowLoader(engine, options.pop("stream", "dst"), device=device, **options)


def stacked(loader):
    """All batches of one epoch, on the host: ``(n_windows, window, n_values)``."""
    batches = list(loader)
    assert len(batches) == len(loader)
    assert all(batch.device.type == loader.device.type and batch.dtype == loader.dtype for batch in batches)
    if not batches:
        return numpy.empty((0, loader.window, len(loader.fields)), dtype=numpy.float32)
    return numpy.concatenate([batch.cpu().numpy() for batch in batches])


def reference(engine, size: int, stride: int = 1, dtype: str = "float32", stream: str = "dst", fields=FIELDS):
    return engine.window(stream, fields=fields, size=size, stride=stride, dtype=dtype).to_numpy()


def assert_same_bits(got, expected) -> None:
    assert got.shape == expected.shape
    assert got.dtype == expected.dtype
    # Bajty, nie wartosci: NaN nie jest rowny sobie, a kontrakt mowi o kopii bit w bit.
    assert got.tobytes() == expected.tobytes()


@pytest.mark.parametrize("size,stride", [(1, 1), (3, 1), (3, 2), (5, 3), (8, 9), (23, 1), (24, 1)])
def test_windows_equal_engine_window_bit_for_bit(engine, device, size: int, stride: int) -> None:
    engine.run(slots=23)
    loader = loader_for(engine, device, window=size, stride=stride, batch_size=4)
    expected = reference(engine, size, stride)
    assert loader.window_count == len(expected)
    assert_same_bits(stacked(loader), expected)
    assert all(tuple(batch.shape[1:]) == (size, 2) and 1 <= batch.shape[0] <= 4 for batch in loader)


@pytest.mark.parametrize("dtype", ["float32", "float64", "int32", "int64"])
@pytest.mark.parametrize("batch_size", [1, 5, 256])
def test_every_engine_dtype_arrives_unconverted(engine, dtype: str, batch_size: int) -> None:
    engine.run(slots=17)
    loader = loader_for(engine, "cpu", fields=["dst_0"], window=4, stride=2, batch_size=batch_size,
                        dtype=getattr(torch, dtype))
    batches = list(loader)
    assert batches[0].dtype == getattr(torch, dtype)
    expected = reference(engine, 4, 2, dtype, fields=["dst_0"])
    assert_same_bits(numpy.concatenate([batch.numpy() for batch in batches]), expected)


def test_array_fields_and_nulls_travel_as_the_engine_gives_them(rdb, tmp_path: Path) -> None:
    source = tmp_path / "rows.txt"
    source.write_text("1 2 10\n3 4 abc\n5 6 30\n7 8 40\n")
    with rdb.Engine() as engine:
        engine.compile(f"DECLARE a INTEGER[2], b DOUBLE STREAM src, 1 TEXTFILE '{source}'\n"
                       "SELECT AVG(a[0]:3) STREAM dst FROM src")
        engine.run(slots=3)
        loader = loader_for(engine, "cpu", stream="src", fields=["b", "a"], window=2)
        expected = reference(engine, 2, stream="src", fields=["b", "a"])
        assert numpy.isnan(expected).any() and expected.shape[2] == 3
        assert_same_bits(stacked(loader), expected)


def test_empty_and_short_streams_give_no_batches(engine, device) -> None:
    loader = loader_for(engine, device, window=5, batch_size=2)
    assert (loader.record_count, loader.window_count, len(loader)) == (0, 0, 0)
    assert list(loader) == []

    engine.run(slots=4)
    assert loader.refresh() == 4
    # Cztery rekordy, okno piec: zero batchy, nie blad - petla treningowa o to pyta.
    assert (loader.record_count, loader.window_count, len(loader)) == (4, 0, 0)
    assert list(loader) == []

    engine.run(slots=1)
    assert loader.refresh() == 1
    assert_same_bits(stacked(loader), reference(engine, 5))


@pytest.mark.parametrize("stride", [1, 3])
def test_refresh_after_several_runs_equals_a_full_read(engine, device, stride: int) -> None:
    loader = loader_for(engine, device, window=4, stride=stride, batch_size=7)
    read = 0
    # Male i duze porcje na zmiane: blok na urzadzeniu rosnie kilka razy, raz nie dostaje nic.
    for slots in [1, 2, 0, 3, 5, 8, 1, 13, 21]:
        engine.run(slots=slots)
        assert loader.refresh() == slots
        read += slots
        assert loader.record_count == read == engine.record_count("dst")
        assert_same_bits(stacked(loader), reference(engine, 4, stride))
    assert loader.first_record == 0
    assert loader.transferred_bytes == read * ITEM_BYTES


def test_an_epoch_keeps_the_records_it_started_with(engine, device) -> None:
    engine.run(slots=10)
    loader = loader_for(engine, device, window=3, batch_size=2)
    before = reference(engine, 3)
    epoch = iter(loader)
    first = next(epoch)
    # refresh() w trakcie epoki dopisuje rekordy, a potem zaklada wiekszy blok. Epoka idzie
    # dalej po rekordach z chwili iter(), a oddany juz batch sie nie zmienia.
    for slots in [1, 30]:
        engine.run(slots=slots)
        loader.refresh()
    rest = [batch.cpu().numpy() for batch in epoch]
    assert_same_bits(numpy.concatenate([first.cpu().numpy(), *rest]), before)
    assert_same_bits(stacked(loader), reference(engine, 3))


def test_batches_are_copies_and_the_records_outlive_the_engine(rdb, tmp_path: Path, device) -> None:
    engine = rdb.Engine()
    engine.compile(pair_plan(tmp_path), until_eof=False)
    engine.run(slots=12)
    loader = loader_for(engine, device, window=3, batch_size=4)
    expected = reference(engine, 3)
    for batch in loader:
        batch.zero_()
    assert_same_bits(stacked(loader), expected)
    # Iteracja nie dotyka silnika: rekordy sa juz na urzadzeniu jako kopia.
    engine.close()
    del engine
    gc.collect()
    assert_same_bits(stacked(loader), expected)
    assert len(loader) == 3


def test_shuffle_is_a_permutation_repeatable_with_a_generator(engine, device) -> None:
    engine.run(slots=40)
    expected = reference(engine, 3)

    def shuffled(seed: int):
        generator = torch.Generator(device=device).manual_seed(seed)
        return loader_for(engine, device, window=3, batch_size=8, shuffle=True, generator=generator)

    one, two = shuffled(7), shuffled(7)
    first_epoch = stacked(one)
    assert_same_bits(stacked(two), first_epoch)
    assert first_epoch.tobytes() != expected.tobytes()
    # Te same okna co bez tasowania, w innej kolejnosci.
    assert sorted(window.tobytes() for window in first_epoch) == sorted(window.tobytes() for window in expected)
    # Generator idzie dalej: druga epoka to inna kolejnosc, ta sama w obu loaderach.
    second_epoch = stacked(one)
    assert second_epoch.tobytes() != first_epoch.tobytes()
    assert_same_bits(stacked(two), second_epoch)
    assert stacked(shuffled(8)).tobytes() != first_epoch.tobytes()


def test_len_counts_batches_with_and_without_drop_last(engine, device) -> None:
    engine.run(slots=11)
    kept = loader_for(engine, device, window=3, batch_size=4)
    dropped = loader_for(engine, device, window=3, batch_size=4, drop_last=True)
    # Dziewiec okien po cztery: 4 + 4 + 1.
    assert [batch.shape[0] for batch in kept] == [4, 4, 1] and len(kept) == 3
    assert [batch.shape[0] for batch in dropped] == [4, 4] and len(dropped) == 2
    assert_same_bits(stacked(dropped), reference(engine, 3)[:8])


@pytest.mark.parametrize("window,stride,max_records", [(3, 1, 10), (4, 3, 20), (4, 3, 19), (2, 10, 5), (5, 4, 5)])
def test_max_records_keeps_the_newest_records_and_the_window_phase(
    engine, device, window: int, stride: int, max_records: int
) -> None:
    def expected():
        # Strumien na dysku trzyma wszystko, wiec Engine.window() daje okna od rekordu 0.
        # Loader ma z nich te, ktore zaczynaja sie nie wczesniej niz jego pierwszy rekord.
        total = engine.record_count("dst")
        first = -(-max(0, total - max_records) // stride) * stride
        return first, reference(engine, window, stride)[first // stride:]

    engine.run(slots=37)
    loader = loader_for(engine, device, window=window, stride=stride, batch_size=3, max_records=max_records)
    # Rekordy, ktore i tak by odpadly, nie sa nawet czytane.
    assert loader.transferred_bytes == loader.record_count * ITEM_BYTES
    for slots in [0, 1, 2, 9, 1, 30, 4]:
        engine.run(slots=slots)
        assert loader.refresh() == slots
        first, windows = expected()
        assert loader.record_count == max(0, engine.record_count("dst") - first) <= max_records
        if loader.record_count:
            assert loader.first_record == first
        assert_same_bits(stacked(loader), windows)


def test_retention_gap_is_refused_and_changes_nothing(engine, device) -> None:
    from retractordb.torch import RetentionGap

    engine.run(slots=5)
    # Zrodlo deklarowane trzyma tylko ogon: tutaj jeden rekord.
    loader = loader_for(engine, device, stream="src", fields=["a", "b"], window=1)
    assert loader.first_record == engine.retained_from("src") > 0
    held = stacked(loader)
    assert len(held) == loader.record_count == 1

    engine.run(slots=1)
    assert loader.refresh() == 1
    held = stacked(loader)

    engine.run(slots=10)
    assert engine.retained_from("src") > loader.first_record + loader.record_count
    for _ in range(2):
        with pytest.raises(RetentionGap, match="no longer keeps records"):
            loader.refresh()
        assert loader.record_count == 2
        assert_same_bits(stacked(loader), held)
    assert issubclass(RetentionGap, IndexError)
    # Nowy loader zaczyna za luka, od najstarszego rekordu, ktory strumien jeszcze ma.
    fresh = loader_for(engine, device, stream="src", fields=["a", "b"], window=1)
    assert fresh.first_record == engine.retained_from("src")


def test_segments_removed_by_disk_retention_are_a_retention_gap(rdb, tmp_path: Path, device) -> None:
    from retractordb.torch import RetentionGap, StreamDataset

    source = tmp_path / "numbers.txt"
    source.write_text("".join(f"{value}\n" for value in range(50)))
    with rdb.Engine() as engine:
        engine.compile(f"DECLARE a INTEGER STREAM src, 1 TEXTFILE '{source}'\n"
                       "SELECT a STREAM dst FROM src RETENTION 10 2\n")
        engine.run(slots=5)
        old = loader_for(engine, device, fields=["dst_0"], window=1)
        held = stacked(old)
        assert held.ravel().tolist() == [0, 1, 2, 3, 4]

        engine.run(slots=35)
        for _ in range(2):
            with pytest.raises(RetentionGap, match=r"no longer keeps records 5\.\.19"):
                old.refresh()
            assert (old.first_record, old.record_count, old.transferred_bytes) == (0, 5, 5 * 4)
            assert_same_bits(stacked(old), held)

        fresh = loader_for(engine, device, fields=["dst_0"], window=1)
        assert (fresh.first_record, fresh.window_count) == (20, 20)
        assert stacked(fresh).ravel().tolist() == list(range(20, 40))
        dataset = StreamDataset(engine, "dst", fields=["dst_0"], window=5)
        assert len(dataset) == 16
        assert next(iter(dataset)).ravel().tolist() == [20, 21, 22, 23, 24]

        # Segment usuniety juz po odczycie nie jest luka: loader ma jego rekordy na urzadzeniu.
        engine.run(slots=5)
        assert engine.retained_from("dst") == 30
        assert fresh.refresh() == 5
        assert stacked(fresh).ravel().tolist() == list(range(20, 45))


def recompile(engine, plan: str) -> None:
    engine.compile(plan, until_eof=False)


def recompile_with_a_syntax_error(engine, plan: str) -> None:
    with pytest.raises(ValueError):
        engine.compile("SELEKT nonsense FROM nowhere\n")
    assert not engine.has_plan


def recompile_with_warnings_as_errors(engine, plan: str) -> None:
    # Ostrzezenie wychodzi z compile() juz po zbudowaniu planu: jest wyjatek i jest nowy plan.
    with warnings.catch_warnings():
        warnings.simplefilter("error", DeprecationWarning)
        with pytest.raises(DeprecationWarning):
            engine.compile(plan.replace("TEXTFILE", "FILE"), until_eof=False)
    assert engine.has_plan


@pytest.mark.parametrize(
    "compile_again,slots",
    [
        pytest.param(recompile, 2, id="fewer records"),
        pytest.param(recompile, 9, id="as many records"),
        pytest.param(recompile, 14, id="more records"),
        pytest.param(recompile_with_a_syntax_error, 0, id="failed compile"),
        pytest.param(recompile_with_warnings_as_errors, 14, id="warnings as errors"),
    ],
)
def test_a_plan_compiled_again_is_refused(engine, tmp_path: Path, compile_again, slots: int) -> None:
    from retractordb.torch import RetentionGap

    engine.run(slots=9)
    loader = loader_for(engine, "cpu", window=3)
    held = stacked(loader)
    # Inny mnoznik niz w pierwszym planie: rekord nowego planu w loaderze zmienilby bajty.
    plan = pair_plan(tmp_path).replace("a*2", "a*200")
    compile_again(engine, plan)
    if engine.has_plan:
        engine.run(slots=slots)
    for _ in range(2):
        with pytest.raises(IndexError, match="compiled again") as refused:
            loader.refresh()
        assert not isinstance(refused.value, RetentionGap)
        assert (loader.record_count, loader.transferred_bytes) == (9, 9 * ITEM_BYTES)
        assert_same_bits(stacked(loader), held)

    # Nowy loader nalezy do nowego planu i czyta tylko jego rekordy.
    recompile(engine, plan)
    engine.run(slots=5)
    fresh = loader_for(engine, "cpu", window=3)
    engine.run(slots=2)
    assert fresh.refresh() == 2
    assert_same_bits(stacked(fresh), reference(engine, 3))


def test_arguments_are_checked_before_the_engine_is_read(engine) -> None:
    from retractordb.torch import DeviceWindowLoader

    def refused(match: str, **options) -> None:
        options = {"fields": FIELDS, "window": 3, "device": "cpu", **options}
        # None w miejscu silnika: blad argumentu musi przyjsc, zanim cokolwiek go dotknie.
        with pytest.raises(ValueError, match=match):
            DeviceWindowLoader(None, "dst", **options)

    refused("window must be positive", window=0)
    refused("stride must be positive", stride=0)
    refused("batch_size must be positive", batch_size=0)
    refused("dtype must be one of", dtype=torch.float16)
    refused("holds no window", max_records=2)
    refused("MPS.*float64.*float32", device="mps", dtype=torch.float64)
    refused("generator lives on cuda, the loader on cpu", generator=SimpleNamespace(device=torch.device("cuda")))
    # Bez tasowania generator nie jest uzywany, wiec jego urzadzenie nie ma znaczenia.
    loader_for(engine, "cpu", window=3, generator=SimpleNamespace(device=torch.device("cuda")))

    with pytest.raises(KeyError):
        loader_for(engine, "cpu", fields=["nope"], window=3)
    with pytest.raises(KeyError):
        loader_for(engine, "cpu", stream="typo", window=3)


def test_a_dataloader_worker_is_refused_before_touching_the_engine(engine, monkeypatch) -> None:
    engine.run(slots=6)
    loader = loader_for(engine, "cpu", window=3)
    monkeypatch.setattr(torch.utils.data, "get_worker_info", lambda: object())
    engine.close()
    with pytest.raises(ValueError, match="worker"):
        loader.refresh()
    with pytest.raises(ValueError, match="worker"):
        loader_for(engine, "cpu", window=3)
    # To, co juz jest na urzadzeniu, zostaje do uzycia.
    assert len(stacked(loader)) == 4


def test_default_device_is_the_accelerator_or_the_cpu(engine) -> None:
    engine.run(slots=6)
    found = torch.accelerator.current_accelerator() if torch.accelerator.is_available() else None
    loader = loader_for(engine, None, window=3)
    assert loader.device.type == ("cpu" if found is None else found.type)
    assert all(batch.device.type == loader.device.type for batch in loader)
    assert "DeviceWindowLoader('dst'" in repr(loader) and "records=6" in repr(loader)


def test_a_default_device_of_the_user_does_not_break_the_loader(engine, device) -> None:
    engine.run(slots=12)
    # To samo robi torch.set_default_device(): tensor bez jawnego device= powstaje na tym urzadzeniu,
    # a na CUDA bufor posredni musi zostac w pamieci hosta, bo tylko ja mozna przypiac.
    with torch.device(device):
        loader = loader_for(engine, device, window=3, batch_size=4)
        assert_same_bits(stacked(loader), reference(engine, 3))


def test_a_cpu_generator_is_refused_on_the_accelerator(engine, accelerated) -> None:
    if accelerated.type == "cpu":
        return  # RDB_TORCH_DEVICE=cpu: generator i loader sa na tym samym urzadzeniu
    with pytest.raises(ValueError, match=f"generator lives on cpu, the loader on {accelerated.type}"):
        loader_for(engine, accelerated, window=3, shuffle=True, generator=torch.Generator())


def test_batches_feed_a_training_step_on_the_device(engine, device) -> None:
    engine.run(slots=30)
    loader = loader_for(engine, device, window=6, batch_size=8, shuffle=True)
    model = torch.nn.Sequential(torch.nn.Flatten(), torch.nn.Linear(6 * 2, 1)).to(device)
    optimizer = torch.optim.SGD(model.parameters(), lr=1e-4)
    losses = []
    for batch in loader:
        optimizer.zero_grad()
        loss = model(batch).square().mean()
        loss.backward()
        optimizer.step()
        losses.append(loss.item())
    assert len(losses) == len(loader) == 4
    assert all(numpy.isfinite(losses))
