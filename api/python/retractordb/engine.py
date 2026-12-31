"""The embedded engine, as a notebook sees it: ``Engine`` and ``Window``.

``_core.Engine`` (nanobind) owns the plan and steps it; this module adds the
Python-side conveniences that have no business in C++: iteration over records,
NumPy blocks, records given by the host (``retractordb.records`` converts them), and the
windowed, DLPack-exporting view that a training loop wants
(https://documentation.retractordb.com/appendices/python-jupyter-api.html#memory-ownership-numpy-and-dlpack).

Everything here is a COPY of engine memory. That is the v1 decision from the
roadmap - "copy, do not pin" - and it is what makes a tensor safe to keep across
``step()``: the engine cannot overwrite what it no longer owns.

``numpy`` is imported lazily and is the only hard dependency of this module. Torch
is never imported here; ``retractordb.torch`` is the one place that does, and only
when the user asks for it.
"""

from __future__ import annotations

from collections.abc import Iterator, Mapping, Sequence
from types import MappingProxyType, TracebackType
from typing import TYPE_CHECKING, Any

from . import _core

if TYPE_CHECKING:
    from .records import RecordFormat

# Pola konfiguracyjne deskryptora nie zajmuja pozycji w rekordzie (descriptor.cc,
# isConfigurationField), wiec numeracja elementow splaszczonych je pomija.
_CONFIGURATION_TYPES = frozenset(
    {
        _core.FieldType.TYPE,
        _core.FieldType.REF,
        _core.FieldType.RETENTION,
        _core.FieldType.RETMEMORY,
    }
)

_DTYPES = ("float32", "float64", "int32", "int64")


def _flat_indices(descriptor: _core.Descriptor, fields: Sequence[str] | None) -> list[int]:
    """Flat element indices of ``fields`` (all data fields when None), in the given order.

    An array field ``x[3]`` contributes three consecutive slots; a STRING field is
    refused, because a dense numeric block has no place for it.
    """
    spans: dict[str, tuple[int, int, _core.FieldType]] = {}
    flat = 0
    for field in descriptor:
        if field.type in _CONFIGURATION_TYPES:
            continue
        width = 1 if field.type == _core.FieldType.STRING else field.array_count
        spans[field.name] = (flat, width, field.type)
        flat += width

    wanted = list(spans) if fields is None else list(fields)
    if not wanted:
        raise ValueError("fields must name at least one field")

    indices: list[int] = []
    for name in wanted:
        if name not in spans:
            raise KeyError(name)
        start, width, kind = spans[name]
        if kind in (_core.FieldType.STRING, _core.FieldType.INTPAIR, _core.FieldType.IDXPAIR):
            raise ValueError(f"field {name!r} is {kind.name}, which has no dense numeric form")
        indices.extend(range(start, start + width))
    return indices


class Window:
    """A stack of windows over one stream: shape ``(n_windows, size, n_values)``.

    Window ``w`` covers records ``w*stride`` to ``w*stride + size - 1``. The data is a
    contiguous NumPy array the window owns outright, so ``torch.from_dlpack(window)``
    shares it without copying again, and the engine advancing afterwards changes
    nothing here.
    """

    __slots__ = ("_array", "stream", "fields", "size", "stride")

    def __init__(self, array: Any, stream: str, fields: tuple[str, ...], size: int, stride: int) -> None:
        self._array = array
        self.stream = stream
        self.fields = fields
        self.size = size
        self.stride = stride

    @property
    def shape(self) -> tuple[int, int, int]:
        return tuple(self._array.shape)  # type: ignore[return-value]

    @property
    def dtype(self) -> Any:
        return self._array.dtype

    def __len__(self) -> int:
        return int(self._array.shape[0])

    def __getitem__(self, index: Any) -> Any:
        return self._array[index]

    def __array__(self, dtype: Any = None, copy: bool | None = None) -> Any:
        import numpy

        if dtype is None or numpy.dtype(dtype) == self._array.dtype:
            return self._array.copy() if copy else self._array
        if copy is False:
            raise ValueError("a dtype change needs a copy")
        return self._array.astype(dtype)

    # Protokol DLPack delegowany do numpy: sam eksport (kapsula, strides, deleter) jest
    # tam poprawny od numpy 1.22, a tensor zbudowany przez torch.from_dlpack dzieli
    # pamiec z ta tablica - kopia z silnika jest dokladnie jedna.
    def __dlpack__(self, *args: Any, **kwargs: Any) -> Any:
        return self._array.__dlpack__(*args, **kwargs)

    def __dlpack_device__(self) -> tuple[int, int]:
        return self._array.__dlpack_device__()

    def to_numpy(self) -> Any:
        """The underlying array itself (no copy)."""
        return self._array

    def __repr__(self) -> str:
        return (
            f"<Window {self.stream} fields={list(self.fields)} shape={self.shape} "
            f"stride={self.stride} dtype={self._array.dtype}>"
        )


class _Feed:
    """Records given to ``run(feed=)`` that the queue of one input has not taken yet.

    An iterator is a source of blocks; anything else is one block, as in ``push()``.
    """

    __slots__ = ("_format", "_blocks", "_records", "_nulls", "_taken")

    def __init__(self, layout: RecordFormat, source: Any) -> None:
        self._format = layout
        self._blocks = source if isinstance(source, Iterator) else iter((source,))
        self._records: Any = ()
        self._nulls: Any = None
        self._taken = 0

    def take(self, room: int) -> tuple[Any, Any] | None:
        """At most ``room`` next records with their NULL mask; None when there are no more."""
        while self._taken == len(self._records):
            try:
                block = next(self._blocks)
            except StopIteration:
                return None
            self._records, self._nulls = self._format.pack(block)
            self._taken = 0
        part = slice(self._taken, self._taken + room)
        self._taken = min(part.stop, len(self._records))
        return self._records[part], None if self._nulls is None else self._nulls[part]


class Engine(_core.Engine):
    """One embedded engine, with the record and array views a notebook wants.

    Construct, ``compile(rql)``, then ``step()`` or ``run()``; read results with
    ``rows()``, ``to_numpy()`` or ``window()``. Use it as a context manager to close
    the plan's storages deterministically.

    Streams named in ``compile(inputs=)`` take their records from Python instead of the
    source in the plan: with ``push()`` and ``close_input()``, or with ``run(feed=)``.
    The same records give the same results either way, however they are cut into blocks.
    """

    # Stan jednego planu; compile() i close() zakladaja go od nowa. Bez planu nie ma gdzie pisac.
    _formats: Mapping[str, RecordFormat] = MappingProxyType({})
    _feeds: Mapping[str, _Feed] = MappingProxyType({})
    # Numer planu dla kodu, ktory trzyma jego rekordy (retractordb.torch); close() go nie zmienia.
    _plan_number = 0

    def compile(
        self,
        rql: str,
        until_eof: bool = True,
        *,
        inputs: Sequence[str] = (),
        input_limit_bytes: int = _core.DEFAULT_INPUT_LIMIT_BYTES,
    ) -> None:
        """Parse, compile and build the plan; raises RQLSyntaxError or CompileError.

        ``inputs`` names declared streams whose records come from ``push()`` or
        ``run(feed=)``. The plan text stays as it is for the service; the source it names
        for such a stream is neither opened nor checked. Each input queues at most
        ``input_limit_bytes``. The rest is as in ``_core.Engine.compile``.
        """
        self._forget_inputs()
        # Przed wywolaniem, nie po nim: nieudane compile() tez zamyka poprzedni plan, a ostrzezenie
        # zamienione na wyjatek wychodzi juz po zbudowaniu nowego.
        self._plan_number += 1
        # stacklevel 2: DeprecationWarning ma wskazac kod uzytkownika, nie te metode.
        super().compile(rql, until_eof, inputs=inputs, input_limit_bytes=input_limit_bytes, stacklevel=2)

    def input_dtype(self, stream: str) -> Any:
        """The packed NumPy dtype of the records an input takes, one field per declared field."""
        return self._format(stream).dtype

    def push(self, stream: str, block: Any, *, nulls: Any = None, nan_as_null: bool = False) -> None:
        """Copy a block of records into the queue of an input: the whole block or nothing.

        ``block`` is a 1-D array for a stream of one scalar field, a 2-D ``(records, values)``
        array in the order of ``to_numpy()`` for numeric fields, or a structured array or a
        mapping of columns with exactly the fields of the stream. Record ``k`` belongs to the
        slot at time ``(k + 1) * interval``, as record ``k`` of a file does.

        NULL is a masked value (``numpy.ma``) or True in ``nulls``: an array shaped like the
        block, or masks by field name. A NULL element makes its whole array field NULL. NaN
        stays NaN unless ``nan_as_null`` is set.

        Raises ConfigError for a block that does not fit the stream and InputFull when the
        queue has no room for it now; neither changes the queue.
        """
        if stream in self._feeds:
            raise _core.ConfigError(
                f"input {stream!r} still has records from run(feed=); go on with run(), or drop them with close_input()"
            )
        records, mask = self._format(stream).pack(block, nulls, nan_as_null)
        self._give(stream, records, mask)

    def close_input(self, stream: str) -> None:
        """No more records will come for this input. Idempotent.

        Records already in the queue are still read; what is left of a ``run(feed=)`` is dropped.
        """
        super().close_input(stream)
        self._feeds.pop(stream, None)

    def step(self) -> int | None:
        """Advance one time slot; the slot index, or None at end of input.

        Raises InputPending, without changing the plan, when the slot waits for records that
        nobody has given yet. The rest is as in ``_core.Engine.step``.
        """
        while True:
            try:
                return super().step()
            except _core.InputPending:
                if not self._refill():
                    raise

    def run(self, slots: int | None = None, *, feed: Mapping[str, Any] | None = None) -> int:
        """Advance up to ``slots`` slots; all, until end of input, when None. Returns their number.

        It also returns when a slot waits for records that nobody has given: ``pending_inputs``
        names the streams.

        ``feed`` maps inputs to their data: one block, as in ``push()``, or an iterator of
        blocks. A block larger than the queue is given in parts, and the next block is taken
        only when the slots have used up the previous ones, so an iterator can be endless.
        The end of the data closes the input; when that ends the plan, no other iterator is
        asked for a block. Mark NULL with masked arrays.

        Data that did not get its turn - ``slots`` ran out, or the cell was interrupted - stays
        with the plan, and the next ``run()`` or ``step()`` goes on with it. An exception from
        the iterator, or a refused block, reaches the caller and ends that feed: the input
        stays open and the plan can go on with ``push()`` or another feed.

        With ``until_eof=False`` a closed input reads as NULL forever, so give ``slots``.
        """
        if feed is not None:
            self._attach(feed)
        done = 0
        while True:
            done += super().run(None if slots is None else slots - done)
            if done == slots or not self._refill():
                return done

    def close(self) -> None:
        """Drop the plan and close its storages. Idempotent."""
        self._forget_inputs()
        super().close()

    def __exit__(
        self,
        exc_type: type[BaseException] | None,
        exc: BaseException | None,
        tb: TracebackType | None,
    ) -> bool:
        self.close()
        return False

    def _forget_inputs(self) -> None:
        self._formats = {}
        self._feeds = {}

    def _format(self, stream: str) -> RecordFormat:
        if stream not in self._formats:
            from .records import RecordFormat

            self._input_room(stream)  # ConfigError dla kazdego strumienia spoza inputs
            fields = [field for field in self.schema(stream) if field.type not in _CONFIGURATION_TYPES]
            self._formats[stream] = RecordFormat(stream, fields)
        return self._formats[stream]

    def _give(self, stream: str, records: Any, mask: Any) -> None:
        self._push(stream, records.view("u1"), None if mask is None else mask.reshape(-1))

    def _attach(self, feed: Mapping[str, Any]) -> None:
        """Start feeding the named inputs: all of them or, when one is refused, none."""
        if not isinstance(feed, Mapping):
            raise TypeError(f"feed maps stream names to their data, not {type(feed).__name__}")
        import numpy

        feeds = {}
        for stream, source in feed.items():
            if stream in self._feeds:
                raise _core.ConfigError(f"input {stream!r} still has records from an earlier run(feed=); go on without feed")
            layout = self._format(stream)
            # Pusty blok niczego nie dodaje, a zamkniete wejscie odmawia od razu, nie w polowie biegu.
            self._give(stream, numpy.empty(0, layout.dtype), None)
            feeds[stream] = _Feed(layout, source)
        self._feeds.update(feeds)

    def _refill(self) -> bool:
        """Give records to the inputs the next slot waits for; False when it waits for the caller."""
        given = False
        # Lista od nowa po kazdym wejsciu (#743): zamkniecie jednego moze skonczyc plan, a generator
        # moze sam zamknac inne. Siegniecie po blok, na ktory nikt nie czeka, mogloby zablokowac.
        while (pending := self.pending_inputs) and all(stream in self._feeds for stream in pending):
            stream = pending[0]
            # Na czas podawania feed jest poza planem: po wyjatku, takze KeyboardInterrupt w srodku
            # generatora, nie wiadomo, od ktorego rekordu isc dalej, a pominiecie byloby ciche.
            feed = self._feeds.pop(stream)
            part = feed.take(self._input_room(stream))
            if part is None:
                super().close_input(stream)
            else:
                self._give(stream, *part)
                self._feeds[stream] = feed
            given = True
        return given

    def rows(self, stream: str, *, first: int | None = None, count: int | None = None) -> Iterator[_core.Record]:
        """Records of ``stream`` from ``first``, oldest first. Each is an independent copy.

        ``first`` defaults to the oldest record still readable (``retained_from``): a
        stream on disk keeps everything, or its newest segments when it has RETENTION; a
        declared source or a VOLATILE stream only a tail the size the compiler asked for.
        """
        total = self.record_count(stream)
        if first is None:
            first = self.retained_from(stream)
        stop = total if count is None else min(total, first + count)
        for index in range(first, stop):
            yield self.record(stream, index)

    def to_numpy(
        self,
        stream: str,
        *,
        fields: Sequence[str] | None = None,
        dtype: str = "float64",
        first: int | None = None,
        count: int | None = None,
    ) -> Any:
        """A dense ``(records, values)`` array of ``fields`` (all data fields by default).

        ``first`` defaults to ``retained_from(stream)``, as in ``rows()``. Nulls become
        NaN, which is why the default dtype is a float; an integer dtype raises
        ValueError on the first null rather than writing a zero.
        """
        if dtype not in _DTYPES:
            raise ValueError(f"dtype must be one of {_DTYPES}, not {dtype!r}")
        total = self.record_count(stream)
        oldest = self.retained_from(stream)
        if first is None:
            first = oldest
        if first < oldest or first > total:
            raise IndexError(f"first={first} is outside records {oldest}..{total} of {stream!r}")
        if count is None:
            count = total - first
        if count < 0 or first + count > total:
            raise IndexError(f"count={count} reaches past the {total} records of {stream!r}")
        indices = _flat_indices(self.schema(stream), fields)
        return self._block(stream, indices, first, count, dtype)

    def window(
        self,
        stream: str,
        *,
        fields: Sequence[str],
        size: int,
        stride: int = 1,
        dtype: str = "float32",
    ) -> Window:
        """Windows of ``size`` records, ``stride`` apart, over ``fields`` of ``stream``.

        Shape ``(n_windows, size, n_values)``, where ``n_values`` counts array
        elements, not field names. Fewer than ``size`` records gives zero windows,
        not an error - a training loop polls for that.
        """
        if size <= 0:
            raise ValueError("size must be positive")
        if stride <= 0:
            raise ValueError("stride must be positive")
        import numpy

        block = self.to_numpy(stream, fields=fields, dtype=dtype)
        records, values = block.shape
        if records < size:
            stacked = numpy.empty((0, size, values), dtype=block.dtype)
        else:
            view = numpy.lib.stride_tricks.sliding_window_view(block, size, axis=0)
            stacked = view[::stride].transpose(0, 2, 1).copy(order="C")
        return Window(stacked, stream, tuple(fields), size, stride)

    def __enter__(self) -> Engine:
        return self

    def __repr__(self) -> str:
        return _core.Engine.__repr__(self)
