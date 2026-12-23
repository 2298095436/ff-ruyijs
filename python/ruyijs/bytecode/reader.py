"""Streaming decoder for the little-endian RUYIBC v1 format."""

from __future__ import annotations

import math
import struct
from dataclasses import dataclass, field
from pathlib import Path

_HEADER = struct.Struct("<8sHHIQQ")
_BLOCK = struct.Struct("<IIII")
_RECORD = struct.Struct("<HBB")
_OPTIONS = ("chain", "native", "vault", "seeded", "interpret", "stats", "object_ids")
_STOPS = ("complete", "budget", "queue", "producer", "allocation", "invalid", "io", "limit")
_ORIGINS = ("", "root", "child", "eval", "Function", "eval.literal", "blob", "worker",
            "import", "chain", "module", "timer")
_ENCODINGS = ("missing", "utf-8", "utf-16-le", "bytes", "latin-1")
_STATS = ("baseline_interpreter", "baseline_compiler", "ion", "osr", "selected_jit")


class FormatError(ValueError):
    """Malformed, inconsistent or unsupported recording."""


class IncompleteTrace(FormatError):
    """The recording has a gap or an explicit stop marker."""


def _require(valid, message):
    if not valid:
        raise FormatError(message)


class _Cursor:
    __slots__ = ("buf", "pos")

    def __init__(self, buf):
        self.buf = buf
        self.pos = 0

    def take(self, n):
        start = self.pos
        self.pos += n
        _require(self.pos <= len(self.buf), "short record")
        return self.buf[start:self.pos]

    def rest(self):
        return self.take(len(self.buf) - self.pos)

    def unpack(self, fmt):
        data = struct.unpack_from("<" + fmt, self.buf, self.pos)
        self.pos += struct.calcsize("<" + fmt)
        return data

    def byte(self):
        self.pos += 1
        return self.buf[self.pos - 1]

    def value(self):
        tag = self.byte()
        if tag == 0:
            return {"type": "undefined"}
        if tag == 1:
            return None
        if tag in (2, 3):
            return tag == 3
        if tag == 4:
            return self.unpack("i")[0]
        if tag == 5:
            x, = self.unpack("d")
            if math.isfinite(x):
                return x
            return {"type": "double", "value": str(x)}
        if tag == 6:
            length, count = self.unpack("IB")
            _require(count <= min(length, 24), "bad string summary")
            text = self.take(count * 2).decode("utf-16-le", "surrogatepass")
            return text if length == count else {"type": "string", "length": length, "prefix": text}
        if tag in (7, 11):
            obj = {"type": "object"}
            if tag == 11:
                obj["id"], = self.unpack("Q")
                _require(obj["id"], "invalid object identity")
            size = self.byte()
            _require(size <= 24, "invalid class name")
            obj["class"] = self.take(size).decode("utf-8", "replace")
            return obj
        if tag in (8, 9):
            return {"type": "symbol" if tag == 8 else "bigint"}
        if tag == 10:
            return {"type": "magic", "reason": self.unpack("I")[0]}
        raise FormatError(f"unknown value tag {tag}")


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
class _Frame:
    id: int
    script: int
    caller: int
    parent: int
    pending: int | None = None
    pc: int | None = None


@dataclass(slots=True)
class _Stream:
    pid: int
    sequence: int = 0
    opcodes: dict = field(default_factory=dict)
    frames: list = field(default_factory=list)
    natives: list = field(default_factory=list)
    args: tuple | None = None
    last_id: int = 0


class Trace:
    """Single-pass iterator. Source and script tables fill as records arrive."""

    def __init__(self, path, *, allow_partial=False):
        self.path = Path(path)
        self.allow_partial = allow_partial
        self.sources = {}
        self.tasks = {}
        self.sites = {}
        self.callers = {}
        self._parents = set()
        self.scripts = {}
        self.stats = {}
        self.streams = {}
        self.options = {}
        self.seed = None
        self.status = "unread"
        self.blocks = 0
        self.events = 0

    def __iter__(self):
        if self.status != "unread":
            raise RuntimeError("open a new Trace for each pass")
        self.status = "reading"
        try:
            with self.path.open("rb") as f:
                yield from self._read(f)
        except IncompleteTrace as exc:
            self.status = str(exc)
            if not self.allow_partial:
                raise
        except (struct.error, IndexError, KeyError, UnicodeError) as exc:
            raise FormatError(f"invalid data in block {self.blocks}") from exc

    def _read(self, f):
        header = f.read(_HEADER.size)
        if len(header) != _HEADER.size:
            raise IncompleteTrace("missing header")
        magic, version, engine, options, seed, budget = _HEADER.unpack(header)
        _require(magic == b"RUYIBC\r\n" and version == 1 and engine == 160, "unsupported format")
        _require(options < 1 << len(_OPTIONS), "unknown header option")
        _require(_HEADER.size + _BLOCK.size <= budget <= 1 << 40, "invalid file budget")
        self.options = {name: bool(options & (1 << n)) for n, name in enumerate(_OPTIONS)}
        _require(self.options["interpret"] if self.options["seeded"] else seed == 0, "invalid seed")
        self.seed = seed if self.options["seeded"] else None
        while True:
            data = f.read(_BLOCK.size)
            if len(data) != _BLOCK.size:
                raise IncompleteTrace("missing footer or incomplete block")
            length, stream, pid, seq = _BLOCK.unpack(data)
            _require(f.tell() + length <= budget, "file exceeds declared budget")
            if not length:
                _require(not stream and seq == self.blocks and pid < len(_STOPS), "invalid footer")
                _require(not f.read(1), "trailing bytes")
                if pid:
                    raise IncompleteTrace(_STOPS[pid])
                self._finish()
                self.status = "complete"
                return
            _require(0 < length <= 16384 and stream and pid, "invalid block")
            state = self.streams.setdefault(stream, _Stream(pid))
            if seq != state.sequence or pid != state.pid:
                raise IncompleteTrace(f"stream {stream} discontinuity")
            state.sequence += 1
            buf = f.read(length)
            if len(buf) != length:
                raise IncompleteTrace("incomplete block")
            pos = 0
            while pos < length:
                size, kind, flags = _RECORD.unpack_from(buf, pos)
                _require(4 <= size <= length - pos, "invalid record size")
                cur = _Cursor(buf[pos + 4:pos + size])
                event = self._record(cur, stream, state, kind, flags)
                _require(cur.pos == len(cur.buf), "trailing record data")
                pos += size
                if event:
                    self.events += 1
                    yield {"index": self.events, "stream": stream, "pid": pid, **event}
            self.blocks += 1

    def _site(self, ident, parent, sid, state):
        # Retain only stacks that created a source or scheduled a task.
        # A single shared script can serve many different callers.
        stack = state.frames
        if not parent or not stack or self.scripts[sid, stack[-1].script].source != parent:
            return
        self.sites[ident] = {"stream": sid, "frame": stack[-1].id, "pc": stack[-1].pc}
        for pos in range(len(stack) - 1, -1, -1):
            frame = stack[pos]
            if (sid, frame.id) in self.callers:
                break
            self.callers[sid, frame.id] = {
                "stream": sid, "frame": frame.id, "script": frame.script,
                "source": self.scripts[sid, frame.script].source,
                "caller": frame.caller, "parent": frame.parent,
                "call_pc": stack[pos - 1].pc if frame.caller else None,
            }
            if not frame.caller:
                break

    def _record(self, cur, sid, state, kind, flags):
        _require(sid not in self.stats, "record after stream statistics")
        _require(state.args is None or kind == 12, "missing argument chunk")
        _require(not flags or kind in (2, 4, 6, 7, 8, 9, 10, 11, 14), "unexpected flags")
        _require(flags <= (7 if kind in (4, 6, 8) else 3 if kind == 2 else 1), "unknown flags")
        if kind == 1:
            op, length, uses, defs, fmt = cur.unpack("BBbbI")
            name = cur.rest().decode("ascii")
            _require(length and name and uses >= -1 and defs >= 0 and op not in state.opcodes,
                     "bad opcode dictionary")
            state.opcodes[op] = (name, length, uses, defs, fmt)
            return
        if kind == 2:
            ident, parent, engine_id, size, origin, encoding, n = cur.unpack("IIIIBBH")
            _require(ident and ident not in self.sources and ident not in self.tasks and
                     parent < ident and origin and n <= 8192, "invalid source")
            url = cur.take(n).decode("utf-8", "replace")
            _require(not size or encoding and self.options["vault"], "unexpected source body")
            _require(encoding != 2 or size % 2 == 0, "odd UTF-16 source size")
            source = Source(ident, parent, engine_id, size, _ORIGINS[origin], _ENCODINGS[encoding],
                            url, sid, state.pid, bool(flags & 1), bool(flags & 2))
            self.sources[ident] = source
            self._site(ident, parent, sid, state)
            return {"kind": "source", "source": ident, "origin": source.origin, "parent": parent,
                    "failed": source.failed}
        if kind in (3, 5):
            ident, offset = cur.unpack("II")
            if kind == 3:
                entry = self.sources[ident]
                _require(entry.stream == sid, "source stream mismatch")
                buf = entry.data
            else:
                entry = self.scripts[sid, ident]
                buf = entry.code
            chunk = cur.rest()
            _require(chunk and len(buf) == offset and offset + len(chunk) <= entry.size,
                     "invalid chunk offset or length")
            buf.extend(chunk)
            return
        if kind == 4:
            _require(not flags & 2 or flags & 4, "arguments on non-function")
            script = Script(*cur.unpack("7I"), cur.value(), bool(flags & 1), bool(flags & 2),
                            cur.unpack("H")[0] if flags & 4 else None)
            _require(script.id and (sid, script.id) not in self.scripts and script.source in self.sources and
                     not self.sources[script.source].failed and
                     self.sources[script.source].stream == sid and script.main < script.size and
                     script.start <= script.end, "invalid script")
            self.scripts[sid, script.id] = script
            return {"kind": "script", "source": script.source, "script": script.id,
                    "name": script.name, "line": script.line}
        if kind == 6:
            frame, caller, script, parent, argc = cur.unpack("5I")
            entry = self.scripts[sid, script]
            _require(len(entry.code) == entry.size and frame > state.last_id, "invalid frame")
            _require(not caller or state.frames and state.frames[-1].id == caller, "invalid caller")
            _require(not flags & 4 or caller and flags & 1 and not flags & 2, "invalid direct call")
            _require(not argc or flags & 1, "non-function arguments")
            if parent and parent not in self.sources and parent not in self.tasks:
                self._parents.add(parent)
            state.last_id = frame
            state.frames.append(_Frame(frame, script, caller, parent))
            if argc:
                state.args = (frame, 0, argc)
            return {"kind": "enter", "frame": frame, "caller": caller, "script": script,
                    "parent": parent, "source": entry.source, "argc": argc,
                    "this": cur.value() if flags & 1 else None, "resume": bool(flags & 2),
                    "direct": bool(flags & 4)}
        if kind == 7:
            frame, = cur.unpack("I")
            _require(state.frames and state.frames[-1].id == frame, "mismatched leave")
            _require(not state.natives or state.natives[-1][1] != frame, "leave inside native call")
            state.frames.pop()
            return {"kind": "leave", "frame": frame, "ok": bool(flags),
                    "value": cur.value() if flags else None}
        if kind == 8:
            top = state.frames[-1]
            frame, script = top.id, top.script
            _require(not top.pending, "missing opcode result")
            pc, depth, op, count = cur.unpack("IIBB")
            name, length, uses, defs, _ = state.opcodes[op]
            code = self.scripts[sid, script].code
            _require(pc + length <= len(code) and code[pc] == op, "opcode does not match script")
            total = cur.unpack("I")[0] if flags & 2 else count
            binding = None
            if flags & 4:
                binding = cur.unpack("QI")
                _require(binding[0] and self.options["object_ids"] and
                         name in ("GetAliasedVar", "SetAliasedVar", "InitAliasedLexical"),
                         "invalid lexical binding")
            if uses == -1:
                # SpiderMonkey 160 StackUses. Calls consume the callee and
                # receiver, and constructors also pop newTarget.
                _require(length == 3, "invalid variable-length stack effect")
                uses = int.from_bytes(code[pc + 1:pc + 3], "little")
                if name != "PopN":
                    uses += 2 + (name in ("New", "NewContent", "SuperCall"))
            _require(total == min(uses, depth) and count == min(total, 128) and
                     bool(flags & 1) == (uses > depth) and bool(flags & 2) == (total > count),
                     "invalid stack input count")
            if total > count:
                state.args = (0, 0, total - count)
            top.pending = defs
            top.pc = pc
            return {"kind": "op", "frame": frame, "script": script, "pc": pc, "op": name,
                    "opcode": op, "depth": depth, "uses": total, "defs": defs,
                    "imm": code[pc + 1:pc + length].hex(), "short": bool(flags & 1),
                    "atom": self.scripts[sid, script].names.get(pc), "binding": binding,
                    "inputs": [cur.value() for _ in range(count)]}
        if kind == 9:
            top = state.frames[-1]
            frame, pending = top.id, top.pending
            n = cur.byte()
            _require(pending is not None and n <= pending and (not flags or not n),
                     "orphan opcode result")
            top.pending = None
            return {"kind": "result", "frame": frame, "error": bool(flags),
                    "values": [cur.value() for _ in range(n)]}

        if kind == 10:
            ident, frame, argc = cur.unpack("III")
            _require(self.options["native"] and ident > state.last_id and state.frames and
                     state.frames[-1].id == frame,
                     "invalid native entry")
            state.last_id = ident
            state.natives.append((ident, frame))
            if argc:
                state.args = (ident, 0, argc)
            return {"kind": "native", "id": ident, "frame": frame, "argc": argc,
                    "name": cur.value(), "new_target" if flags else "this": cur.value()}
        if kind == 11:
            ident, = cur.unpack("I")
            _require(state.natives and state.frames and state.natives[-1] == (ident, state.frames[-1].id),
                     "unmatched native return")
            _, frame = state.natives.pop()
            return {"kind": "native_end", "id": ident, "frame": frame,
                    "ok": bool(flags), "value": cur.value() if flags else None}
        if kind == 12:
            ident, offset, n = cur.unpack("IIH")
            _require(state.args and state.args[:2] == (ident, offset) and 0 < n <= 128,
                     "unexpected argument chunk")
            total = state.args[2]
            _require(offset + n <= total, "excess arguments")
            state.args = (ident, offset + n, total) if offset + n < total else None
            return {"kind": "arguments", "id": ident, "offset": offset,
                    "values": [cur.value() for _ in range(n)]}
        if kind == 13:
            _require(self.options["stats"] and not state.frames and not state.natives, "invalid statistics")
            self.stats[sid] = dict(zip(_STATS, cur.unpack("5Q")))
            return {"kind": "stats", **self.stats[sid]}
        if kind == 14:
            ident, parent = cur.unpack("II")
            _require(ident not in self.tasks and ident not in self.sources and 0 < parent < ident,
                     "invalid task")
            task = {"id": ident, "parent": parent, "name": cur.rest().decode("ascii"),
                    "phase": "resume" if flags else "schedule"}
            self.tasks[ident] = dict(task, stream=sid, pid=state.pid)
            if not flags:
                self._site(ident, parent, sid, state)
            return {"kind": "task", **task}
        if kind == 15:
            ident, pc = cur.unpack("II")
            script = self.scripts[sid, ident]
            _require(pc < script.size and pc not in script.names, "invalid atom pc")
            script.names[pc] = cur.value()
            return
        raise FormatError(f"unknown record type {kind}")

    def _finish(self):
        for state in self.streams.values():
            if state.args or state.frames or state.natives:
                raise IncompleteTrace("unclosed frame, argument list or native call")
        parents = self.tasks.keys() | self.sources.keys() | {0}
        _require(self._parents <= parents, "missing frame parent")
        for item in self.tasks.values():
            _require(item["parent"] in parents, "missing task parent")
        for source in self.sources.values():
            _require(source.parent in parents, "missing source parent")
            if len(source.data) != source.size:
                raise IncompleteTrace(f"incomplete source {source.id}")
        for script in self.scripts.values():
            if len(script.code) != script.size:
                raise IncompleteTrace(f"incomplete script {script.id}")

    def lineage(self, ident):
        """Walk from a source or task to its root, including cross-worker links."""
        active = None
        seen = set()
        while ident:
            key = (ident, (active["stream"], active["frame"]) if active else None)
            _require(key not in seen, "cyclic lineage")
            seen.add(key)
            if ident in self.sources:
                node = self.sources[ident].metadata()
            else:
                node = dict(self.tasks[ident])
            if active and active["source"] == ident and node.get("origin") == "chain":
                # Skip recursion within a single shared source and recover
                # the actual caller instead of its first registration.
                node["registered_parent"] = node["parent"]
                while active and active["source"] == ident:
                    node["parent"] = active["parent"]
                    call_pc = active["call_pc"]
                    active = self.callers.get((active["stream"], active["caller"]))
                if active:
                    node["site"] = {"stream": active["stream"], "frame": active["frame"], "pc": call_pc}
                if node["parent"] == ident:
                    node["parent"] = node["registered_parent"]
            else:
                site = self.sites.get(ident)
                active = self.callers[site["stream"], site["frame"]] if site else None
                if site:
                    node["site"] = site
            yield node
            ident = node["parent"]
