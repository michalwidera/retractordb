"""PyTorch adapters: ``as_tensor``, ``StreamDataset`` and ``DeviceWindowLoader``.

This is the ONLY module in the package that imports torch, and nothing imports it
implicitly - ``import retractordb`` never touches torch. The reason is packaging
(https://documentation.retractordb.com/appendices/python-jupyter-api.html#devices-pytorch-and-threads):
a hard dependency on torch risks pip reinstalling a 2 GB package against the wrong CUDA in Colab. The DLPack protocol
on ``Window`` makes the dependency unnecessary; this module is a convenience over
it, not a requirement.

``StreamDataset`` materializes every window on the host and hands them out one by one.
``DeviceWindowLoader`` moves the records to the device once and cuts the windows there,
so host memory and the transfer grow with the number of records, not of windows.
"""

from __future__ import annotations

import contextlib
from collections.abc import Iterator, Sequence
from typing import Any

try:
    import torch
    from torch.utils.data import IterableDataset
except ImportError as exc:  # pragma: no cover - zalezy od srodowiska
    raise ImportError(
        "retractordb.torch needs torch, which retractordb deliberately does not depend on; "
        "install it yourself (pip install torch) or use retractordb.Engine.window() with "
        "any DLPack consumer."
    ) from exc

from .engine import Engine, Window

# Nazwy dtype silnika -> torch. Blok z silnika powstaje juz w docelowym typie, wiec
# from_dlpack nie konwertuje niczego.
_ENGINE_DTYPE = {
    torch.float32: "float32",
    torch.float64: "float64",
    torch.int32: "int32",
    torch.int64: "int64",
}


def as_tensor(window: Window, *, device: torch.device | str = "cpu") -> torch.Tensor:
    """Share the window on CPU; copy to another device when explicitly requested.

    MPS does not support float64; request float32 windows for that device.
    """
    target = torch.device(device)
    if target.type == "mps" and str(window.dtype) == "float64":
        raise ValueError("MPS does not support float64; create the window with dtype='float32'")
    tensor = torch.from_dlpack(window)
    return tensor if target.type == "cpu" else tensor.to(target)


class StreamDataset(IterableDataset):  # type: ignore[misc]
    """Windows of one stream as an ``IterableDataset``: each item is ``(size, n_values)``.

    Every ``__iter__`` re-reads the stream, so an engine that advanced between epochs
    contributes its new records to the next one. ``__len__`` is the window count at
    the moment it is asked.

    ``num_workers=0`` is structural, not a temporary limit: DataLoader workers are
    separate processes, and the engine holds open file descriptors and per-instance
    state that must not be used from a worker. ``fork`` is outside the contract.
    """

    def __init__(
        self,
        engine: Engine,
        stream: str,
        *,
        fields: Sequence[str],
        window: int,
        stride: int = 1,
        dtype: torch.dtype = torch.float32,
        device: torch.device | str = "cpu",
    ) -> None:
        if dtype not in _ENGINE_DTYPE:
            raise ValueError(f"dtype must be one of {list(_ENGINE_DTYPE)}, not {dtype}")
        self.device = torch.device(device)
        if self.device.type == "mps" and dtype == torch.float64:
            raise ValueError("MPS does not support float64; use dtype=torch.float32")
        self.engine = engine
        self.stream = stream
        self.fields = tuple(fields)
        self.window = window
        self.stride = stride
        self.dtype = dtype

    def _windows(self) -> Window:
        if torch.utils.data.get_worker_info() is not None:
            raise ValueError("StreamDataset requires DataLoader(num_workers=0); Engine cannot be used in a worker")
        return self.engine.window(
            self.stream, fields=self.fields, size=self.window, stride=self.stride, dtype=_ENGINE_DTYPE[self.dtype]
        )

    def __iter__(self) -> Iterator[torch.Tensor]:
        stacked = as_tensor(self._windows(), device=self.device)
        for index in range(stacked.shape[0]):
            yield stacked[index]

    def __len__(self) -> int:
        return len(self._windows())

    def __repr__(self) -> str:
        return (
            f"StreamDataset({self.stream!r}, fields={list(self.fields)}, window={self.window}, "
            f"stride={self.stride}, dtype={self.dtype})"
        )


class RetentionGap(IndexError):
    """The stream dropped records before ``DeviceWindowLoader.refresh()`` read them.

    A declared source, a VOLATILE stream and a stream with RETENTION keep only a tail
    (``Engine.retained_from``).
    Windows never span such a gap: the refused ``refresh()`` leaves the loader as it was,
    and a new loader starts from the oldest record the stream still holds.
    """


def _accelerator() -> torch.device:
    """The accelerator this torch build can use now, or the CPU when there is none."""
    accelerator = getattr(torch, "accelerator", None)
    if accelerator is None:
        raise ValueError("device=None needs torch.accelerator (torch 2.6 or newer); name the device instead")
    # Bez check_available=True: ten argument doszedl w torch 2.7.
    found = accelerator.current_accelerator() if accelerator.is_available() else None
    return torch.device("cpu") if found is None else found


class DeviceWindowLoader:
    """Batches of windows of one stream, cut on the device: each is ``(batch, window, n_values)``.

    The records go to the device once, as a ``(records, n_values)`` block. A window is a run
    of consecutive rows of that block - the same windows, in the same order, as
    ``Engine.window()`` gives for the same records - and a batch gathers the rows of the
    windows picked for it: the only copy. Iterate the loader directly, without ``DataLoader``;
    ``len()`` is the number of batches.

    Creating the loader reads what the stream holds; ``refresh()`` reads the records that
    came since and returns their number. Iteration never touches the engine, and an epoch
    keeps the records it started with, so ``refresh()`` during an epoch shows in the next one.
    Records already read stay on the device when the stream itself drops them; ``max_records``
    limits them to the newest ones, dropping a multiple of ``stride`` so that the windows
    that remain do not move. The device block may be allocated for twice the records it
    holds: appending then copies each record once on average.

    ``device=None`` is the available accelerator, or the CPU without one. On CUDA the records
    pass through a reused pinned buffer and are copied on a stream of their own, so a copy
    does not wait for the training already queued. MPS has no float64: ask for float32, and
    set ``PYTORCH_ENABLE_MPS_FALLBACK=1`` when the model uses an operation MPS lacks.
    A shuffling ``generator`` has to live on the loader's device.

    A loader belongs to one compiled plan: after every ``compile()`` create a new one, because
    ``refresh()`` of the old one raises IndexError. ``refresh()`` is a call on the engine: keep it
    in the thread that drives the engine, never in a ``DataLoader`` worker.
    """

    def __init__(
        self,
        engine: Engine,
        stream: str,
        *,
        fields: Sequence[str],
        window: int,
        stride: int = 1,
        batch_size: int = 256,
        device: torch.device | str | None = None,
        dtype: torch.dtype = torch.float32,
        shuffle: bool = True,
        generator: torch.Generator | None = None,
        drop_last: bool = False,
        max_records: int | None = None,
    ) -> None:
        if window <= 0:
            raise ValueError("window must be positive")
        if stride <= 0:
            raise ValueError("stride must be positive")
        if batch_size <= 0:
            raise ValueError("batch_size must be positive")
        if dtype not in _ENGINE_DTYPE:
            raise ValueError(f"dtype must be one of {list(_ENGINE_DTYPE)}, not {dtype}")
        if max_records is not None and max_records < window:
            raise ValueError(f"max_records={max_records} holds no window of {window} records")
        self.device = _accelerator() if device is None else torch.device(device)
        if self.device.type == "mps" and dtype == torch.float64:
            raise ValueError("MPS does not support float64; use dtype=torch.float32")
        if shuffle and generator is not None and generator.device.type != self.device.type:
            raise ValueError(
                f"generator lives on {generator.device.type}, the loader on {self.device.type}; "
                f"create it with torch.Generator(device={str(self.device)!r})"
            )
        self.engine = engine
        self.stream = stream
        self.fields = tuple(fields)
        self.window = window
        self.stride = stride
        self.batch_size = batch_size
        self.dtype = dtype
        self.shuffle = shuffle
        self.generator = generator
        self.drop_last = drop_last
        self.max_records = max_records
        # Blok na urzadzeniu jest tylko dopisywany: raz zapisany wiersz nie zmienia sie, wiec
        # epoka, ktora trzyma blok, czyta swoje rekordy takze po refresh(). Przyciecie przesuwa
        # _start, a brak miejsca zaklada nowy blok zamiast przesuwac wiersze w starym.
        self._buffer: torch.Tensor | None = None
        self._start = 0
        self._count = 0
        self._values = 0
        # Indeksy w strumieniu: _base to najstarszy trzymany rekord, _next - pierwszy nieczytany.
        # _base bywa wiekszy od _next, gdy stride przeskakuje caly limit max_records.
        self._base = 0
        self._next: int | None = None
        self._plan_number = engine._plan_number
        self._transferred = 0
        # Tylko CUDA: osobny strumien kopii i przypiety bufor posredni uzywany wiele razy.
        self._copy_stream = torch.cuda.Stream(device=self.device) if self.device.type == "cuda" else None
        self._staging: torch.Tensor | None = None
        self.refresh()

    @property
    def first_record(self) -> int:
        """Index in the stream of the oldest record held on the device."""
        return self._base

    @property
    def record_count(self) -> int:
        """Records held on the device now."""
        return self._count

    @property
    def window_count(self) -> int:
        """Windows the records held now give."""
        return 0 if self._count < self.window else (self._count - self.window) // self.stride + 1

    @property
    def transferred_bytes(self) -> int:
        """Bytes copied from the host into the device block since the loader was created."""
        return self._transferred

    def refresh(self) -> int:
        """Read the records the stream gained since the last read; return their number.

        Raises RetentionGap when the stream no longer keeps the next record, and IndexError
        when the engine compiled a plan again; both change nothing. With ``max_records`` the
        records that would be dropped at once are not read.
        """
        if torch.utils.data.get_worker_info() is not None:
            raise ValueError("DeviceWindowLoader cannot run in a DataLoader worker; Engine cannot be used in a worker")
        # Liczba rekordow nie odroznia planow: nowy moze miec ich tyle samo albo wiecej.
        if self.engine._plan_number != self._plan_number:
            raise IndexError(
                f"the plan was compiled again, so {self.stream!r} is not the stream this loader has read; "
                "its windows stay as they are, and a new loader reads the new plan"
            )
        total = self.engine.record_count(self.stream)
        oldest = self.engine.retained_from(self.stream)
        started = self._next is not None
        first = oldest if self._next is None else self._next
        if oldest > first:
            raise RetentionGap(
                f"{self.stream!r} no longer keeps records {first}..{oldest - 1}, which this loader has not read; "
                f"its windows stay as they are, and a new loader starts from record {oldest}"
            )
        # Pierwszy przeczytany rekord jest kotwica fazy: okno w zaczyna sie w kotwica + w*stride,
        # a przyciecie przesuwa poczatek tylko o wielokrotnosc stride.
        base = self._base if started else first
        if self.max_records is not None and total - base > self.max_records:
            base += -(-(total - base - self.max_records) // self.stride) * self.stride
        fetch = min(max(first, base), total)
        block = self.engine.to_numpy(
            self.stream, fields=self.fields, dtype=_ENGINE_DTYPE[self.dtype], first=fetch, count=total - fetch
        )
        self._append(block, min(base - self._base, self._count) if started else 0)
        self._base = base
        self._next = total
        return total - first

    def _append(self, block: Any, drop: int) -> None:
        """Drop the oldest ``drop`` records and put ``block`` after the rest, on the device."""
        rows, self._values = block.shape
        buffer, start, count = self._buffer, self._start + drop, self._count - drop
        if rows:
            # Na CUDA cala praca refresh() na urzadzeniu idzie strumieniem kopii, wiec nie czeka
            # na trening zakolejkowany w strumieniu odbiorcy.
            with self._copying():
                if buffer is None or start + count + rows > buffer.shape[0]:
                    shape = (self._capacity(count + rows), self._values)
                    grown = torch.empty(shape, dtype=self.dtype, device=self.device)
                    if buffer is not None and count:
                        grown[:count].copy_(buffer[start : start + count])
                    buffer, start = grown, 0
                target = buffer[start + count : start + count + rows]
                if self._copy_stream is None:
                    target.copy_(torch.from_numpy(block))
                else:
                    target.copy_(self._pinned(block), non_blocking=True)
            self._transferred += block.nbytes
        self._buffer, self._start, self._count = buffer, start, count + rows

    def _copying(self) -> contextlib.AbstractContextManager[Any]:
        """The CUDA copy stream as the current one; on other devices torch.cuda stays untouched."""
        if self._copy_stream is None:
            return contextlib.nullcontext()
        return torch.cuda.stream(self._copy_stream)

    def _capacity(self, needed: int) -> int:
        """Rows of the next device block: doubling, and never more than twice ``max_records``."""
        held = 0 if self._buffer is None else self._buffer.shape[0]
        if self.max_records is None:
            return max(needed, 2 * held)
        return max(needed, min(2 * held, 2 * self.max_records))

    def _pinned(self, block: Any) -> torch.Tensor:
        """``block`` in the pinned staging buffer, the source of a non-blocking CUDA copy."""
        rows = block.shape[0]
        # Poprzednia kopia moze jeszcze czytac bufor posredni; przed nadpisaniem musi sie skonczyc.
        self._copy_stream.synchronize()  # type: ignore[union-attr]
        if self._staging is None or self._staging.shape[0] < rows:
            held = 0 if self._staging is None else self._staging.shape[0]
            shape = (max(rows, 2 * held), self._values)
            # Jawnie "cpu": po torch.set_default_device("cuda") tensor powstalby na karcie, a tej
            # pamieci nie da sie przypiac.
            self._staging = torch.empty(shape, dtype=self.dtype, device="cpu", pin_memory=True)
        staged = self._staging[:rows]
        staged.copy_(torch.from_numpy(block))
        return staged

    def __iter__(self) -> Iterator[torch.Tensor]:
        # Stan epoki powstaje tutaj, a nie przy pierwszym next(): rekordy i kolejnosc okien
        # sa ustalone w chwili iter(), niezaleznie od pozniejszego refresh().
        buffer, start, count = self._buffer, self._start, self.window_count
        if buffer is not None and self._copy_stream is not None:
            # Blok powstal i byl zapisywany w strumieniu kopii. Odbiorca czeka na zapisane juz
            # rekordy, a alokator dowiaduje sie, ze blok jest uzywany takze w jego strumieniu.
            consumer = torch.cuda.current_stream(self.device)
            consumer.wait_stream(self._copy_stream)
            buffer.record_stream(consumer)
        order = None
        if self.shuffle:
            order = torch.randperm(count, generator=self.generator, device=self.device)
        return self._batches(buffer, start, count, order)

    def _batches(
        self, buffer: torch.Tensor | None, start: int, count: int, order: torch.Tensor | None
    ) -> Iterator[torch.Tensor]:
        stop = count - count % self.batch_size if self.drop_last else count
        # Okno to kolejne wiersze bloku, wiec batch zbiera wiersze swoich okien wprost z bloku
        # ciaglego. Ta sama operacja na kazdym urzadzeniu, bez widoku o nakladajacych sie krokach,
        # ktory czesc zaplecza (MPS przed wlasnym jadrem index_select) materializuje w calosci.
        offsets = torch.arange(self.window, device=self.device)
        for begin in range(0, stop, self.batch_size):
            end = min(begin + self.batch_size, stop)
            picked = torch.arange(begin, end, device=self.device) if order is None else order[begin:end]
            rows = (picked * self.stride + start).unsqueeze(1) + offsets
            gathered = buffer.index_select(0, rows.reshape(-1))  # type: ignore[union-attr]
            yield gathered.view(end - begin, self.window, self._values)

    def __len__(self) -> int:
        windows = self.window_count
        return windows // self.batch_size if self.drop_last else -(-windows // self.batch_size)

    def __repr__(self) -> str:
        return (
            f"DeviceWindowLoader({self.stream!r}, fields={list(self.fields)}, window={self.window}, "
            f"stride={self.stride}, batch_size={self.batch_size}, device={str(self.device)!r}, dtype={self.dtype}, "
            f"records={self._count})"
        )


__all__: list[str] = ["DeviceWindowLoader", "RetentionGap", "StreamDataset", "as_tensor"]
