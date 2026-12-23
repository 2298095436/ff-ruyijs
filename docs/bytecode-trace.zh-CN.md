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

等待进程退出后再读文件。共享 Engine 要关闭整个 Engine。每次分析新建一个 `Trace`，
迭代到文件末尾时才完成连贯性检查。下面从最后一次成功返回向前追踪。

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

[字段定义](../native/bytecode/format.h) 和 [解码器](../python/ruyijs/bytecode/reader.py)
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

- `summary` 和 `events` 顺序解码。源码、脚本和任务表会随着录制增大而占用内存。
- `hotspots` 按动态分支后继计数，至少两个不同目标，默认至少命中 3 次。以观测次数乘后继信息熵排序。高分是分发器候选，普通条件分支也可能上榜。
- `taint` 和 `slice` 依据动态栈、帧槽、直接调用的实参和返回值回溯显式数据依赖。打开 `OBJECT_IDS` 可按对象编号和字段查找最近的写入，并关联闭包、`arguments` 和剩余参数。严格模式下形参与 `arguments` 分开记录。
- 原生调用保留观察到的 JS 回调返回值及实参对象的一层可见字段写入作为可能依赖。动态名字解析、代理、展开调用、原生调用、未观察到的堆修改等保留 `unknown`。不推断未执行路径、隐式控制依赖或任意跨线程数据复制。
- `slice --fold` 只折叠可验证的基本值运算，检查实测结果及有符号零。显式输入保持 Input。IR 保留原事件编号，父调用可能引用后出现的子返回。分析默认限制为 100 万个节点，可用 `--max-nodes` 调整。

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
并在新建的虚拟环境中验证自动选壳和两套回归。离线分析器只依赖 Python 标准库。
