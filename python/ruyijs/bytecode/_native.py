"""Bounded streaming and lifetime management for the offline C ABI."""

from __future__ import annotations

import ctypes as c
from functools import lru_cache
import json
import os
from queue import Empty, Full, Queue
from threading import Event, Lock, Thread

from ._build import library_path


class FormatError(ValueError):
    """Malformed, inconsistent or unsupported recording."""


class IncompleteTrace(FormatError):
    """The recording has a gap or an explicit stop marker."""


_Write = c.CFUNCTYPE(c.c_int, c.c_void_p, c.c_size_t)
_Ptr, _Str, _Size, _U32, _U64 = c.c_void_p, c.c_char_p, c.c_size_t, c.c_uint32, c.c_uint64


@lru_cache(maxsize=1)
def library():
    lib = c.CDLL(os.fspath(library_path()))
    for name, result, args in (
        ("abi", _U32, []), ("new", _Ptr, []), ("free", None, [_Ptr]),
        ("run", c.c_int, [_Ptr, _Str, _Str, c.POINTER(_Str), _Write]),
        ("query", c.c_int, [_Ptr, _Str, _U64, c.POINTER(_U64), _Size, c.c_int, _Write]),
        ("rows", c.c_int, [_Ptr, _Str, _U64, c.POINTER(_U64), _Size, c.c_int, c.POINTER(_Ptr)]),
        ("next", c.c_int, [_Ptr, _Ptr]), ("close", None, [_Ptr]),
        ("result", _Str, [_Ptr]),
        ("body", c.c_int, [_Ptr, _U32, _U32, c.POINTER(_Ptr), c.POINTER(_Size)]),
    ):
        fn = getattr(lib, f"rbc_{name}")
        fn.argtypes, fn.restype = args, result
    if lib.rbc_abi() != 2:
        raise OSError("incompatible bytecode library")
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

    def _call(self, fn, args, write):
        errors = []

        def receive(ptr, length):
            try:
                write(c.string_at(ptr, length))
                return 0
            except BaseException as exc:
                errors.append(exc)
                return 1

        with self.lock:
            code = fn(self.ptr, *args, _Write(receive) if write else _Write())
            if errors:
                raise errors[0]
            return self._result(code)

    def run(self, command, path, *, write=None, **kwargs):
        args = []
        for key, value in kwargs.items():
            if value is None or value is False:
                continue
            for item in (value if isinstance(value, (tuple, list)) else [value]):
                args.extend([key.encode(), _bytes(item)])
        argv = (_Str * (len(args) + 1))(*args, None)
        return self._call(self.lib.rbc_run, (command.encode(), _bytes(path), argv), write)

    def _query_args(self, command, index, inputs, fold):
        sink = 0 if index is None else _id(index)
        inputs = tuple(map(_id, inputs))
        ids = (_U64 * len(inputs))(*inputs)
        return command.encode(), sink, ids, len(ids), fold

    def query(self, command, index=None, inputs=(), fold=False, *, write=None):
        return self._call(self.lib.rbc_query, self._query_args(command, index, inputs, fold), write)

    def rows(self, command, index=None, inputs=(), fold=False):
        args = self._query_args(command, index, inputs, fold)
        cursor = _Ptr()
        with self.lock:
            self._result(self.lib.rbc_rows(self.ptr, *args, c.byref(cursor)))
        try:
            while True:
                with self.lock:
                    batch = self._result(self.lib.rbc_next(self.ptr, cursor))
                if not batch:
                    return
                for line in batch.splitlines():
                    yield json.loads(line)
        finally:
            self.lib.rbc_close(cursor)

    def body(self, stream, ident):
        ptr, length = _Ptr(), _Size()
        with self.lock:
            self._result(self.lib.rbc_body(self.ptr, stream, ident, c.byref(ptr), c.byref(length)))
            return bytearray(c.string_at(ptr, length.value))


def rows(call):
    """Adapt native output batches to a Python iterator with backpressure."""
    queue = Queue(maxsize=2)
    stop = Event()
    errors = []

    def send(data):
        while not stop.is_set():
            try:
                queue.put(data, timeout=0.1)
                return
            except Full:
                pass
        raise GeneratorExit

    def produce():
        try:
            call(write=send)
        except BaseException as exc:
            errors.append(exc)

    thread = Thread(target=produce, daemon=True)
    thread.start()
    try:
        while True:
            try:
                batch = queue.get(timeout=0.01)
            except Empty:
                if not thread.is_alive() and queue.empty():
                    break
                continue
            for line in batch.splitlines():
                yield json.loads(line)
        if errors:
            raise errors[0]
    finally:
        stop.set()
        thread.join()
