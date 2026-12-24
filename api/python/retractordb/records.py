"""Host data on its way into the engine: the record layout of an input and the conversion to it.

``Engine.push()`` and ``Engine.run(feed=)`` take what a notebook has at hand - an array, a
structured array, a mapping of columns, any of them masked - and the engine takes packed
records with a NULL mask. ``RecordFormat`` stands between the two.

A value that does not fit its field is refused, never wrapped, cut or turned into NULL: the
caller is right here and can be told, unlike the author of a text file.
"""

from __future__ import annotations

from collections.abc import Mapping, Sequence
from typing import Any

import numpy

from . import _core

# Uklad rekordu silnika: pola jedno za drugim, bez wyrownania, w porzadku bajtow maszyny.
_NUMERIC = {
    _core.FieldType.BYTE: "u1",
    _core.FieldType.INTEGER: "i4",
    _core.FieldType.UINT: "u4",
    _core.FieldType.FLOAT: "f4",
    _core.FieldType.DOUBLE: "f8",
}


class _Column:
    """One data field: its name, the type of a value and the number of values in a record."""

    __slots__ = ("name", "kind", "base", "width", "dense")

    def __init__(self, field: _core.Field) -> None:
        self.name = field.name
        self.kind = field.type.name
        # STRING[N] to jedna wartosc o N bajtach, a nie N wartosci.
        self.dense = field.type in _NUMERIC
        self.base = numpy.dtype(_NUMERIC[field.type] if self.dense else f"S{field.length * field.array_count}")
        self.width = field.array_count if self.dense else 1

    @property
    def shape(self) -> tuple[int, ...]:
        return () if self.width == 1 else (self.width,)


class RecordFormat:
    """The packed dtype of one input stream and the conversion of blocks to it."""

    def __init__(self, stream: str, fields: Sequence[_core.Field]) -> None:
        self.stream = stream
        self._columns = [_Column(field) for field in fields]
        self.dtype = numpy.dtype([(column.name, column.base, column.shape) for column in self._columns])

    def pack(self, block: Any, nulls: Any = None, nan_as_null: bool = False) -> tuple[Any, Any]:
        """``block`` as records of ``dtype`` and its NULL mask, ``(records, fields)`` bytes or None.

        The records are always a new array: the caller may change ``block`` afterwards.
        """
        names = self.dtype.names
        if isinstance(block, Mapping):
            self._require_names(block)
            values = {name: self._array(block[name], f"field {name!r}") for name in names}
        else:
            array = self._array(block, "the block")
            if array.dtype.names is not None:
                if array.ndim != 1:
                    raise self._refusal(f"a structured block has one dimension, not shape {array.shape}")
                self._require_names(array.dtype.names)
                values = {name: array[name] for name in names}
            else:
                values = self._split(array, "the block")
                if nulls is not None and not isinstance(nulls, Mapping):
                    nulls = self._dense_mask(nulls, array.shape)

        count = len(next(iter(values.values()))) if all(value.ndim for value in values.values()) else -1
        for column in self._columns:
            if values[column.name].shape != (count, *column.shape):
                expected = ", ".join(["records", *map(str, column.shape)])
                raise self._refusal(
                    f"field {column.name!r} has shape {values[column.name].shape}, expected ({expected}) "
                    "with the same number of records in every field"
                )

        masks = self._field_masks(nulls, count)
        records = numpy.zeros(count, self.dtype)
        packed = numpy.zeros((count, len(names)), numpy.uint8)
        for position, column in enumerate(self._columns):
            value = values[column.name]
            null = numpy.zeros(count, bool)
            for mask in (numpy.ma.getmask(value), masks.get(column.name)):
                if mask is not None and mask is not numpy.ma.nomask:
                    # NULL dotyczy calego pola, wiec jeden zamaskowany element tablicy wystarcza.
                    null |= mask if mask.ndim == 1 else mask.any(axis=1)
            data = numpy.ma.getdata(value)
            if nan_as_null and data.dtype.kind == "f":
                nan = numpy.isnan(data)
                null |= nan if nan.ndim == 1 else nan.any(axis=1)
            # Pod maska moze stac cokolwiek (NaN, -9999), wiec kontrola wartosci jej nie obejmuje.
            valid = ~null if null.any() else slice(None)
            records[column.name][valid] = self._convert(column, data[valid], null)
            packed[:, position] = null
        return records, packed if packed.any() else None

    def _refusal(self, reason: str) -> Exception:
        return _core.ConfigError(f"stream {self.stream!r}: {reason}")

    def _array(self, value: Any, what: str) -> Any:
        try:
            array = numpy.asanyarray(value)
        except (ValueError, TypeError) as error:
            raise self._refusal(f"{what} is not an array: {error}") from error
        if array.dtype.kind == "O":
            raise self._refusal(f"{what} ({type(value).__name__}) has no NumPy type of its own; convert it to an array first")
        return array

    def _require_names(self, given: Any) -> None:
        if set(given) != set(self.dtype.names):
            raise self._refusal(f"the block has fields {sorted(map(str, given))}, the stream has {sorted(self.dtype.names)}")

    def _split(self, array: Any, what: str) -> dict[str, Any]:
        """Columns of an unstructured array: 1-D for one scalar field, otherwise ``(records, values)``."""
        if array.ndim == 1 and len(self._columns) == 1 and self._columns[0].width == 1:
            return {self._columns[0].name: array}
        width = sum(column.width for column in self._columns)
        if array.ndim != 2 or array.shape[1] != width or not all(column.dense for column in self._columns):
            layout = "a structured array or a mapping of columns"
            if all(column.dense for column in self._columns):
                layout = f"shape (records, {width}), " + layout
            if len(self._columns) == 1 and self._columns[0].width == 1:
                layout = "shape (records,), " + layout
            raise self._refusal(f"{what} has shape {array.shape}; fields {self.dtype.names} need {layout}")
        columns, start = {}, 0
        for column in self._columns:
            stop = start + column.width
            columns[column.name] = array[:, start] if column.width == 1 else array[:, start:stop]
            start = stop
        return columns

    def _dense_mask(self, nulls: Any, shape: tuple[int, ...]) -> dict[str, Any]:
        mask = self._array(nulls, "nulls")
        if mask.shape != shape:
            raise self._refusal(f"nulls has shape {mask.shape}, the block has {shape}")
        return self._split(mask, "nulls")

    def _field_masks(self, nulls: Any, count: int) -> dict[str, Any]:
        """Boolean masks by field name. A field that ``nulls`` leaves out has no NULL."""
        if nulls is None:
            return {}
        if not isinstance(nulls, Mapping):
            array = self._array(nulls, "nulls")
            if array.dtype.names is None:
                raise self._refusal("nulls of a block with named fields must name them too: a mapping or a structured array")
            nulls = {name: array[name] for name in array.dtype.names}
        masks = {}
        for name, value in nulls.items():
            if name not in self.dtype.names:
                raise self._refusal(f"nulls names {name!r}, which is not a field of the stream")
            mask = self._array(value, f"nulls of field {name!r}")
            if mask.dtype.kind != "b":
                raise self._refusal(f"nulls of field {name!r} is {mask.dtype}, not bool")
            column = self._columns[self.dtype.names.index(name)]
            if mask.shape not in ((count,), (count, *column.shape)):
                raise self._refusal(f"nulls of field {name!r} has shape {mask.shape} for {count} records")
            masks[name] = numpy.ma.getdata(mask)
        return masks

    def _convert(self, column: _Column, data: Any, null: Any) -> Any:
        """``data`` in the type of the field. It holds the records outside ``null`` only."""
        # Pusta lista to dla numpy float64, a bez rekordow nie ma czego odmowic.
        if len(null) == 0:
            return numpy.zeros(data.shape, column.base)
        kind = data.dtype.kind
        if not column.dense:
            return self._convert_text(column, data, null)
        if kind in "iu" and column.base.kind in "iu":
            limits = numpy.iinfo(column.base)
            # int() Pythona: porownanie uint64 z ujemna granica w numpy zalezy od wersji regul promocji.
            if data.size and (int(data.min()) < limits.min or int(data.max()) > limits.max):
                bad = numpy.array([not limits.min <= int(value) <= limits.max for value in data.flat]).reshape(data.shape)
                raise self._bad_value(column, data, null, bad, f"outside {limits.min}..{limits.max}")
            return data.astype(column.base)
        if kind in "iuf" and column.base.kind == "f":
            with numpy.errstate(over="ignore", invalid="ignore"):
                converted = data.astype(column.base)
            bad = numpy.isfinite(data) & ~numpy.isfinite(converted)
            if bad.any():
                raise self._bad_value(column, data, null, bad, f"outside the range of {column.kind}")
            return converted
        accepted = "integers" if column.base.kind in "iu" else "integers and floating-point numbers"
        raise self._refusal(f"field {column.name!r} is {column.kind} and takes {accepted}, not {data.dtype}")

    def _convert_text(self, column: _Column, data: Any, null: Any) -> Any:
        if data.dtype.kind == "U":
            try:
                data = numpy.char.encode(data, "utf-8")
            except UnicodeEncodeError as error:
                raise self._refusal(f"field {column.name!r}: {error}") from error
        if data.dtype.kind != "S":
            raise self._refusal(f"field {column.name!r} is STRING and takes text or bytes, not {data.dtype}")
        bad = numpy.char.str_len(data) > column.base.itemsize
        if bad.any():
            raise self._bad_value(column, data, null, bad, f"longer than {column.base.itemsize} bytes")
        return data.astype(column.base)

    def _bad_value(self, column: _Column, data: Any, null: Any, bad: Any, reason: str) -> Exception:
        first = tuple(numpy.argwhere(bad)[0])
        record = numpy.flatnonzero(~null)[first[0]]
        return self._refusal(f"field {column.name!r}, record {record} of the block: {data[first]!s} is {reason}")
