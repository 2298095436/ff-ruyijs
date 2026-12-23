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
_SPREAD = {"SpreadCall", "SpreadEval", "StrictSpreadEval", "SpreadNew", "SpreadSuperCall"}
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


def _identity(value):
    if isinstance(value, dict) and value.get("type") == "object":
        return value.get("id")
    return None


def _property(event, number):
    """Only use recorded identities. Class names and string prefixes can alias."""
    values = event["inputs"]
    if not values or not _identity(values[0]):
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
        return (event["stream"], values[0]["id"]), str(key)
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
    natives: list = field(default_factory=list)
    mutation: tuple | None = None
    mapped: dict | None = None

    def observe_return(self, index):
        # CallJSNative can invoke JS getters, callbacks or another native
        # recursively. Accumulate edges once per invocation, even for large
        # numbers of callbacks from one instruction.
        if self.natives:
            self.natives[-1][1].append(index)
        else:
            self.called.append(index)

    def finish_calls(self):
        if self.last and self.called:
            self.last.deps += tuple(self.called)
        self.called.clear()


class Analysis:
    """Build dynamic IR. IDs are event indices in the original recording."""

    def __init__(self, trace, *, max_nodes=1_000_000):
        self.trace = trace
        self.nodes = {}
        self._frames = {}
        self._globals = {}
        self._bindings = {}
        self._properties = {}
        self._native_args = {}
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
        if kind == "arguments":
            # Only native arguments are consumed here. Direct JS calls
            # already have stack producer IDs, even for equal-valued args.
            native = self._native_args.get((sid, e["id"]))
            if native is not None:
                for value in e["values"]:
                    self._observe_object(sid, native, value)
            return
        if kind == "enter":
            caller = self._frames.get((sid, e["caller"]))
            args = ()
            receiver = 0
            direct = bool(e["direct"] and caller and caller.last and caller.last.op in _CALLS
                          and not caller.called and not caller.natives and not caller.last.opaque)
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
            frame.finish_calls()
            self._op(e, frame)
        elif kind == "result":
            frame.finish_calls()
            if e["error"]:
                frame.last.opaque = "exception"
            else:
                self._result(frame.last, e["values"])
                if frame.last.op in {"Arguments", "Rest"} and e["values"]:
                    self._capture_args(sid, frame, _identity(e["values"][0]))
                if frame.mutation:
                    table, key, remove = frame.mutation
                    if remove and e["values"] == [True]:
                        table.pop(key, None)
                    elif not remove:
                        table[key] = frame.last.index
            frame.mutation = None
        elif kind == "native":
            at = frame.last
            node = self._add(Instruction(e["index"], sid, e["frame"], frame.script,
                                         at.pc if at else -1, "Native", at.deps if at else (),
                                         e["name"], opaque="native boundary"))
            # Keep each observed write once, even for repeated references.
            writes = {}
            self._observe_object(sid, writes, e.get("this"))
            frame.natives.append((node, [], writes))
            if e["argc"]:
                self._native_args[sid, e["id"]] = writes
        elif kind == "native_end":
            node, callbacks, writes = frame.natives.pop()
            self._native_args.pop((sid, e["id"]), None)
            node.deps += tuple(writes) + tuple(callbacks)
            if e["ok"]:
                node.values = (e["value"],)
            else:
                node.opaque = "native exception"
            if frame.last:
                frame.observe_return(node.index)
        elif kind == "leave":
            del self._frames[sid, e["frame"]]
            if not e["ok"] or not frame.last:
                return
            frame.finish_calls()
            final = frame.last
            self._result(final, [e["value"]])
            self.returns.append(final.index)
            caller = self._frames.get((sid, frame.caller))
            if caller and caller.last:
                # The child GetArg nodes already point to the actuals used.
                # Keep boundary inputs for indirect calls, proxies and getters.
                if frame.direct and not caller.called and final.op in {"Return", "RetRval"}:
                    caller.last.deps = ()
                caller.observe_return(final.index)

    def _capture_args(self, sid, frame, identity):
        if not identity:
            return
        script = self.trace.scripts[sid, frame.script]
        rest = frame.last.op == "Rest"
        if rest and not script.formals:
            return
        offset = script.formals - 1 if rest else 0
        fields = self._properties[sid, identity] = {
            str(i): arg for i, arg in enumerate(frame.arguments[offset:]) if arg
        }
        if not rest and script.mapped_args:
            frame.mapped = fields

    def _observe_object(self, sid, writes, value):
        # Native code can read any property of an object passed to it.
        identity = _identity(value)
        if identity:
            table = self._properties.get((sid, identity))
            if table:
                for index in table.values():
                    writes[index] = None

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
                if op == "GetArg" and frame.mapped is not None and str(number) in frame.mapped:
                    producer = frame.mapped[str(number)]
                elif producer is None and number < len(frame.arguments):
                    producer = frame.arguments[number]
            if producer:
                inputs = (producer,)
            else:
                unknown = "frame input"
        elif op in {"Arguments", "Rest"}:
            if not self.trace.options["object_ids"]:
                inputs = frame.arguments
                unknown = "argument container"
            elif not frame.direct:
                unknown = "indirect arguments"
        elif op in _SPREAD:
            if len(e["inputs"]) > 2:
                writes = {}
                self._observe_object(sid, writes, e["inputs"][2])
                inputs += tuple(writes)
            unknown = "spread arguments"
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
            field = _property(e, number)
            producer = self._properties.get(field[0], {}).get(field[1]) if field else None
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
                if op == "SetArg" and frame.mapped is not None and str(number) in frame.mapped:
                    frame.mapped[str(number)] = node.index
        elif op in _GLOBAL_STORES and isinstance(atom, str):
            frame.mutation = self._globals, (sid, atom), False
        elif op in {"SetAliasedVar", "InitAliasedLexical"} and e["binding"]:
            frame.mutation = self._bindings, (sid, e["binding"]), False
        elif op in _PROPERTY_STORES or op in _PROPERTY_DELETES:
            field = _property(e, number)
            if field:
                identity, key = field
                frame.mutation = self._properties.setdefault(identity, {}), key, op in _PROPERTY_DELETES
                if op.startswith("Init") and inputs:
                    # InitProp and InitElem* leave the original receiver on
                    # the stack. The value flows through its named field only.
                    stack.append(inputs[0])
                    if op == "InitElemInc":
                        stack.append(node.index)
                    frame.last = node
                    return
        if op == "Swap":
            stack.extend(reversed(inputs))
        elif op in {"Dup", "Dup2"}:
            stack.extend(inputs * 2)
        else:
            stack.extend([node.index] * e["defs"])
        frame.last = node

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
