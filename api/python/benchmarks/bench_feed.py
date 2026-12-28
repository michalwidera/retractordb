"""Feed benchmark: windows of one stream from the engine to training batches on a device.

Two paths give the same windows of the same records:

``dataset``  ``StreamDataset`` + ``DataLoader(num_workers=0)``, each batch moved to the device
``loader``   ``DeviceWindowLoader``

For every pair of record count and window size, and for each path, a fresh interpreter
that holds nothing else measures

- windows per second in the first epoch, from the engine to the last batch on the device,
  and in the epoch after it (feed only, no model): ``dataset`` reads the stream again in
  every epoch, ``loader`` asks only for the records that came since;
- the bytes that go to the device in each of the two epochs: the batches for ``dataset``
  (on the CPU nothing is transferred, so it is the size of the batches), the records for
  ``loader``;
- the peak of host memory in the first epoch: how far the resident set of the process grew
  (``ru_maxrss``) over its level after the engine ran and the path was warmed up;
- the time of one training step of a small model in a later epoch, with the feed included.

The table puts these next to the size of the records and of all the windows, and the closing
lines compare the configurations: transfer and memory of ``loader`` follow the records, those
of ``dataset`` the windows. Windows per second are a measurement under the printed
conditions, not a threshold. With unified memory (MPS) the resident set holds the device
block too.

    python api/python/benchmarks/bench_feed.py                      # accelerator, or the CPU
    python api/python/benchmarks/bench_feed.py --device mps --json feed-mps.json

``RDB_PYTHON_MODULE_DIR`` names the build whose ``retractordb`` is measured (as in the tests);
without it the installed package is. This measures the library, not the engine: it stays
out of trend.py.
"""

from __future__ import annotations

import argparse
import gc
import json
import os
import platform
import resource
import subprocess
import sys
import tempfile
import time
from pathlib import Path

PATHS = ("dataset", "loader")
WARMUP_RECORDS = 2048


def import_modules():
    declared = os.environ.get("RDB_PYTHON_MODULE_DIR")
    if declared:
        sys.path.insert(0, declared)
    import numpy
    import retractordb
    import retractordb.torch
    import torch

    return numpy, torch, retractordb


def synchronize(torch, device) -> None:
    """Wait for the device: its work is queued, and the clock must not stop before it ends."""
    if device.type == "cuda":
        torch.cuda.synchronize(device)
    elif device.type == "mps":
        torch.mps.synchronize()
    elif device.type != "cpu":
        torch.accelerator.synchronize(device)


def resident_peak() -> int:
    """Highest resident set size of this process so far, in bytes."""
    peak = resource.getrusage(resource.RUSAGE_SELF).ru_maxrss
    return peak if sys.platform == "darwin" else peak * 1024  # macOS podaje bajty, Linux kilobajty


def environment(device_name: str | None) -> dict:
    numpy, torch, retractordb = import_modules()
    device = torch.device(device_name or "cpu")
    if not device_name and torch.accelerator.is_available():
        device = torch.accelerator.current_accelerator()
    if device.type == "cuda":
        hardware = f"{torch.cuda.get_device_name(device)}, CUDA {torch.version.cuda}"
    elif device.type == "mps":
        hardware = f"{platform.machine()}, macOS {platform.mac_ver()[0]}"
    else:
        hardware = f"{platform.machine()}, {os.cpu_count()} CPUs"
    return {
        "device": str(device),
        "hardware": hardware,
        "platform": platform.platform(),
        "python": platform.python_version(),
        "numpy": numpy.__version__,
        "torch": torch.__version__,
        "core": retractordb._core.__file__,
        "host_input": bool(retractordb._core.HOST_INPUT),
    }


def write_source(path: Path, records: int, values: int) -> None:
    """``records`` rows of ``values`` doubles, as a BINFILE source reads them."""
    import numpy

    path.write_bytes(numpy.random.default_rng(468).standard_normal((records, values)).astype("<f8").tobytes())


def measure(path: str, device_name: str, source: Path, warmup: Path, window: int, stride: int, values: int,
            batch_size: int) -> dict:
    """One path on one source, in this process."""
    _, torch, retractordb = import_modules()
    from retractordb.torch import DeviceWindowLoader, StreamDataset

    device = torch.device(device_name)
    fields = [f"dst_{index}" for index in range(values)]
    names = [f"v{index}" for index in range(values)]
    collated = 0

    def ran(file: Path):
        """An engine that has read ``file`` to its end: one record of ``dst`` per row."""
        engine = retractordb.Engine()
        engine.compile(
            f"DECLARE {', '.join(name + ' DOUBLE' for name in names)} STREAM src, 1 BINFILE '{file}'\n"
            f"SELECT {', '.join(names)} STREAM dst FROM src\n"
        )
        engine.run()
        if engine.record_count("dst") * values * 8 != file.stat().st_size:
            raise SystemExit(f"the stream does not hold the records of {file}")
        return engine

    def feed(engine):
        """What the training loop iterates, epoch after epoch."""
        if path == "loader":
            return DeviceWindowLoader(
                engine, "dst", fields=fields, window=window, stride=stride, batch_size=batch_size,
                device=device, shuffle=False,
            )
        dataset = StreamDataset(engine, "dst", fields=fields, window=window, stride=stride)
        return torch.utils.data.DataLoader(dataset, batch_size=batch_size, num_workers=0)

    def epoch(batches):
        """Batches of one epoch, on the device, with the records the engine has by now."""
        nonlocal collated
        if path == "loader":
            # Odpowiednik ponownego czytania strumienia przez StreamDataset: tylko nowe rekordy.
            batches.refresh()
            yield from batches
        else:
            for batch in batches:
                collated += batch.numel() * batch.element_size()
                yield batch.to(device)

    def sent(batches) -> int:
        return batches.transferred_bytes if path == "loader" else collated

    def feed_once(batches) -> tuple[int, int]:
        windows = count = 0
        for batch in epoch(batches):
            windows += batch.shape[0]
            count += 1
        synchronize(torch, device)
        return windows, count

    model = torch.nn.Sequential(
        torch.nn.Flatten(), torch.nn.Linear((window - 1) * values, 64), torch.nn.ReLU(), torch.nn.Linear(64, 1)
    ).to(device)
    optimizer = torch.optim.SGD(model.parameters(), lr=1e-3)

    def train_once(batches) -> int:
        steps = 0
        for batch in epoch(batches):
            # Cel z samego okna: ostatni rekord przewidywany z poprzednich. Liczy sie czas kroku.
            optimizer.zero_grad()
            loss = torch.nn.functional.mse_loss(model(batch[:, :-1, :]), batch[:, -1, :1])
            loss.backward()
            optimizer.step()
            steps += 1
        synchronize(torch, device)
        return steps

    # Rozgrzewka na malym strumieniu: pierwsze uzycie urzadzenia, kodu sciezki i jader modelu
    # nie nalezy do pomiaru, a szczyt pamieci sprzed pomiaru ma nie zaslaniac tego, co mierzymy.
    with ran(warmup) as small:
        batches = feed(small)
        feed_once(batches)
        train_once(batches)

    with ran(source) as engine:
        records = engine.record_count("dst")
        collated = 0
        gc.collect()
        before = resident_peak()
        started = time.perf_counter()
        batches = feed(engine)
        windows, count = feed_once(batches)
        first_seconds = time.perf_counter() - started
        grown = resident_peak() - before
        first_bytes = sent(batches)

        started = time.perf_counter()
        feed_once(batches)
        next_seconds = time.perf_counter() - started
        next_bytes = sent(batches) - first_bytes

        started = time.perf_counter()
        steps = train_once(batches)
        train_seconds = time.perf_counter() - started

    return {
        "path": path,
        "records": records,
        "window": window,
        "stride": stride,
        "values": values,
        "batch_size": batch_size,
        "windows": windows,
        "batches": count,
        "record_bytes": records * values * 4,
        "window_bytes": windows * window * values * 4,
        "first_epoch_windows_per_second": windows / first_seconds if first_seconds else 0.0,
        "next_epoch_windows_per_second": windows / next_seconds if next_seconds else 0.0,
        "first_epoch_bytes_to_device": first_bytes,
        "next_epoch_bytes_to_device": next_bytes,
        "resident_growth_bytes": grown,
        "step_milliseconds": 1000 * train_seconds / steps if steps else 0.0,
    }


def megabytes(count: float) -> str:
    return f"{count / 1e6:.1f}"


def report(results: list[dict]) -> list[str]:
    header = ("path", "records", "window", "windows", "records MB", "windows MB", "first epoch w/s", "next epoch w/s",
              "to device MB", "next epoch MB", "host growth MB", "step ms")
    rows = [header]
    for row in results:
        rows.append((
            row["path"], str(row["records"]), str(row["window"]), str(row["windows"]),
            megabytes(row["record_bytes"]), megabytes(row["window_bytes"]),
            f"{row['first_epoch_windows_per_second']:.0f}", f"{row['next_epoch_windows_per_second']:.0f}",
            megabytes(row["first_epoch_bytes_to_device"]), megabytes(row["next_epoch_bytes_to_device"]),
            megabytes(row["resident_growth_bytes"]), f"{row['step_milliseconds']:.2f}",
        ))
    widths = [max(len(row[column]) for row in rows) for column in range(len(header))]
    return ["  ".join(cell.ljust(width) if column == 0 else cell.rjust(width)
                      for column, (cell, width) in enumerate(zip(row, widths))) for row in rows]


def times(after: float, before: float) -> str:
    return f"x{after / before:.2f}" if before else "n/a"


def growth(results: list[dict]) -> list[str]:
    """How transfer and host peak change when only the records, or only the window, change."""
    lines = []
    for path in PATHS:
        rows = {(row["records"], row["window"]): row for row in results if row["path"] == path}
        for (records, window), row in sorted(rows.items()):
            for other_records, other_window in sorted(rows):
                more_records = other_window == window and other_records > records
                wider_window = other_records == records and other_window > window
                if not (more_records or wider_window):
                    continue
                other = rows[other_records, other_window]
                if more_records:
                    change = f"records x{other_records / records:.2f}"
                else:
                    change = f"window x{other_window / window:.2f}"
                lines.append(
                    f"{path:8s} {change:14s} ({records} x {window} -> {other_records} x {other_window}): "
                    f"to device {times(other['first_epoch_bytes_to_device'], row['first_epoch_bytes_to_device'])}, "
                    f"host growth {times(other['resident_growth_bytes'], row['resident_growth_bytes'])}"
                )
    return lines


def step(*arguments: str) -> str:
    """Run one step of the benchmark in a fresh interpreter; its last line of output."""
    done = subprocess.run([sys.executable, __file__, *arguments], capture_output=True, text=True, check=False)
    if done.returncode != 0:
        raise SystemExit(done.stdout + done.stderr)
    return done.stdout.strip().splitlines()[-1]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--device", help="torch device; default: the available accelerator, or cpu")
    parser.add_argument("--records", type=int, nargs="+", default=[100_000, 200_000])
    parser.add_argument("--window", type=int, nargs="+", default=[16, 64])
    parser.add_argument("--stride", type=int, default=1)
    parser.add_argument("--values", type=int, default=8, help="values per record")
    parser.add_argument("--batch-size", type=int, default=256)
    parser.add_argument("--json", type=Path, help="also write the environment and the results to this file")
    parser.add_argument("--step", choices=("environment", "source", *PATHS), help=argparse.SUPPRESS)
    parser.add_argument("--source", type=Path, help=argparse.SUPPRESS)
    parser.add_argument("--warmup", type=Path, help=argparse.SUPPRESS)
    arguments = parser.parse_args()
    if min(arguments.window) < 2:
        parser.error("--window needs at least 2 records: the model predicts the last one from the rest")
    shape = ["--stride", str(arguments.stride), "--values", str(arguments.values)]
    shape += ["--batch-size", str(arguments.batch_size)]

    if arguments.step == "environment":
        print(json.dumps(environment(arguments.device)))
        return 0
    if arguments.step == "source":
        write_source(arguments.source, arguments.records[0], arguments.values)
        print(arguments.source)
        return 0
    if arguments.step:
        result = measure(
            arguments.step, arguments.device, arguments.source, arguments.warmup, arguments.window[0],
            arguments.stride, arguments.values, arguments.batch_size,
        )
        print(json.dumps(result))
        return 0

    # Ten proces tylko rozdaje prace i sam nie importuje numpy ani torch: na Linuksie szczyt
    # pamieci nowego procesu zaczyna od rozmiaru rodzica, wiec ciezki rodzic zaslonilby pomiar.
    named = ["--device", arguments.device] if arguments.device else []
    where = json.loads(step("--step", "environment", *named))
    print("bench_feed: " + ", ".join(f"{key} {value}" for key, value in where.items()))
    print(f"bench_feed: stride {arguments.stride}, {arguments.values} float32 values per record, "
          f"batches of {arguments.batch_size}, no shuffling; w/s = windows per second")
    results = []
    with tempfile.TemporaryDirectory() as directory:
        warmup = Path(directory) / "warmup.bin"
        step("--step", "source", "--source", str(warmup), "--records", str(WARMUP_RECORDS), *shape)
        for records in arguments.records:
            source = Path(directory) / f"records-{records}.bin"
            step("--step", "source", "--source", str(source), "--records", str(records), *shape)
            for window in arguments.window:
                for path in PATHS:
                    found = step("--step", path, "--device", where["device"], "--source", str(source),
                                 "--warmup", str(warmup), "--window", str(window), *shape)
                    results.append(json.loads(found))
                    print(f"bench_feed: {path} {records} x {window} done", file=sys.stderr)
            source.unlink()
    print("\n".join(report(results)))
    print()
    print("\n".join(growth(results)))
    if arguments.json:
        arguments.json.write_text(json.dumps({"environment": where, "results": results}, indent=2) + "\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
