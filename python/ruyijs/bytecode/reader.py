"""Python views of metadata and events decoded by the native RUYIBC reader."""

from __future__ import annotations

from contextlib import closing
from dataclasses import dataclass, field
from functools import cached_property
import json
from pathlib import Path

from ._native import FormatError, IncompleteTrace, Session

__all__ = ["FormatError", "IncompleteTrace", "Index", "Script", "Source", "Trace"]


@dataclass(slots=True)
class Source:
    id: int
    parent: int
    engine_id: int
    size: int
    origin: str
    encoding: str
    url: str
    stream: int
    pid: int
    shortened: bool = False
    failed: bool = False
    data: bytearray = field(default_factory=bytearray, repr=False)

    @property
    def text(self):
        """Return the original source text, or None for absent/binary data."""
        if self.encoding in {"missing", "bytes"}:
            return None
        if len(self.data) != self.size:
            raise IncompleteTrace(f"incomplete source {self.id}")
        return self.data.decode(self.encoding, "surrogatepass")

    def metadata(self):
        return {k: getattr(self, k) for k in self.__slots__ if k != "data"}


@dataclass(slots=True)
class Script:
    id: int
    source: int
    start: int
    end: int
    size: int
    main: int
    line: int
    name: object
    self_hosted: bool
    mapped_args: bool
    formals: int | None
    code: bytearray = field(default_factory=bytearray, repr=False)
    names: dict = field(default_factory=dict, repr=False)


@dataclass(slots=True)
class _Stream:
    pid: int
    sequence: int
    opcodes: dict


def _integer_keys(mapping):
    return {int(k): v for k, v in mapping.items()}


class Index:
    """A reusable sidecar path. Each query opens and checks its own files."""

    def __init__(self, path, index=None):
        self.path = Path(path)
        self.index = Path(index) if index is not None else self.path.with_suffix(".rbi")

    def build(self):
        """Create a sidecar without replacing an existing file."""
        return json.loads(Session().run("index", self.path, output=self.index))

    def windows(self, *, stream=None, frame=None, task=None, tasks=False, script=None,
                function=None, min_ops=0, max_ops=None, limit=20):
        """List the largest matching invocations, including nested JS calls."""
        return json.loads(Session().run(
            "windows", self.path, index=self.index, stream=stream, frame=frame, task=task,
            tasks=tasks, script=script, function=function, min_ops=min_ops, max_ops=max_ops,
            limit=limit))

    def extract(self, output, **selection):
        """Export a standalone .rbw using the same selectors as trace()."""
        return json.loads(Session().run("extract", self.path, output=output,
                                        **self.trace(**selection)._args))

    def trace(self, **selection):
        return Trace(self.path, index=self.index, **selection)


class Trace:
    """A single native pass. Metadata is available after the pass completes.

    For a window, pass a standalone .rbw path or an original recording with
    index=... and a selector such as frame=... or start_op=... and count=....
    Event indices always refer to the original recording.
    """

    def __init__(self, path, *, allow_partial=False, index=None, stream=None,
                 frame=None, task=None, script=None, function=None, occurrence=None,
                 first=None, last=None, start_op=None, count=None):
        self.path = Path(path)
        self.allow_partial = allow_partial
        self._args = dict(partial=allow_partial, index=index, stream=stream, frame=frame,
                          task=task, script=script, function=function, occurrence=occurrence,
                          first=first, last=last, start_op=start_op, count=count)
        for name in ("stream", "frame", "task", "script", "occurrence",
                     "first", "last", "start_op", "count"):
            value = self._args[name]
            if value is not None and (type(value) is not int or value <= 0):
                raise ValueError(f"{name} must be a positive integer")
        self.status = "unread"
        self.events = self.blocks = 0
        self.window = False
        self.stats = {}
        self.options = {}
        self.seed = None

    def _begin(self):
        if self.status != "unread":
            raise RuntimeError("open a new Trace for each pass")
        self._session = Session()
        self.status = "reading"

    def _run(self, command, **kwargs):
        self._begin()
        try:
            data = self._session.run(command, self.path, bodies=True, **self._args, **kwargs)
        except (OSError, ValueError) as exc:
            self.status = str(exc)
            raise
        self._finish(data if command == "summary" else self._session.query("summary"))
        return data

    def _finish(self, summary):
        info = json.loads(summary)
        self.stats = _integer_keys(info["stats"])
        self.events, self.blocks = info["events"], info["blocks"]
        self.options, self.seed = info["options"], info["seed"]
        self.status, self.window = info["status"], info["window"]

    def summary(self):
        """Validate, count and load metadata without materializing events."""
        return json.loads(self._run("summary"))

    def __iter__(self):
        self._begin()
        try:
            with closing(self._session.events(self.path, bodies=True, **self._args)) as batches:
                for batch in batches:
                    for line in batch.splitlines():
                        event = json.loads(line)
                        if event.get("binding") is not None:
                            event["binding"] = tuple(event["binding"])
                        yield event
            self._finish(self._session.query("summary"))
        except (OSError, ValueError) as exc:
            self.status = str(exc)
            raise
        finally:
            if self.status == "reading":
                self.status = "cancelled"
                del self._session

    @cached_property
    def _tables(self):
        if self.status in ("unread", "reading", "cancelled"):
            raise RuntimeError("finish the Trace pass before reading metadata")
        return json.loads(self._session.query("tables"))

    @cached_property
    def sources(self):
        return {r["id"]: Source(**r, data=self._session.body(0, r["id"]))
                for r in self._tables["sources"]}

    @cached_property
    def tasks(self):
        return {r["id"]: r for r in self._tables["tasks"]}

    @cached_property
    def sites(self):
        return _integer_keys(self._tables["sites"])

    @cached_property
    def callers(self):
        return {(r["stream"], r["frame"]): r for r in self._tables["callers"]}

    @cached_property
    def streams(self):
        return {r["id"]: _Stream(r["pid"], r["sequence"],
                                 {int(k): tuple(v) for k, v in r["opcodes"].items()})
                for r in self._tables["streams"]}

    @cached_property
    def scripts(self):
        scripts = {}
        for entry in self._tables["scripts"]:
            row = entry.copy()
            key = row.pop("stream"), row["id"]
            row["names"] = _integer_keys(row["names"])
            scripts[key] = Script(**row, code=self._session.body(*key))
        return scripts

    def lineage(self, ident):
        """Walk from a source or task to its root, including cross-worker links."""
        if self.status in ("unread", "reading", "cancelled"):
            raise RuntimeError("finish the Trace pass before reading metadata")
        yield from json.loads(self._session.query("lineage", ident))
