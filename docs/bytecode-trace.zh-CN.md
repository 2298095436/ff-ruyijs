# 选择性微观字节码 Trace

本分支的 Linux x86_64 wheel 包含三个独立的可执行文件。默认 `js` 没有录制探针。
原有的[关键链路 Trace](keypath-trace.zh-CN.md) 继续由 `js-keypath` 写 JSONL。
`js-bytecode` 记录 SpiderMonkey 160 执行的指令和调用边界，输出独立的 `.rbc` 二进制文件。
它也可以同时运行原 JSONL 探针，两条通道各用自己的匹配规则、共享内存、预算和文件。

## 跑通一次录制

请在装有本分支 wheel 的环境中运行。创建 `Context` 或 `Engine` 前设置环境变量。
显式传入的 `shell=` 优先于 `RUYIJS_SHELL`，两者都会覆盖自动选择。
输出目录应当私有。默认包含源码及值摘要，只录制有权调试的数据。

```bash
OUT=$(mktemp -d)
export OUT
env -u RUYIJS_SHELL RUYIJS_BYTECODE_TRACE=1 RUYIJS_BYTECODE_SCRIPTS='demo.js' \
    RUYIJS_BYTECODE_FILE="$OUT/demo.rbc" RUYIJS_BYTECODE_SEED=42 \
    RUYIJS_BYTECODE_STATS=1 python - <<'PY'
from ruyijs import Context

with Context() as ctx:
    ctx.configure_clock("logical", epoch_ms=1700000000000)
    ctx.eval("Math.random()", filename="other.js")
    result = ctx.eval("""
        function calc(a,b) {
          let x = 0;
          for (let i=0; i<12; i++) {
            switch (i%4) {
              case 0: x+=a; break;
              case 1: x+=3; break;
              case 2: x*=5; break;
              case 3: x-=1; break;
            }
          }
          return x+4;
        }
        calc(2,2)
    """, filename="demo.js")
    assert result == 748
PY
python -m ruyijs.bytecode summary "$OUT/demo.rbc"
python -m ruyijs.bytecode events "$OUT/demo.rbc" --op Add --limit 3
python -m ruyijs.bytecode hotspots "$OUT/demo.rbc"
python -m ruyijs.bytecode slice "$OUT/demo.rbc" --fold
python -m ruyijs.bytecode vault "$OUT/demo.rbc" "$OUT/vault"
```

等待进程退出后再读文件。共享 Engine 要关闭整个 Engine。每次分析新建一个 `Trace`。
迭代到文件末尾或调用 `trace.summary()` 后再读取源码、任务和脚本表。下面从最后一次成功返回向前追踪。

```python
import os
from pathlib import Path
from ruyijs.bytecode import Analysis, Trace, dispatchers

path = Path(os.environ["OUT"]) / "demo.rbc"
site = dispatchers(Trace(path))[0]
assert (site["op"], site["hits"], len(site["targets"])) == ("TableSwitch", 12, 4)
graph = Analysis(Trace(path))
args = [n.index for n in graph.nodes.values() if n.op == "Int8"][:2]
assert graph.taint(sources=args)["reached"] == args[:1]
for row in graph.slice(stop_at=args, fold=True):
    print(row)
```

命令行 `taint` 和 `slice` 接受 `--sink N` 及可重复的 `--input N`，均引用
`events` 返回的文件内事件序号 `index`。省略 sink 时取最后成功返回的操作。
并发录制建议显式选择 sink。可以用 `events --kind native`、`events --stream 1`
或 `events --op Return` 查找。事件过滤保留原始序号。

## 大文件与窗口

离线核心使用 C++20，直接引用录制器的 [format.h](../native/bytecode/format.h)。
Linux wheel 带有独立的 `_ruyibc.so`，离线命令无需启动 JS 进程。在源码树下可用
`PYTHONPATH=python python3 -B -m ruyijs.bytecode --help` 查看命令。第一次读文件会调用
`CXX`、`clang++` 或 `c++`，将库按源码内容缓存在 `${XDG_CACHE_HOME:-$HOME/.cache}/ruyijs-bytecode/`。
也可设置 `RUYIJS_BYTECODE_LIBRARY` 指向同版本的本地编译产物。

对同一录制反复查询时先建一次索引。接上面的 `demo.rbc`，从一次 `calc` 调用导出独立窗口。

```bash
RBC="$OUT/demo.rbc"
python -m ruyijs.bytecode index "$RBC"
python -m ruyijs.bytecode windows "$RBC" --function calc
python -m ruyijs.bytecode hotspots "$RBC" --index "$OUT/demo.rbi" --limit 5
python -m ruyijs.bytecode extract "$RBC" --function calc --occurrence 1 -o "$OUT/calc.rbw"
python -m ruyijs.bytecode summary "$OUT/calc.rbw"
python -m ruyijs.bytecode events "$OUT/calc.rbw" --op Return --limit 3
python -m ruyijs.bytecode taint "$OUT/calc.rbw"
python -m ruyijs.bytecode slice "$OUT/calc.rbw" --fold
```

下面是单流大文件的用法。将 `RBC` 设为实际路径。索引可以另存到私有目录，后续
命令通过 `--index` 使用。查询会直接在原文件的选定范围上执行，导出步骤可选。

```bash
WORK=$(mktemp -d)
IDX="$WORK/trace.rbi"
python -m ruyijs.bytecode index "$RBC" -o "$IDX"
python -m ruyijs.bytecode windows "$RBC" --index "$IDX" --tasks --limit 10
python -m ruyijs.bytecode windows "$RBC" --index "$IDX" --min-ops 400000 --max-ops 500000
python -m ruyijs.bytecode hotspots "$RBC" --index "$IDX" --start-op 1 --count 500000
python -m ruyijs.bytecode extract "$RBC" --index "$IDX" --start-op 1 --count 500000 -o "$WORK/part.rbw"
python -m ruyijs.bytecode taint "$WORK/part.rbw"
python -m ruyijs.bytecode slice "$WORK/part.rbw" --fold > "$WORK/part.jsonl"
```

| 参数 | 选择范围 |
| --- | --- |
| `--stream S --frame F` | 一次调用，从 Enter 到 Leave，含子调用。帧和脚本编号只在流内唯一 |
| `--task T` | Task 入口调用。可传 resume 编号或对应的 schedule 编号。使用 `windows --tasks` 查看有执行记录的入口 |
| `--function NAME` 或 `--script ID` | 按完整可见函数名或脚本编号查调用。可与 `--task` 合用查任务内的嵌套函数。函数名摘要被截断时用脚本或帧编号 |
| `--occurrence N` | 按 Enter 顺序从 1 计数，默认要求调用唯一。`windows` 本身按含子调用的 JSOp 总数降序列出，默认 20 项 |
| `--first A --last B` | 原文件全局事件编号的闭区间，可省略一端。只取选定流的事件，保留交错流造成的编号空隙 |
| `--start-op A --count N` | 流内第 A 条 JSOp 起的 N 条指令，从 1 计数，包含下一条 JSOp 之前的结果、返回和其他事件。越界报错 |

多流的事件或指令范围要加 `--stream S`。调用、事件范围和指令范围三种方式互斥。
`summary`、`events`、`hotspots`、`taint` 和 `slice` 均支持上述窗口参数。
原有 `events --stream S` 仍可直接过滤原文件。单独执行 `summary` 和 `hotspots` 会做全量扫描，
加 `--index` 可读取建索引时计算的全局结果。`events --limit` 限制输出行数，仍会校验所选范围。
窗口查询未提供 `--index` 时优先使用同名 `.rbi`，缺失时在私有临时目录建一次索引并于退出时清理。

**窗口边界会影响依赖。** `--sink` 和 `--input` 始终使用原事件编号，必须落在窗口内的 op 或 native 上。
省略 sink 时取窗口中最后一次成功返回的指令。没有成功返回时，窗口取最后一个图节点。
可按切片行的 `unknown` 决定下一步。单看文件是不是窗口，无法判断输入是否被截掉。

| 标记 | 含义和处理 |
| --- | --- |
| `window input` | 需要窗口起点前的栈操作数、已在执行的帧槽或被截断的调用实参。向前包含调用位置及其实参求值后复查 |
| `window result unavailable` | 选区结束时操作尚无结果。向后包含结果或异常事件 |
| `unmodeled_frame_input` | 当前帧没有可连接的生产者，例如无调用者的入口、缺省形参或没有观察到赋值的返回槽。仅扩大窗口不能保证补全 |
| `native_gap` | 经过原生边界，缺少明确的回调参数、内存写入或完整的对象状态等证据。先看该节点的输入和摘要 |
| `native boundary` | 未专门建模的原生调用。保留实参、观察到的字段以及 JS 回调返回等可能依赖 |

堆读取、环境和动态名称仍有各自的标记。一行可以同时有输入边和 `unknown`。
索引查询会在起点前的有限范围核对转发位置。JS 帧与原生调用都能记录被截断的实参位置。已建模的原生函数只按实际消费的槽位报告缺口，例如 `btoa` 忽略第二个参数。若旧窗口没有保存槽位证据，或回看范围未包含生产者，分析会保留缺口，不能据此推断一定能通过扩窗恢复。

```python
from ruyijs.bytecode import Analysis, Index

idx = Index(path)  # 复用上面建好的 demo.rbi，首次建立可调用 idx.build()
call = idx.windows(function="calc", limit=1)[0]
graph = Analysis(idx.trace(stream=call["stream"], frame=call["frame"]))
print(len(graph.nodes), graph.taint()["sink"])
for row in graph.slice(fold=True):
    print(row)
```

图保留在 C++。Python 的 `graph.nodes` 是只读映射，按需转换节点。
大窗口使用 `slice()` 迭代或将 CLI 输出重定向到文件。`list(Trace(...))` 仍会在 Python 中保留每一行。
事件迭代器按需从 C++ 拉取整批记录。持有迭代器并提前停止时，可用 `it.close()` 立即释放文件和索引。
提前关闭的 `Trace` 状态为 `cancelled`，无法读取完整元数据。需要全量校验时请重新调用 `Trace(path).summary()`。

### 索引和导出格式

- [RUYIDX v2](../native/bytecode/offline/index.h) 按流每 64 个块记录一次帧、原生调用栈和未结束的参数状态。索引还含块偏移、全局事件与流内指令计数、调用表、脚本定义、汇总和分支计数。调用表顺序写入文件，查询时分批读取。原文件的设备、inode 或时间变化时，核对长度、头部、块目录、文件尾和建索引时保存的正文校验值。可直接查询复制后的文件对，无需改写归档。副本每次打开会多顺序读一次录制。频繁查询时也可另建本地索引。
- 仍可读旧版 `.rbi`。v1 没有录制正文校验值，移动时请保留 `.rbc` 的 mtime。读取副本时将检查时间、大小、头尾和每个块头，无法识别保留全部这些信息的等长正文替换。文件来源不确定时重新建索引。上述校验只检查意外变化。
- [RUYIWN](../native/bytecode/offline/window.h) 保存窗口入口状态、带原始编号的单流记录块、引用的脚本及祖先元数据。窗口可独立搬移和分析。导出器按需要选用格式，读取器支持 v1 至 v5。`summary` 的 `window: true` 表示仅校验了这段窗口。`blocks` 是当前文件或选定范围的块数，重新分块后可能不同。
- 从 v2 起，窗口始于已进入的帧时会附带可见的实参数量、直接调用标志及已赋值槽位。v3 记录已证实在窗口前求值的转发实参或接收者位置。v4 还能记录窗内的生产者编号，例如窗口前已创建数组、窗口内才写入元素的情形。
- v5 按连续实参保存类型化数组的视图、字节偏移、元素宽度和写入区间。若一个 `Uint16Array` 实参所需的两个字节分别在窗口前后写入，读取时会保留窗内写入的依赖边，同时标注 `window input`。窗外写入只记录截断标志，窗口不会为此带入窗外的值或写入编号。
- 两种文件均带损坏检查，使用 0600 权限独占发布。不写入源码正文，仍可能含 URL、脚本字节码、名称或值摘要，需按原录制的敏感级别保管。完整 `vault` 和 `lineage` 请使用原始 `.rbc`。
- 在 Linux 上用 `python ci/bytecode_benchmark.py "$RBC" --start-op 1 --count 500000 --repeat 3` 测量各 CLI 的时间、最大 RSS 和文件系统读入量。可改用 `--task` 或 `--frame`。脚本会校验直接分析与导出后分析结果一致，自动清理临时产物。首次编译耗时另计。
- 加 `--cold-copy` 会在临时目录创建一份录制副本，在每次全量扫描前仅对副本调用 `POSIX_FADV_DONTNEED`。复制耗时另计，临时空间需能容纳副本、索引和窗口。结合 `input_blocks_512` 判断实际读入量。内核可能忽略建议，宿主机和磁盘仍可能缓存数据。Linux 大文件扫描会在后台提前请求至多约 32 MiB 的文件页，解码仍按文件顺序执行。

## 录制开关

下表中的变量均加前缀 `RUYIJS_BYTECODE_`。布尔开关使用 `0` 或 `1`。

| 变量 | 默认值 | 行为 |
| --- | --- | --- |
| `TRACE` | 0 | 必须为 1，且 FILE、SCRIPTS 均非空，才自动选择字节码 shell |
| `FILE` | 无 | 新文件路径，支持 `{pid}`。首次发布块时独占创建，权限 0600。不同进程使用不同路径 |
| `SCRIPTS` | 无 | 匹配完整 URL 或 filename。仅 `*` 是通配符。逗号或换行分隔，最多 32 个模式，每个 1024 字节，总共 8192 字节 |
| `INTERPRET` | 1 | 强制命中代码经 C++ 解释器。0 用于 JIT 对照实验，进入 JIT 后不再有逐指令记录，切片和污点分析会拒绝此模式 |
| `CHAIN` | 1 | 进入外部 JS 函数时临时继承染色。0 只跟踪已选中来源及其派生脚本，独立选中的回调仍可重新进入 |
| `NATIVE` | 1 | 记录实际通过 `CallJSNative` 的调用、接收者或 newTarget、所有实参与结果 |
| `VAULT` | 1 | 留存源文本和 Blob 原始字节。0 仍含 URL、指令字节、属性名和值摘要，不能用于脱敏 |
| `OBJECT_IDS` | 0 | 加入 SpiderMonkey 稳定对象编号及闭包环境编号与槽位。首次分配编号有额外开销 |
| `SEED` | 无 | 十进制无符号 64 位整数，允许 0。要求 INTERPRET=1 |
| `MAX_BYTES` | 268435456 | 进程树共用的文件上限，包含头尾，范围 48 字节到 1 TiB |
| `STATS` | 0 | 会话正常关闭时汇总 C++ 到 JIT 的入口计数和 OSR 次数。看不到 JIT 代码内部的全部调用 |

配置无效时关闭该录制通道。没有命中时不建文件。已有文件或符号链接不会被覆盖。
双通道分别提供 `RUYIJS_KEYPATH_*` 和上述变量，使用两个不同的输出文件。
Python 启动器会在启动前拒绝解析到同一路径的双通道配置。
控制进程的环境变量对同一进程下所有会话生效。

每个会话使用独立的非加密 XorShift128+ 序列，初值为种子与固定非零的第二个状态字。
Worker 独立从相同种子开始。只有染色期间的 `Math.random()` 消耗序列。写满后仍保持种子生效。
`Context.configure_random(state0, state1)` 仍设置初始页面自己的随机状态。两者同时设置时，
染色代码使用 `SEED`，其余代码继续消耗所在 realm 的原始序列。省略 `SEED` 时保留原有行为。
`configure_clock("logical", epoch_ms=...)` 和 `advance` 继续驱动原有时钟。
WebCrypto、Blob URL、网络响应、跨线程顺序和调度时机不受此种子控制。重放需固定输入和任务顺序。

## 引擎与血缘

构建时按 [Firefox 160 固定版本](../firefox) 的编译单元和参数生成私有副本，锚点不唯一时构建失败。
[插桩生成器](../tools/bytecode_probes.py) 在 `MaybeEnterJit` 检查来源和动态调用链，
在 `LoopHead` 阻止选中帧通过 OSR 升级，拦截预编译提示、Baseline 资格、Ion 编译和试探内联。
命中时进入 `js::Interpret`，在真正的 opcode 分发前记录一次，关闭比较与条件跳转的融合。
共享函数只在该调用链中借用染色，既有的 JIT 代码仍供其他调用者使用。
`JS::Value` 保持原布局。录制器不执行 JS，不读取用户属性，不为了预览而展开 rope。

每个进程内会话有独立的脚本表和帧栈。相同 URL 的不同编译使用各自的 ScriptSource。
来源包括普通脚本、模块、注入脚本、字符串定时器、直接和间接 eval、eval 的 JSON 快速路径、
动态 Function 家族、Blob、Worker 启动及 importScripts。编译器拒绝的动态代码和
Worker 脚本标为 `failed`。Blob 创建时保存原始字节，object URL 继承创建者，
撤销 URL 不删除已有证据。跨 Worker 的来源与异步任务使用共享编号。
用 `lineage FILE ID` 从 source 或 task 沿 parent 回到根来源。
进入帧事件同时记录实际调用者 `caller` 与当前来源或任务 `parent`。
共享脚本只存一次，来源条目的 `parent` 是首次观察到的父节点。离线解码器从当时的帧栈
为派生源码和任务建立调用索引。沿派生记录查询 `lineage` 时，共享函数的 `parent` 指向
当次调用的上游，`registered_parent` 保留首次登记关系。同一来源内的递归在血缘链中合并。

`vault` 仅在校验完成后创建新目录。清单 `manifest.json` 含来源、异步任务、脚本范围、
属性名及字节码文件映射。`sites` 按来源或任务编号给出派生位置的 stream、frame 和 PC。
`callers` 按 stream 和 frame 标识调用帧，`call_pc` 是调用者内的指令偏移。
原始文本以 UTF-8、UTF-16LE 或 Latin-1 保存，Blob 使用 bytes。
Python 中 `source.text` 解码源码，`source.data` 保留原字节。引擎缺少源文本时标为 missing。
Vault 记录实际观察到的来源与调度关系，无法推断任意字符串或 Blob 字节经过的全部变换。

## 二进制格式 RUYIBC v1

[字段定义](../native/bytecode/format.h) 和 [解码器](../native/bytecode/offline/decode.h)
都按小端序实现。所有长度均以字节计，无 C++ 结构体间隙。

| 结构 | Python struct 格式 | 内容 |
| --- | --- | --- |
| 文件头 | `<8sHHIQQ` | `RUYIBC\r\n`、版本 1、引擎 160、选项位图、种子、最大字节数 |
| 数据块头 | `<IIII` | 正文长度 1 到 16384、流编号、进程编号、从 0 开始的流内块序号 |
| 记录头 | `<HBB` | 含头总长、Kind、标志位。单条记录不跨块 |
| 文件尾 | `<IIII` | 0、0、Stop 原因、已写块总数 |

每个流首次遇到 opcode 时记录编号、指令长度、栈消耗与产出、格式和名称。脚本字节码只存一次，
函数的 Script 记录通过标志位 2 和 4 表示 arguments 映射及形参数量字段，名称后跟 uint16 形参数量。
动态指令按脚本内 PC 关联立即数及属性名。Op 保存执行前深度和栈操作数，Result 取自同帧
下次分发前的实际结果。零产出指令通常省去 Result，异常单独标记。返回、挂起和恢复看
Leave 和 Enter。CallJSNative 的进入与退出用同一调用编号，失败只记失败状态。
参数和超过 128 个操作数的尾部按块续写，后者使用 `arguments.id=0`，偏移从续写段起算。
整数、双精度、布尔、null、undefined 各有值标签。线性字符串保留长度和最多 24 个 UTF-16 码元，
rope 只记长度。对象保留类名和可选编号，Symbol、BigInt 记录类型，内部 magic 记录原因。

每会话用 16 KiB 暂存块。主进程及 Worker 共享一个含 512 个槽位的 memfd 环形缓冲区，
主进程的单个后台线程负责建文件和顺序写入。Worker 使用 fd 4，JSONL 独占 fd 3。
不同流以发布块顺序交错，块序号只保证流内顺序。队列满时单次最多等待约 250 ms，
关闭时主进程最多等待写线程 5 秒。预算不足、队列溢出、生产者丢失、内存或写入错误会停止发布。
可用 `summary FILE --allow-partial` 查看可读前缀。缺文件尾、未闭合帧、块序断裂和非零 Stop
不能当作完整录制。进程被强杀时尚未发布的局部数据可能丢失。

## 离线分析范围

- `summary` 和 `events` 顺序解码。CLI 计数和建索引时只校验源码块的长度与顺序。脚本、任务、热点和检查点表会随录制增大。
- `hotspots` 按动态分支后继计数，至少两个不同目标，默认至少命中 3 次。以观测次数乘后继信息熵排序。高分是分发器候选，普通条件分支也可能上榜。
- `taint` 和 `slice` 依据动态栈、帧槽、实参和返回值回溯显式依赖。打开 `NATIVE` 可按 `Function.prototype.call` 的位置转发接收者和后续实参。没有对象编号时，`apply` 支持栈上直接构造的数组字面量及本帧未改写的 `arguments`。再打开 `OBJECT_IDS` 可按容器的数字键展开已观察到的数组、`arguments` 和普通类数组对象。若能核对自有属性的 getter、接收者和返回顺序，会按展开顺序保存已读取的槽位。对 TypedArray 保存调用时的字节区间，一个形参可关联多个写入。严格模式下形参与 `arguments` 分开记录。重复值不会用作搜索生产者的依据。
- 对属性记录完整的普通对象、数组和 `arguments`，`Object.keys` 和 `Object.values` 按整数索引升序、其余字符串键插入顺序生成可枚举项。数组空槽计入长度，枚举时跳过。显式写入的 `undefined` 保留位置。键名追踪首次定义时的动态键，值追踪当前写入。删除后重新插入会更新位置。存在访问器、截断键或缺失槽位时，枚举保留原生边界。
- 数组长度读取与观测值一致时带 `Array.length` 摘要。长度单独追踪显式长度赋值、扩展数组的索引和 `splice` 的范围参数。固定个数的 `push`、`pop`、`shift`、`unshift` 更新长度，不引入这些操作所处理的元素值。`push` 和 `unshift` 的返回值依赖原长度，后续读取每个新增元素时直接追到对应实参。数组拼接、构造类型化数组及序列化嵌套数组时也会保留长度来源。
- 已识别的原生操作带 `summary`。例如 `String.fromCharCode` 依赖实际字符码，`Array.pop` 消耗末项，`Array.join` 读取数字项和分隔符，`JSON.stringify` 追踪可见的嵌套字段。数组的 push、shift、unshift、长度缩减和字段删除会更新记录。动态名称、代理、访问器、未观察到的堆修改等仍有限制。
- 有对象编号时，`memory` 描述对象、可见的底层 buffer 编号、从存储头开始的字节 offset 和已知的 bytes。范围左闭右开。视图和 subarray 共享存储，复制构造和 slice 创建独立存储。跨元素宽度的写入只覆盖重叠字节。批量复制节点保存复制当时的源区间。按元素读取时，切片只保留所读区间对应的写入，类型转换按源元素处理。直接查看复制节点时可见完整输入。DataView、TypedArray.set、fill、copyWithin 和 TextEncoder.encode 等会留下写入标记。未能判定准确范围的操作可带 `possible_write`。
- 当字符串摘要被截断时，`TextEncoder.encode` 的输出字节数可能未知。省略终点的 `subarray`、`slice` 及复制构造仍可追踪读到的元素。长度未知时省略 `memory.bytes`，复制节点保留 `native_gap`。若读取类型化数组的数字索引得到 `undefined`，`TypedArray.outOfBounds` 只保留接收者和索引，排除推测的字节写入。
- 观察到 SubtleCrypto 返回的 Promise、同一对象的 then 注册、对应的 promise 任务恢复及唯一 ArrayBuffer 实参时，来源节点带 `async_result`，原始返回仍是 Promise。保留 `native_gap`，录制不包含原生函数内部的指令或逐字节写入。分析也不推断未执行路径、隐式控制依赖或任意跨线程复制。
- `slice --fold` 折叠可验证的基本值运算，检查实测结果及有符号零。同一位置用 `s += ch` 或 `s = s.concat(ch)` 连续追加至少 3 个可核对的 `String.fromCharCode` 单字符时，可输出 `CharCodeConcat`。对单参数 `concat` 还会核对自托管函数的接收者、实参和返回路径。`id` 和 `first` 分别指向末次和首次追加的 Add 或 Call 事件，`count` 给出字符数，输入保留初始字符串和相关写入。连续视图读取带 `memory.kind=read_range`，普通数组和连续常量字符码分别带 `start_index` 和 `start_code`。显式输入保持 Input。省略 `--fold` 可逐条查看，`taint` 始终在原图上运行。
- IR 保留原事件编号，父调用可能引用后出现的子返回。Python 的 `graph.nodes[i].summary`、`graph.nodes[i].memory` 和 `graph.nodes[i].opaque` 可单独查看。分析默认限制为 100 万个节点，可用 `--max-nodes` 调整。

## 隔离构建

有已配置的 Firefox 160 Linux donor 时，单独构建并在源码树外测试。

```bash
BUILD=$(mktemp -d)
python3 -B tools/build_linux.py --bytecode-only --donor-obj "$RUYIJS_DONOR_OBJ" --build-dir "$BUILD"
RUYIJS_SHELL="$BUILD/dist/js-bytecode" PYTHONPATH=python python3 -B ci/bytecode_check.py
python3 -B ci/bytecode_sink_check.py
```

单独构建只输出到指定构建目录。完整 Linux Actions 工作流另行构建普通和 JSONL 版本，
检查三个目标的链接对象，显式设置 `RUYIJS_BUNDLE_BYTECODE` 将第三个文件打入 wheel，
并在新建的虚拟环境中验证自动选壳和两套回归。离线库单独构建，Python 通过标准库 `ctypes` 调用。
