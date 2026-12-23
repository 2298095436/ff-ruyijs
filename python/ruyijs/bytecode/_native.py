"""Bounded streaming and lifetime management for the offline C ABI."""

from __future__ import annotations

import ctypes as c
from functools import lru_cache
import json
import os
from threading import Lock

from ._build import library_path


class FormatError(ValueError):
    """Malformed, inconsistent or unsupported recording."""


class IncompleteTrace(FormatError):
    """The recording has a gap or an explicit stop marker."""


_Ptr, _Str, _Size, _U32, _U64 = c.c_void_p, c.c_char_p, c.c_size_t, c.c_uint32, c.c_uint64


@lru_cache(maxsize=1)
def library():
    lib = c.CDLL(os.fspath(library_path()))
    lib.rbc_abi.argtypes, lib.rbc_abi.restype = [], _U32
    if lib.rbc_abi() != 3:
        raise OSError("incompatible bytecode library")
    for name, result, args in (
        ("new", _Ptr, []), ("free", None, [_Ptr]),
        ("run", c.c_int, [_Ptr, _Str, _Str, c.POINTER(_Str)]),
        ("events", c.c_int, [_Ptr, _Str, c.POINTER(_Str), c.POINTER(_Ptr)]),
        ("query", c.c_int, [_Ptr, _Str, _U64, c.POINTER(_U64), _Size]),
        ("rows", c.c_int, [_Ptr, _Str, _U64, c.POINTER(_U64), _Size, c.c_int, c.POINTER(_Ptr)]),
        ("next", c.c_int, [_Ptr, _Ptr]), ("close", None, [_Ptr]),
        ("result", _Str, [_Ptr]),
        ("body", c.c_int, [_Ptr, _U32, _U32, c.POINTER(_Ptr), c.POINTER(_Size)]),
    ):
        fn = getattr(lib, f"rbc_{name}")
        fn.argtypes, fn.restype = args, result
    return lib


def _bytes(value):
    raw = os.fsencode(value) if isinstance(value, (str, os.PathLike)) else str(value).encode()
    if b"\0" in raw:
        raise ValueError("embedded NUL")
    return raw


def _id(value):
    if not isinstance(value, int) or not 0 < value < 1 << 64:
        raise ValueError("expected a positive event index")
    return value


class Session:
    def __init__(self):
        self.lib = library()
        self.ptr = self.lib.rbc_new()
        if not self.ptr:
            raise MemoryError("could not allocate analysis session")
        self.lock = Lock()

    def __del__(self):
        if getattr(self, "ptr", None):
            self.lib.rbc_free(self.ptr)

    def _result(self, status):
        data = self.lib.rbc_result(self.ptr)
        if status:
            error = {2: IncompleteTrace, 3: OSError}.get(status, FormatError)
            raise error(data.decode(errors="replace"))
        return data

    def _options(self, kwargs):
        args = []
        for key, value in kwargs.items():
            if value is None or value is False:
                continue
            for item in (value if isinstance(value, (tuple, list)) else [value]):
                args.extend([key.encode(), _bytes(item)])
        return (_Str * (len(args) + 1))(*args, None)

    def run(self, command, path, **kwargs):
        args = command.encode(), _bytes(path), self._options(kwargs)
        with self.lock:
            return self._result(self.lib.rbc_run(self.ptr, *args))

    def _query_args(self, command, index, inputs):
        sink = 0 if index is None else _id(index)
        inputs = tuple(map(_id, inputs))
        ids = (_U64 * len(inputs))(*inputs)
        return command.encode(), sink, ids, len(ids)

    def query(self, command, index=None, inputs=()):
        args = self._query_args(command, index, inputs)
        with self.lock:
            return self._result(self.lib.rbc_query(self.ptr, *args))

    def _batches(self, create, *args):
        cursor = _Ptr()
        try:
            with self.lock:
                self._result(create(self.ptr, *args, c.byref(cursor)))
            while True:
                with self.lock:
                    batch = self._result(self.lib.rbc_next(self.ptr, cursor))
                if not batch:
                    return
                yield batch
        finally:
            self.lib.rbc_close(cursor)

    def events(self, path, **kwargs):
        return self._batches(self.lib.rbc_events, _bytes(path), self._options(kwargs))

    def batches(self, command, index=None, inputs=(), fold=False):
        return self._batches(self.lib.rbc_rows, *self._query_args(command, index, inputs), fold)

    def rows(self, command, index=None, inputs=(), fold=False):
        for batch in self.batches(command, index, inputs, fold):
            for line in batch.splitlines():
                yield json.loads(line)

    def body(self, stream, ident):
        ptr, length = _Ptr(), _Size()
        with self.lock:
            self._result(self.lib.rbc_body(self.ptr, stream, ident, c.byref(ptr), c.byref(length)))
            return bytearray(c.string_at(ptr, length.value))
