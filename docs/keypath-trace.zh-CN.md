# Linux 选择性关键链路 Trace

默认使用标准 `dist/js`，其中没有关键链路探针、记录线程或共享缓冲。新 Linux wheel 另带
`dist/js-keypath`。在创建 Python `Context` 或 `Engine` 前同时设置以下三个环境变量才会自动选择它。
显式传入的 `shell=` 或 `RUYIJS_SHELL` 优先。使用原生客户端时需自行选择 `dist/js-keypath` 并传入同样的环境变量。

```sh
out=$(mktemp -d)
export RUYIJS_KEYPATH_TRACE=1
export RUYIJS_KEYPATH_FILE="$out/trace-{pid}.jsonl"
export RUYIJS_KEYPATH_SCRIPTS='https://offline.invalid/target.js'
timeout -k 3s 20s python - <<'PY'
from ruyijs import Context

with Context(timeout=5) as ctx:
    ctx.configure_clock("logical", epoch_ms=1700000000000)
    ctx.eval("""eval('Promise.resolve().then(() => setTimeout(() => JSON.stringify(navigator.language), 1))')""",
             filename="https://offline.invalid/target.js")
    ctx.advance(10, max_tasks=20, max_wall_ms=1000)
PY
ls -l "$out"
unset RUYIJS_KEYPATH_TRACE RUYIJS_KEYPATH_FILE RUYIJS_KEYPATH_SCRIPTS
```

## 配置

以下参数均加前缀 `RUYIJS_KEYPATH_`。配置在进程启动时读取，共享 Engine 的所有会话共享文件、时钟和总预算。
无命中时不创建文件。输出目录须已存在，文件按 0600 独占新建，已有路径、错误配置或打开失败会停止记录。
建议每次运行使用新目录，`{pid}` 会替换为主进程号。

| 后缀 | 默认 | 含义 |
| --- | --- | --- |
| `TRACE` | 关 | 仅 `1` 启用 |
| `FILE` | 无 | 必填，JSONL 文件路径 |
| `SCRIPTS` | 无 | 必填，完整脚本 URL 或宿主提供的文件名模式 |
| `REQUESTS` | 全部关联请求 | 仅过滤发送事件，匹配发送前的完整 URL |
| `READS` | 全部已接入的属性 | 按 `接口.属性` 过滤，如 `Navigator.*,Document.title` |
| `START_MS` | 0 | 从记录器启动算起，按单调时钟延迟开启 |
| `DURATION_MS` | 0 | 开启时长，0 表示不限。结束点不包含在窗口内 |
| `SAMPLE_EVERY` | 1 | 在命中的根脚本里从第一个起每 N 个记录一条链 |
| `BOUNDARY_EVERY` | 1 | 每个 JS 会话从第一条起每 N 次记录一次读取、编码、序列化、时间或随机数边界。保留来源、异步和发送事件 |
| `NO_ION` | 关 | 仅 `1` 阻止已染色脚本进入 Ion 优化编译和试探性内联。保留 Baseline 和其他脚本的 JIT |
| `MAX_EVENTS` | 50000 | 1 到 10000000，包含截断标记 |
| `MAX_BYTES` | 8388608 | 64 到 1073741824，包含换行和截断标记 |

模式按逗号或换行分隔，区分大小写，匹配整个字符串。仅 `*` 为通配符，`?` 是查询分隔符。
每项最长 1024 字节，每组选项至多 32 项且合计至多 8192 字节。超过 8192 字节的 URL 不参与模式匹配。
时间参数是 32 位无符号毫秒数，两种采样间隔范围为 1 到 10000000。
只有窗口内执行的根脚本才会建立来源关联。

## 读取结果

文件按提交顺序排列。每个普通事件的 `span_id` 在文件内唯一，`trace_id` 为根脚本的编号，
`parent_span_id` 为直接父节点，根的父编号为 0。`us` 为相对启动时间，`pid` 区分主进程和 Worker。
从 `necko.send` 向上查父节点，可以找到 `schedule/http`、回调的 `resume` 与 `schedule`、
`derive/eval` 和 `script/root`。Promise 注册时捕获来源，在实际入队时写入 `schedule`。
显式 `queueMicrotask` 和运行时使用同一原生入口投递的微任务标为 `microtask`，
Promise 反应、thenable 任务和需要实际入队的 `await` 标为 `promise`。
SpiderMonkey 合并执行的连续 `await` 沿用当前回调的关联。
同一条链中有更新的解决方节点时，串行 `.then()` 会关联到该节点。
其他脚本解决 Promise 时保留注册方的来源，未染色的反应不会继承解决方的标记。
事件回调的父节点是监听器注册节点。更换 Window、DOM、Worker 和 MessagePort 的事件处理属性时，
同步更新注册来源，保留原有监听器顺序。同一条链上触发了事件时，`trigger_span_id` 还会指向
实际触发节点，例如超时回调或专用 Worker 的 `resume/worker.message`。没有此关联时为 0。
MutationObserver、IntersectionObserver 和 ResizeObserver 在构造时保存回调来源。
同一个投递任务依次调用多个观察者时，每个回调分别恢复注册来源，防止把同批次的无关回调染色。
若投递微任务属于同一条链，`trigger_span_id` 同时指向该微任务。合并投递时它不代表每一条 DOM 变更。
同一进程的 MessagePort 为每条待投递消息保留发送来源，队首切换时重新绑定调度来源。
当未染色脚本调度已染色的普通 JS 函数时，计时器、事件、queueMicrotask 和 Promise
可以从函数本身恢复来源，包括最多 8 层 `.bind()`。Promise 只采用实际执行的成功或失败回调，不访问用户属性。
对象监听器的 `handleEvent` 在事件投递时才解析。记录器复用本次解析的结果，不会额外调用 getter。
若来源仅能从此方法恢复，`schedule/event` 也要到投递时才会出现。
专用 Worker 双向 `postMessage` 的 `schedule/worker.message` 和 `resume/worker.message`
跨进程配对，忽略没有消息的内部轮询。Worker 私有帧剩余容量不足 8 字节时保持原帧，省略这条关联。
`request_id` 为每次准备写入 Necko helper 的发送编号，重试和重定向单独编号。
异步请求的 `resume/http` 通过 `request_id` 和 `trigger_span_id` 指向最后一次发送。
XHR 的 `load` 监听器从 `resume/event` 的 `trigger_span_id` 找到投递任务，再沿父节点回到 `resume/http`。
如果最后一次发送被 URL 过滤或没有发送，这两个字段均为 0。同步请求只有发送边界。
编号只在本次 JSONL 内唯一，不写入请求头，也不代表服务端已经接收。

日志只记名称和有限长度的来源或发送 URL。查询、片段、URL 用户信息以及 Blob 和 data URL 内容会被剔除。
路径和文件名仍可能含敏感信息。记录器不采集 JS 源文、属性值、随机值、请求头、请求体或响应体。
JSONL 文件按可打印 ASCII 输出，无法直接表示的字符和双引号、反斜杠替换为下划线。

## 实现范围

构建器在生成目录内对固定 Firefox 版本的部分统一编译单元插入探针，保持子模块、缓存的
`libjs_static.a` 和普通运行时独立。锚点不匹配会让构建失败。已有 WebIDL 监视端口提供属性读取，
SpiderMonkey 原生函数提供 JSON、Date 和 Math.random 边界。对目标脚本避免内联绕过时间和随机数探针。
URI 编解码来自 SpiderMonkey，TextEncoder、TextDecoder、Base64、structuredClone 和 Web Crypto 随机数使用现有原生绑定。

来源按 ScriptSource ID 保留，可识别经典脚本、模块、宿主的 `<document-start>`、eval、Function、Blob URL 和 Worker 启动脚本。
由未命中脚本中的共享函数代为执行已染色的直接 eval 时，此次编译绕开 eval 缓存，
避免局部 JIT 设置影响下一次无关调用。Blob URL 查找忽略片段，撤销使用注册时的完整 URL。
已选函数被其他脚本再次调用时，最多回溯当前回调内的 32 个非内建脚本帧。注册时未染色的监听器不会继承事件分发者的调用栈。
Promise 反应、queueMicrotask、计时器、动画帧、消息任务、事件监听器、Worker 启动与 HTTP 任务携带两个整数。
它不逐条记录 JS 指令，不覆盖所有 WebIDL 绑定、Wasm 内部、SharedWorker 端口、BroadcastChannel 的逐条发送关系或 TLS 帧。
没有在窗口内注册的回调可能仅由当前脚本来源恢复。会话最多保留 65536 个脚本来源和 4096 个 Blob URL。

主进程和 Worker 共享 4096 槽环形缓冲。生产者不写盘，使用共享 futex 唤醒空闲写线程。
写线程按 16 KiB 批量提交，队列空闲时也会提交剩余行。
生产者为截断预留最后一个事件名额，写线程为截断预留 48 字节。
预算耗尽或队列无法继续发布时，最后一行形如 `{"kind":"truncated","reason":"events"}`，
原因还可以是 `bytes` 或 `queue`。关闭最多等待写线程 200 毫秒。写线程单独屏蔽
`SIGXFSZ`，达到系统文件大小限制时停止写入。磁盘故障、强杀或超时退出可能丢失尾部或留下不完整的最后一行。

在 Linux 虚拟环境安装本分支的 wheel 后，可运行以下检查。回环测试只使用 127.0.0.1。

```sh
timeout -k 5s 120s python ci/keypath_sink_check.py
timeout -k 5s 120s python ci/keypath_check.py
timeout -k 5s 90s python ci/keypath_loopback.py
```

要与另一份安装做相同来源的对照，可指定独立虚拟环境的 Python。脚本在同一个端口依次测试
旧包、新包默认关闭、仅按脚本过滤、叠加请求过滤。对比页面状态、退出码、请求行和请求头，
并在新目录保留 `summary.json`、`on.jsonl` 和 `filtered.jsonl`。原始请求头只在内存中比较。

```sh
timeout -k 5s 120s python ci/keypath_loopback.py \
  --baseline-python "$CONTROL_VENV/bin/python" --output "$(mktemp -d)/evidence"
```
