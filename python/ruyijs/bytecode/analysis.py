"""Dynamic data-flow and control-flow analysis. No JS evaluation or engine link."""

from __future__ import annotations

import math
import operator
from collections import Counter, defaultdict
from dataclasses import dataclass, field

from .reader import FormatError


_BRANCHES = {"TableSwitch", "Case", "JumpIfTrue", "JumpIfFalse", "And", "Or", "Coalesce"}
_CALLS = {"Call", "CallContent", "CallIgnoresRv", "CallIter", "CallContentIter", "New",
          "NewContent", "SuperCall"}
_LITERALS = {"Zero", "One", "Int8", "Uint16", "Uint24", "Int32", "Double", "True", "False",
             "Null", "String"}
_COPY = {"GetLocal", "SetLocal", "InitLexical", "GetArg", "GetFrameArg", "SetArg", "CheckLexical",
         "SetRval", "RetRval", "Return", "ToNumeric", "Pos"}
_STORE = {"SetLocal", "InitLexical", "SetArg", "SetRval"}
_LOAD = {"GetLocal", "GetArg", "GetFrameArg", "RetRval", "GetRval"}
_GLOBAL_LOADS = {"GetGName", "GetName"}
_GLOBAL_STORES = {"SetGName", "StrictSetGName", "SetName", "StrictSetName", "InitGLexical"}
_PROPERTY_LOADS = {"GetProp", "GetElem"}
_PROPERTY_STORES = {"InitProp", "InitHiddenProp", "InitLockedProp", "SetProp", "StrictSetProp",
                    "InitElem", "InitHiddenElem", "InitLockedElem", "InitElemArray", "InitElemInc",
                    "SetElem", "StrictSetElem"}
_PROPERTY_DELETES = {"DelProp", "StrictDelProp", "DelElem", "StrictDelElem"}


def _property(event, number):
    """Only use recorded identities. Class names and string prefixes can alias."""
    values = event["inputs"]
    if not values or not isinstance(values[0], dict) or "id" not in values[0]:
        return None
    if event["op"] == "InitElemArray":
        key = number
    elif "Elem" in event["op"]:
        key = values[1] if len(values) > 1 else None
    else:
        key = event["atom"]
    if type(key) is float and key.is_integer() and abs(key) < 2**53:
        key = int(key)
    if type(key) in (int, str):
        return (event["stream"], values[0]["id"], str(key))
    return None


def dispatchers(trace, *, min_hits=3):
    """Count observed successors at each branch site within an invocation."""
    previous = {}
    edges = defaultdict(Counter)
    hits = Counter()
    for event in trace:
        if event["kind"] not in {"op", "leave"}:
            continue
        frame = event["stream"], event["frame"]
        prior = previous.pop(frame, None)
        if event["kind"] == "leave":
            continue
        if prior:
            edges[prior][event["pc"]] += 1
        if event["op"] in _BRANCHES:
            site = event["stream"], event["script"], event["pc"], event["op"]
            previous[frame] = site
            hits[site] += 1
    results = []
    for site, count in hits.items():
        targets = edges[site]
        if count < min_hits or len(targets) < 2:
            continue
        total = sum(targets.values())
        entropy = -sum((n / total) * math.log2(n / total) for n in targets.values())
        stream, script, pc, op = site
        results.append({"stream": stream, "script": script, "pc": pc, "op": op,
                        "source": trace.scripts[stream, script].source,
                        "hits": count, "targets": dict(targets.most_common()),
                        "entropy": round(entropy, 5), "score": round(total * entropy, 3)})
    return sorted(results, key=lambda row: -row["score"])


def _i32(x):
    return ((int(x) + 2**31) % 2**32) - 2**31


_NUMERIC = {
    "Add": operator.add, "Sub": operator.sub, "Mul": operator.mul, "Div": operator.truediv,
    "Mod": math.fmod, "Neg": operator.neg, "Inc": lambda x: x + 1, "Dec": lambda x: x - 1,
    "BitNot": lambda x: ~_i32(x), "BitAnd": lambda x, y: _i32(x) & _i32(y),
    "BitOr": lambda x, y: _i32(x) | _i32(y), "BitXor": lambda x, y: _i32(x) ^ _i32(y),
    "Lsh": lambda x, y: _i32(_i32(x) << (int(y) & 31)),
    "Rsh": lambda x, y: _i32(x) >> (int(y) & 31),
    "Ursh": lambda x, y: (_i32(x) & 0xffffffff) >> (int(y) & 31),
    "Lt": operator.lt, "Le": operator.le, "Gt": operator.gt, "Ge": operator.ge,
    "Eq": operator.eq, "Ne": operator.ne, "StrictEq": operator.eq, "StrictNe": operator.ne,
}


def _same(a, b):
    if isinstance(a, bool) or isinstance(b, bool):
        return a is b
    if a == b == 0:
        return math.copysign(1, a) == math.copysign(1, b)
    return a == b


def _fold(op, values, observed):
    # Only fold proven primitive constants. Validate the JS result even for
    # IEEE doubles to reject signed-zero, overflow and coercion differences.
    if op in _COPY and len(values) == 1:
        return _same(values[0], observed)
    if op == "Add" and len(values) == 2 and all(isinstance(x, str) for x in values):
        return values[0] + values[1] == observed
    if op not in _NUMERIC or not all(type(x) in (int, float) for x in values):
        return False
    try:
        result = _NUMERIC[op](*(float(x) for x in values))
        return math.isfinite(result) and _same(result, observed)
    except (ArithmeticError, ValueError, TypeError):
        return False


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

    def ir(self):
        row = {"id": self.index, "stream": self.stream, "frame": self.frame, "script": self.script,
               "pc": self.pc, "op": self.op, "inputs": self.deps, "outputs": self.values}
        if self.operand is not None:
            row["operand"] = self.operand
        if self.constant:
            row["constant"] = self.values[0]
        if self.opaque:
            row["unknown"] = self.opaque
        return row


@dataclass(slots=True)
class _Frame:
    script: int
    caller: int
    arguments: tuple
    direct: bool
    receiver: int = 0
    stack: list = field(default_factory=list)
    slots: dict = field(default_factory=dict)
    last: Instruction | None = None
    result: int = 0
    called: list = field(default_factory=list)
    mutation: tuple | None = None


class Analysis:
    """Build dynamic IR. IDs are event indices in the original recording."""

    def __init__(self, trace, *, max_nodes=1_000_000):
        self.trace = trace
        self.nodes = {}
        self._frames = {}
        self._natives = {}
        self._globals = {}
        self._bindings = {}
        self._properties = {}
        self.returns = []
        self.max_nodes = max_nodes
        for event in trace:
            self._consume(event)
        if trace.status != "complete":
            raise FormatError("slicing requires a complete recording")
        if not trace.options["interpret"]:
            raise FormatError("slicing requires INTERPRET=1 to exclude unobserved JIT segments")

    def _add(self, node):
        if len(self.nodes) >= self.max_nodes:
            raise FormatError(f"IR exceeds {self.max_nodes} nodes, narrow the recording or raise max_nodes")
        self.nodes[node.index] = node
        return node

    def _result(self, node, values):
        node.values = tuple(values)
        if len(values) != 1 or node.opaque or isinstance(values[0], dict):
            return
        if node.op in _LITERALS:
            node.constant = True
        elif node.deps and all(self.nodes[dep].constant for dep in node.deps):
            args = [self.nodes[dep].values[0] for dep in node.deps]
            node.constant = _fold(node.op, args, values[0])

    def _consume(self, e):
        kind, sid = e["kind"], e["stream"]
        if kind == "enter":
            caller = self._frames.get((sid, e["caller"]))
            args = ()
            receiver = 0
            direct = bool(e["direct"] and caller and caller.last and caller.last.op in _CALLS
                          and not caller.called and not caller.last.opaque)
            if direct:
                args = caller.last.deps[2:2 + e["argc"]]
                if len(caller.last.deps) >= 2:
                    receiver = caller.last.deps[1]
            self._frames[sid, e["frame"]] = _Frame(e["script"], e["caller"], args, direct, receiver)
            return
        if "frame" not in e:
            return
        frame = self._frames[sid, e["frame"]]
        if kind == "op":
            self._op(e, frame)
        elif kind == "result":
            if e["error"]:
                frame.last.opaque = "exception"
            else:
                self._result(frame.last, e["values"])
                if frame.mutation:
                    table, key, remove = frame.mutation
                    if remove:
                        table.pop(key, None)
                    else:
                        table[key] = frame.last.index
            frame.mutation = None
            frame.called.clear()
        elif kind == "native":
            at = frame.last
            node = self._add(Instruction(e["index"], sid, e["frame"], frame.script,
                                         at.pc if at else -1, "Native", at.deps if at else (),
                                         e["name"], opaque="native boundary"))
            self._natives[sid, e["id"]] = node
        elif kind == "native_end":
            node = self._natives.pop((sid, e["id"]))
            if e["ok"]:
                node.values = (e["value"],)
            else:
                node.opaque = "native exception"
            if frame.last:
                frame.last.deps += (node.index,)
                frame.called.append(node.index)
        elif kind == "leave":
            del self._frames[sid, e["frame"]]
            if not e["ok"] or not frame.last:
                return
            final = frame.last
            self._result(final, [e["value"]])
            self.returns.append(final.index)
            caller = self._frames.get((sid, frame.caller))
            if caller and caller.last:
                # The child GetArg nodes already point to the actuals used.
                # Keep boundary inputs for indirect calls, proxies and getters.
                if frame.direct and not caller.called and final.op in {"Return", "RetRval"}:
                    caller.last.deps = (final.index,)
                else:
                    caller.last.deps += (final.index,)
                caller.called.append(final.index)

    def _op(self, e, frame):
        sid = e["stream"]
        stack = frame.stack
        depth = e["depth"]
        if depth > 1 << 20:
            raise FormatError("excessive operand stack depth")
        if depth < len(stack):
            del stack[depth:]
        elif depth > len(stack):
            stack.extend([0] * (depth - len(stack)))
        n = e["uses"]
        inputs = tuple(stack[depth - n:])
        del stack[depth - n:]
        op = e["op"]
        number = int.from_bytes(bytes.fromhex(e["imm"]), "little")
        atom = e["atom"]
        operand = atom if atom is not None else number if e["imm"] else None
        unknown = "stack input unavailable" if e["short"] or 0 in inputs else ""
        if op in _LOAD:
            if op == "GetLocal":
                producer = frame.slots.get(("local", number))
            elif op in {"GetRval", "RetRval"}:
                producer = frame.result
            else:
                producer = frame.slots.get(("arg", number))
                if producer is None and number < len(frame.arguments):
                    producer = frame.arguments[number]
            if producer:
                inputs = (producer,)
            else:
                unknown = "frame input"
        elif op == "FunctionThis":
            if frame.receiver:
                inputs = (frame.receiver,)
            else:
                unknown = "receiver"
        elif op == "GetActualArg":
            arg = e["inputs"][0] if e["inputs"] else None
            if type(arg) is int and 0 <= arg < len(frame.arguments):
                inputs += (frame.arguments[arg],)
            else:
                unknown = "dynamic argument"
        elif op in _GLOBAL_LOADS:
            producer = self._globals.get((sid, atom)) if isinstance(atom, str) else None
            if producer:
                inputs = (producer,)
            unknown = "dynamic name resolution"
        elif op == "DupAt":
            inputs = (stack[-1 - number],) if number < len(stack) else ()
            if not inputs:
                unknown = "stack input unavailable"
        elif op == "GetAliasedVar":
            producer = self._bindings.get((sid, e["binding"])) if e["binding"] else None
            if producer:
                inputs = (producer,)
            else:
                unknown = "environment input"
        elif op in _PROPERTY_LOADS:
            producer = self._properties.get(_property(e, number))
            if producer:
                inputs += (producer,)
            # An accessor, prototype or native mutation can still intervene.
            unknown = "observed property write" if producer else "heap read"
        elif op in {"GetPropSuper", "GetElemSuper", "GetAliasedDebugVar", "GetImport", "GetBoundName"}:
            unknown = "heap or environment read"
        elif op in {"Pick", "Unpick"} and number < len(stack):
            if op == "Pick":
                stack.append(stack.pop(-number - 1))
            else:
                value = stack.pop()
                stack.insert(len(stack) - number, value)
        node = self._add(Instruction(e["index"], sid, e["frame"], e["script"], e["pc"], op,
                                     tuple(i for i in inputs if i), operand, opaque=unknown))
        if op == "SetRval":
            self._result(node, e["inputs"])
        if op in _STORE:
            if op == "SetRval":
                frame.result = node.index
            else:
                frame.slots["arg" if op == "SetArg" else "local", number] = node.index
        elif op in _GLOBAL_STORES and isinstance(atom, str):
            frame.mutation = self._globals, (sid, atom), False
        elif op in {"SetAliasedVar", "InitAliasedLexical"} and e["binding"]:
            frame.mutation = self._bindings, (sid, e["binding"]), False
        elif op in _PROPERTY_STORES or op in _PROPERTY_DELETES:
            key = _property(e, number)
            if key is not None:
                frame.mutation = self._properties, key, op in _PROPERTY_DELETES
        if op == "Swap":
            stack.extend(reversed(inputs))
        elif op in {"Dup", "Dup2"}:
            stack.extend(inputs * 2)
        else:
            stack.extend([node.index] * e["defs"])
        frame.last = node
        frame.called.clear()

    def _root(self, index):
        if index is None and self.returns:
            index = self.returns[-1]
        if index not in self.nodes:
            raise ValueError("choose the index of an op or native event")
        return index

    def _cuts(self, stop_at):
        boundaries = set(stop_at)
        missing = boundaries.difference(self.nodes)
        if missing:
            raise ValueError(f"unknown source indices {sorted(missing)}")
        return boundaries

    def _constants(self, boundaries):
        # Constants can only propagate along earlier, proven primitive
        # producers. A user-marked input overrides even a literal value.
        constants = set()
        for ident, node in self.nodes.items():
            if node.constant and ident not in boundaries and all(i in constants for i in node.deps):
                constants.add(ident)
        return constants

    def _walk(self, index, boundaries, constants):
        pending = [self._root(index)]
        seen = set()
        while pending:
            current = pending.pop()
            if current in seen:
                continue
            seen.add(current)
            node = self.nodes[current]
            if current not in boundaries and current not in constants:
                pending.extend(node.deps)
        return seen

    def backwards(self, index=None, *, stop_at=(), fold=False):
        """Return all dynamic producers, including the selected instruction."""
        boundaries = self._cuts(stop_at)
        return self._walk(index, boundaries, self._constants(boundaries) if fold else set())

    def slice(self, index=None, *, stop_at=(), fold=False):
        """Emit one IR row per producer, sorted by dynamic event id."""
        boundaries = self._cuts(stop_at)
        constants = self._constants(boundaries)
        for ident in sorted(self._walk(index, boundaries, constants if fold else set())):
            node = self.nodes[ident]
            row = node.ir()
            if ident not in constants:
                row.pop("constant", None)
            if ident in boundaries:
                row["inputs"] = ()
                row["op"] = "Input"
            elif fold and ident in constants:
                row["inputs"] = ()
                row["op"] = "Const"
            yield row

    def taint(self, index=None, *, sources=()):
        """Backward data dependencies to user-selected or unresolved sources."""
        sources = self._cuts(sources)
        reaches = self.backwards(index, stop_at=sources)
        unresolved = sorted(i for i in reaches if self.nodes[i].opaque)
        return {"sink": self._root(index), "reached": sorted(reaches & sources),
                "unknown": unresolved, "dependencies": sorted(reaches)}
