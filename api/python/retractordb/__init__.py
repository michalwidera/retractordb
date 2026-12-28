"""RetractorDB for Python.

Two independent halves live under this one name:

``retractordb.client``
    The pure-Python client that talks to a running ``xretractor`` daemon through
    ``xqry``. Always importable.

``retractordb._core``
    The embedded engine - a compiled extension module that needs no daemon.
    Built only when the tree is configured with ``-DRDB_PYTHON=ON``; see
    ``https://documentation.retractordb.com/system-installation/python-build.html``.
    ``Engine`` and ``Window`` (``retractordb.engine``) sit on top of it and are
    resolved the same lazy way.

The embedded half is imported lazily, so a machine that never built the
extension still gets a working client. Reaching for an embedded name without the
extension raises ``ImportError`` naming the build flag, rather than failing
somewhere less obvious later on.
"""

from .client import Client, Subscription
from .models import Error, ReadTimeout, Field, Schema, Stream, Record

__all__ = [
    "Client",
    "Subscription",
    "Error",
    "ReadTimeout",
    "Field",
    "Schema",
    "Stream",
    "Record",
    # Zbudowane rozszerzenie (RDB_PYTHON=ON) - rozwiazywane leniwie w __getattr__.
    "CompileError",
    "ConfigError",
    "CorruptDescriptor",
    "Descriptor",
    "Engine",
    "FieldType",
    "IOError",
    "InputFull",
    "InputPending",
    "InternalError",
    "NoSuchStream",
    "PlanError",
    "RQLSyntaxError",
    "RetractorDBError",
    "Storage",
    "StorageError",
    "Window",
    "load_descriptor",
]

# Nazwy dostarczane przez modul kompilowany. Trzymane osobno od __all__, zeby
# __getattr__ nie probowal importowac rozszerzenia dla nazwy, ktorej ono nie ma.
_CORE_NAMES = frozenset(
    {
        "CompileError",
        "ConfigError",
        "CorruptDescriptor",
        "Descriptor",
        "FieldType",
        "IOError",
        "InputFull",
        "InputPending",
        "InternalError",
        "NoSuchStream",
        "PlanError",
        "RQLSyntaxError",
        "RetractorDBError",
        "Storage",
        "StorageError",
        "load_descriptor",
    }
)

# Nazwy z retractordb.engine - warstwa Pythona nad _core.Engine (okna, numpy, iteracja).
# Ten sam leniwy import, ten sam powod: modul importuje _core przy pierwszym uzyciu.
_ENGINE_NAMES = frozenset({"Engine", "Window"})

_BUILD_HINT = (
    "retractordb._core is not built in this installation. Configure the tree with "
    "-DRDB_PYTHON=ON and build it, or put the build's python/ directory on sys.path. "
    "See https://documentation.retractordb.com/system-installation/python-build.html."
)


def __getattr__(name):
    """Resolve embedded-engine names on first use (PEP 562).

    Kolizja nazw jest zamierzona i rozstrzygnieta na korzysc klienta: ``Record``
    i ``Field`` istnieja po obu stronach. ``retractordb.Record`` to rekord
    klienta (models.py), a rekord silnika osadzonego bierze sie z
    ``retractordb._core.Record``. Nazwy z modeli sa zaimportowane wprost powyzej,
    wiec __getattr__ nigdy dla nich nie wstanie i nie moze ich przeslonic.
    """
    if name not in _CORE_NAMES and name not in _ENGINE_NAMES:
        raise AttributeError(f"module {__name__!r} has no attribute {name!r}")

    try:
        if name in _ENGINE_NAMES:
            from . import engine as source
        else:
            from . import _core as source
    except ImportError as exc:  # pragma: no cover - zalezy od konfiguracji builda
        raise ImportError(_BUILD_HINT) from exc

    value = getattr(source, name)
    globals()[name] = value  # kolejne odwolania ida juz zwykla sciezka
    return value


def __dir__():
    return sorted(__all__)
