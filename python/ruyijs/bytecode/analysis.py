"""Thin Python views of the native dynamic data-flow graph."""

from __future__ import annotations

from collections.abc import Mapping
from dataclasses import dataclass
import json

from .reader import _integer_keys


def dispatchers(trace, *, min_hits=3, limit=None):
    """Rank observed branch sites, optionally returning only the top results."""
    results = json.loads(trace._run("hotspots", min_hits=min_hits, limit=limit))
    for row in results:
        row["targets"] = _integer_keys(row["targets"])
    return results


@dataclass(slots=True)
class Instruction:
    index: int
    stream: int
    frame: int
    script: int
    pc: int
    op: str
    deps: tuple
    operand: object = None
    values: tuple = ()
    opaque: str = ""
    constant: bool = False
    summary: str = ""
    memory: dict | None = None

    def ir(self):
        row = {"id": self.index, "stream": self.stream, "frame": self.frame, "script": self.script,
               "pc": self.pc, "op": self.op, "inputs": self.deps, "outputs": self.values}
        if self.operand is not None:
            row["operand"] = self.operand
        if self.constant:
            row["constant"] = self.values[0]
        if self.opaque:
            row["unknown"] = self.opaque
        if self.summary:
            row["summary"] = self.summary
        if self.memory is not None:
            row["memory"] = self.memory
        return row


def _ir(row):
    row["inputs"] = tuple(row["inputs"])
    row["outputs"] = tuple(row["outputs"])
    return row


def _instruction(row):
    return Instruction(row["id"], row["stream"], row["frame"], row["script"], row["pc"],
                       row["op"], tuple(row["inputs"]), row.get("operand"), tuple(row["outputs"]),
                       row.get("unknown", ""), "constant" in row, row.get("summary", ""), row.get("memory"))


class _Nodes(Mapping):
    """Read-only view. Materialize only the nodes requested by the caller."""

    def __init__(self, session, size):
        self._session = session
        self._size = size

    def __len__(self):
        return self._size

    def __getitem__(self, key):
        if isinstance(key, int) and 0 < key < 1 << 64:
            row = json.loads(self._session.query("node", key))
            if row is not None:
                return _instruction(row)
        raise KeyError(key)

    def __iter__(self):
        return self._session.rows("keys")

    def values(self):
        return map(_instruction, self._session.rows("nodes"))

    def items(self):
        return ((node.index, node) for node in self.values())


class Analysis:
    """Graph of a complete recording or a bounded view of one stream."""

    def __init__(self, trace, *, max_nodes=1_000_000):
        self.trace = trace
        self.max_nodes = max_nodes
        size = int(trace._run("graph", max_nodes=max_nodes))
        self._session = trace._session
        self.nodes = _Nodes(self._session, size)

    @property
    def returns(self):
        return json.loads(self._session.query("returns"))

    def backwards(self, index=None, *, stop_at=(), fold=False):
        """Return all dynamic producers, including the selected instruction."""
        return set(self._session.rows("backwards", index, stop_at, fold))

    def slice(self, index=None, *, stop_at=(), fold=False):
        """Emit IR in original event order, retaining user-marked inputs."""
        for row in self._session.rows("slice", index, stop_at, fold):
            yield _ir(row)

    def taint(self, index=None, *, sources=()):
        """Trace data dependencies to selected or unresolved sources."""
        return json.loads(self._session.query("taint", index, sources))
