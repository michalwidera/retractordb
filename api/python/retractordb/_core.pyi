"""Type stubs for the compiled embedded-engine module.

Stage 1a gave the storage layer, read-only. J1 (core phase 3) added ``Engine``:
a compiled plan driven one time slot at a time. ``retractordb.engine.Engine``
subclasses it with the NumPy and window views; see https://documentation.retractordb.com/appendices/python-jupyter-api.html.
"""

from enum import Enum
from fractions import Fraction
from os import PathLike
from types import TracebackType
from typing import Any, Sequence

HOST_INPUT: bool
"""Whether this module takes records from the host (``Engine.compile(inputs=)``).

Always True since the release after 0.1.18; kept for compatibility with callers and
notebooks that check it. The ``RDB_HOST_INPUT`` build option existed only in 0.1.18.
"""

DEFAULT_INPUT_LIMIT_BYTES: int
"""Memory limit of the queue of one input when ``compile()`` gets no other."""

class RetractorDBError(Exception):
    """Base of every error raised by the embedded engine."""

class NoSuchStream(RetractorDBError):
    """A descriptor file, storage directory or stream was not found."""

class StorageError(RetractorDBError):
    """The storage exists but cannot serve the request."""

class InternalError(RetractorDBError):
    """A broken engine invariant (class K1) - a defect to report, not to handle.

    It taints the module: every later call into the engine raises InternalError
    again, naming the first error, until the interpreter restarts.
    """

class InputPending(RetractorDBError):
    """The next slot waits for records of an input; ``Engine.pending_inputs`` names it.

    The plan has not moved. After ``push()`` or ``close_input()`` the same slot runs.
    """

class InputFull(RetractorDBError):
    """A pushed block does not fit in the queue of its input, and none of it was taken.

    The same block may fit after some slots; a block larger than the limit never does.
    """

class IOError(RetractorDBError, OSError):
    """The environment refused: a file or disk operation failed (class K4).

    ``errno`` is the system's code when the engine had one, EIO otherwise;
    ``filename`` is set when the call took the path as an argument.
    """

class ConfigError(RetractorDBError, ValueError):
    """A request the engine refuses (class K3): no plan, a stream or index outside it,
    an unsupported storage type."""

class PlanError(ConfigError):
    """The plan is refused (class K2); the engine stays usable."""

class RQLSyntaxError(PlanError):
    """The plan text does not parse. The message is the parser's, line and column included."""

class CorruptDescriptor(PlanError):
    """A .desc file exists but does not hold a valid descriptor (class K2)."""

class CompileError(PlanError):
    """The plan parses but does not compile, or uses something the embedded engine lacks.

    The second kind is refused at ``compile()`` on purpose: DUMP rule actions reach
    the service's global model pointer, SYSTEM actions would run a shell in the host
    process, ROTATION reads the service's persistent counter, and DEVICE sources are
    read by a phase of the service loop the engine does not have - unless the stream is
    named in ``inputs``, which leaves its source alone.
    """

class FieldType(Enum):
    BYTE: int
    INTEGER: int
    UINT: int
    RATIONAL: int
    FLOAT: int
    DOUBLE: int
    INTPAIR: int
    IDXPAIR: int
    STRING: int
    NULLTYPE: int
    TYPE: int
    REF: int
    RETENTION: int
    RETMEMORY: int

class Field:
    @property
    def name(self) -> str: ...
    @property
    def length(self) -> int: ...
    @property
    def array_count(self) -> int: ...
    @property
    def type(self) -> FieldType: ...

class Descriptor(Sequence[Field]):
    @property
    def size_bytes(self) -> int:
        """Record width in bytes, configuration fields excluded."""
    @property
    def flat_element_count(self) -> int:
        """Number of value slots in a record. A STRING[N] field is one slot, not N."""
    def has_field(self, name: str) -> bool: ...
    def field_index(self, name: str) -> int: ...
    def byte_offset(self, name: str) -> int: ...
    def field_type_name(self, name: str) -> str: ...
    def storage_policy(self) -> tuple[str, int]: ...
    def __len__(self) -> int: ...
    def __getitem__(self, index: int) -> Field: ...  # type: ignore[override]

# Wartosc pola. RATIONAL wychodzi jako fractions.Fraction, a nie krotka - inaczej
# zlewalby sie z INTPAIR, ktory tez jest para liczb calkowitych. None to null.
Value = int | float | str | Fraction | tuple[int, int] | tuple[str, int] | None

class Record:
    """One record, holding its own copy of the payload.

    The copy is what makes a Record safe to keep: it does not alias the storage
    buffer, so it stays valid after the next read.
    """

    @property
    def index(self) -> int: ...
    @property
    def descriptor(self) -> Descriptor: ...
    def __len__(self) -> int: ...
    def __getitem__(self, index: int) -> Value: ...

class Storage:
    """Read access to one stream's records on disk.

    A negative index counts from the end, which is how C++ ``revRead()`` is
    spelled here.

    A ``file_name`` ending in ``.old<N>`` opens that rotation archive. When the
    null index describes a different number of records than the data file holds,
    opening emits a ``UserWarning`` with both numbers: a null field may then read
    as an ordinary value.
    """

    def __init__(
        self,
        qry_id: str,
        file_name: str,
        storage_param: str = "",
        storage_type: str = "DEFAULT",
        lock_dir: str = "",
        config: str = "",
    ) -> None:
        """Open offline; lock_dir must match paths.lock_dir (empty uses TMPDIR).

        config names a TOML file read only when given: paths.lock_dir and
        embedded.lenient_lock_dirs; lock_dir wins over it. Listed directories, or the system
        temporary directory without the key, are checked leniently, like xtrdb: only a held
        lock refuses; other lock directories strictly. Without lock_dir and paths.lock_dir the
        lock directory is a guess, reported as UserWarning and logged at INFO to the
        "retractordb" logger. The startup
        check does not exclude a later daemon start. An owned embedded directory stays locked
        until close() or destruction; context exit closes the storage.
        """
    @property
    def descriptor(self) -> Descriptor: ...
    @property
    def record_count(self) -> int:
        """Records written to the stream, retained or not."""
    @property
    def retained_from(self) -> int:
        """Index of the oldest record still readable: 0 unless RETENTION removed older segments.

        Iterating the storage starts from record 0, so read a stream with removed segments
        by index, from ``retained_from`` to ``record_count``. ``read()`` of an older record
        raises IOError.
        """
    @property
    def is_declared(self) -> bool:
        """True for BINFILE, TEXTFILE and DEVICE sources, which cannot be read directly."""
    @property
    def closed(self) -> bool: ...
    def close(self) -> None:
        """Close the storage and release its directory lock. Idempotent."""
    def read(self, index: int) -> Record: ...
    def __len__(self) -> int: ...
    def __getitem__(self, index: int) -> Record: ...
    def __enter__(self) -> Storage: ...
    def __exit__(
        self,
        exc_type: type[BaseException] | None,
        exc: BaseException | None,
        tb: TracebackType | None,
    ) -> bool: ...

def load_descriptor(path: str | PathLike[str]) -> Descriptor:
    """Read a .desc file.

    A missing file raises NoSuchStream; a file that exists but holds an invalid
    descriptor raises CorruptDescriptor.
    """


class Engine:
    """One embedded engine: a compiled plan, driven one time slot at a time.

    The compiled half. ``retractordb.Engine`` (``retractordb.engine.Engine``) is
    the class to use: it adds ``rows()``, ``to_numpy()``, ``window()``, ``push()`` and
    ``run(feed=)``.
    """

    def __init__(self, storage_dir: str = "", lock_dir: str = "", config: str = "") -> None:
        """Use a private temporary directory by default; explicit directories must be empty or owned.

        STORAGE overrides the directory under the same ownership checks. The private directory
        skips the service lock check. lock_dir must match the service's paths.lock_dir; config
        is read as for Storage, and lock_dir wins over it.
        """
    @property
    def storage_dir(self) -> str:
        """Effective directory of the plan, or the default directory when there is no plan."""
    def compile(
        self,
        rql: str,
        until_eof: bool = True,
        *,
        inputs: Sequence[str] = (),
        input_limit_bytes: int = ...,
        stacklevel: int = 1,
    ) -> None:
        """Parse, compile and build the plan; raises RQLSyntaxError or CompileError.

        Deprecated RQL forms (``DECLARE ... FILE``, postfix ``s.avg``) are reported as
        ``DeprecationWarning``, one per occurrence. With ``until_eof`` (the default) declared sources are read once, without
        wrapping past the end of their file, and ``step()`` reports end of input.
        ``until_eof=False`` is the service's behaviour: the source wraps forever.

        ``inputs`` names the declared streams whose records the host gives, each through a
        queue of at most ``input_limit_bytes``.
        ``stacklevel`` places the DeprecationWarning, as in ``warnings.warn``.
        """
    def step(self) -> int | None:
        """Advance one time slot; the slot index, or None at end of input. Releases the GIL.

        An error inside the slot leaves the plan stopped (``failed``); every later
        ``step()`` raises the same class again (IOError after IOError) until the plan
        is compiled again. InputPending is not such an error: the slot waits for records of
        an input and the plan is unchanged.
        """
    def run(self, slots: int | None = None) -> int:
        """Advance up to ``slots`` slots (all, until end of input, when None).

        Returns the number of slots processed. It also returns when a slot waits for
        records of an input. Releases the GIL and honours KeyboardInterrupt, checked
        every 50 ms.
        """
    def _push(self, stream: str, records: Any, nulls: Any | None = None) -> None:
        """Copy packed records (1-D uint8) into the queue of an input. Used by push()."""
    def _input_room(self, stream: str) -> int:
        """Records the queue of an input takes now."""
    def close_input(self, stream: str) -> None:
        """No more records will come for this input. Idempotent."""
    @property
    def pending_inputs(self) -> list[str]:
        """Inputs whose records the next slot waits for; empty when it waits for none."""
    @property
    def has_plan(self) -> bool: ...
    @property
    def slots_done(self) -> int: ...
    @property
    def end_of_input(self) -> bool: ...
    @property
    def failed(self) -> bool:
        """True after step() raised: the plan stopped mid-slot and must be compiled again."""
    @property
    def time(self) -> Fraction:
        """Plan time of the last slot, in seconds."""
    def streams(self) -> list[str]:
        """Stream ids in execution order, directives excluded."""
    def schema(self, stream: str) -> Descriptor:
        """Raises KeyError for a stream that is not in the plan."""
    def is_declared(self, stream: str) -> bool: ...
    def record_count(self, stream: str) -> int:
        """Records written since the plan started, retained or not."""
    def retained_from(self, stream: str) -> int:
        """Index of the oldest record still readable.

        0 for a stream on disk that keeps everything. ``RETENTION n s`` removes whole
        segments, so there it moves n records at a time. A declared source (its history
        ring) and a VOLATILE stream (a MEMORY ring the size the compiler asked for) keep
        only a tail. Asking for an older record raises IndexError instead of returning
        someone else's record.
        """
    def record(self, stream: str, index: int) -> Record:
        """Oldest first; a negative index counts from the end. Always a copy."""
    def _block(self, stream: str, flat_fields: Sequence[int], first: int, count: int, dtype: str) -> Any:
        """Dense (count x len(flat_fields)) numpy block; null -> NaN. Used by to_numpy()."""
    def close(self) -> None:
        """Drop the plan and close its storages. Idempotent."""
    def __enter__(self) -> Engine: ...
    def __exit__(
        self,
        exc_type: type[BaseException] | None,
        exc: BaseException | None,
        tb: TracebackType | None,
    ) -> bool: ...
