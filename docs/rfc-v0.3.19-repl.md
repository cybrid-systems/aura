# RFC: v0.3.19 REPL（交互、打印、类型、活代码与记录协议）

状态：设计基线（#6274），范围覆盖 #6275–#6286 与 #6287 验收。  
基线：v0.3.18 / `b90570ec3`（`src/repl/repl.ixx`、`src/main.cpp`、`src/linenoise/`）。  
原则：只使用 C++26 标准库；不引入三方库；热路径不加虚分发；REPL 语义与文件运行、
`--serve` 及已有 `std/test`/`mutate:*`/worldline 机制共享单一实现。

## 1. 入口与运行模式

| 入口 | stdin | 行为 |
|---|---|---|
| `aura`（无参数） | TTY | 交互 REPL；打印 banner 与 `> ` 提示符 |
| `aura repl [--preset P] [--grant C]` | TTY | 交互 REPL；额外预加载 `std/list|string|hash|math` 全量导出（`all:`） |
| `aura repl [options] FILE` | TTY | 先 `:load FILE`（输出 `loaded …: N define(s)`），再进入 REPL |
| `aura repl [options]` | pipe | 管道 REPL：每个输入短语一行记录；不打印 banner/提示符；`:指令` 同样有输出 |
| `aura repl [options] FILE` | pipe | 先加载 FILE，再按管道模式逐短语响应 |
| `aura FILE` / `aura -e EXPR` / `aura < file` | 任意 | 保持非 REPL 的整程序语义；本 RFC 不改变其结果与错误格式 |

TTY 编辑由 `src/linenoise/` 提供；`TERM=dumb` 会走非 raw 行读路径，因此 pty 回归
使用 `TERM=xterm` 驱动真实行编辑、补全、历史与 Ctrl-C。管道模式不走 linenoise，
不能用交互层的续行/补全/历史状态。

## 2. 与 OCaml toplevel / utop 的对应关系

| OCaml / utop | Aura v0.3.19 目标 | 说明 |
|---|---|---|
| `val x : t = v` / `- : t = v` | `name : Type = value` / `- : Type = value` | define 回显名字与签名；值 define 同时回显值 |
| `#use "f.ml"` | `:load FILE` / `#use "FILE"` | 逐顶层形式求值，记录 define 文本 |
| `#load "m.cmo"` | `:require "MODULE"` / `#require` | 模块加载；`:load` 仍是源码文件 |
| `#directory "dir"` | `:directory DIR` | 增加后续加载搜索目录；启动后持久于本会话 |
| `#time expr` | `:time EXPR` / `#time` | 打印结果与本次求值耗时 |
| `#trace` | `:trace` / `#trace` | 跟踪求值（Aura 可先覆盖已有原语/工具跟踪；不改变求值结果） |
| `#install_printer` | `:printer TYPE FN` / `:printer --remove TYPE` | 用 Aura 函数定制某类型的值打印；出错回退默认打印 |
| `#quit` | `:quit` / `#quit` / `(quit)` / Ctrl-D | 退出 |
| 多行续行 `.. ` | `.. ` 续行；续行内单独 `:指令` 可执行或明确放弃提示 | 管道模式同样组合跨行短语，一条短语一条记录 |
| 历史 ↑/↓、可编辑多行 | 多行短语历史可按行编辑，不折叠成不可编辑占位符 | 历史文件 `~/.config/aura/history` |
| Tab 候选 | 多个候选项列出（带类型或元数），Tab 循环；会话绑定优先 | 前缀完全等于会话绑定时不替换 |
| 启动初始化文件 | 可选 `~/.config/aura/repl.aura`（默认不存在无影响） | 会话保存/恢复（`:save FILE` + 启动恢复）由 W1 #6279 定义 |

Aura 独有命令与边界：

- **活代码 / 世界线**：`:load`、`:reload`、`:ws`、`:src`、`:focus`、`:worldline`、
  `:snapshot`、`:restore`、`:undo`、`:redo`、`:at`。世界线/快照只覆盖 REPL 跟踪的
  define；`:reload` 的 rebind 继续走 `mutate:rebind` 并保留 live 数据。
- **提案 / 校验 / AI**：`:propose`、`:gate`、`:fuel`、`:context`、`:ask`。模型输出
  先以候选 diff、类型和契约检查展示，用户 KEEP/丢弃后才提交；无网络授权时给出
  对应 `--grant` 参数提示与 `aura trust` 入口，不自动放宽权限。
- **记录协议**：管道输出是追加式字段协议；新字段只追加，不改变已有字段含义；错误
  识别不依赖某一类型字符串，Emacs `aura-lang` 依据 `status`/`message` 判错。

## 3. 交互与打印规范

### 3.1 结果打印（#6275、#6278）

- TTY、管道记录、文件运行与 `--serve` 对同一值打印一致：符号表与向量堆必须传入
  `format_value`；`(quote (a b))` → `(a b)`、`(vector 1 2 3)` → `#(1 2 3)`、
  `(make-vector 3 0)` → `#(0 0 0)`、`(values 1 2)` → `#(values 1 2)`、
  hash 显示元素数量而不是内部编号（如 `<hash[2]>`）。
- 长值按深度/长度/行数默认截断并标注剩余数量；`:print depth N`、
  `:print length N`、`:print lines N` 调整当前会话阈值。
- 一行多个顶层形式逐个回显，或在无法逐个回显时明确提示“只显示最后一个”，不能静默
  丢失结果。
- 字符字面量保持字符类型与字符打印（`#\a` 不再打印为 `- : Int = 97`）。
- 自定义 printer：`:printer TYPE FN`（`FN` 为 Aura 函数，接受值返回字符串）；
  printer 抛错/拒绝时回退默认打印并保留原值；`:printer --remove TYPE` 注销后恢复默认。

### 3.2 类型与签名回显（#6277）

- 顶层 `(define (f x) …)` 回显 `f : <推导或声明签名>`；值 define 回显
  `name : Type = value`；函数调用结果给出具体类型（`(sq 7)` → `- : Int = 49`），
  不再一律 `Any`。
- 注解优先：`(: sq (-> Int Int))` 与 `(define (dbl (x : Int)) : Int …)` 后 `:type`
  与 define 回显都使用注解签名。
- `:type` 对原语与 `std` 导出读取已有元数据/`.aura-type` 签名（如
  `:type string-join` 给出 `(List String) -> String` 形状），不只有元数 `name/*`；
  未定义名字给出明确未定义状态而不是伪 `Any`。
- 类型回显只读 checker，不执行表达式，不改变求值结果。

### 3.3 续行、补全、历史与 Ctrl-C（#6280）

- 括号/字符串未闭合时提示 `.. `；续行中单独一行的 `:指令` 立即作为指令执行，或给出
  明确的放弃提示（如 `Ctrl-C` 丢弃）；Ctrl-C 丢弃当前短语并回到主提示符，不退出
  REPL；Ctrl-D 保持 EOF 退出语义。
- 管道模式按短语边界跨行拼接输入，一条短语恰好一条记录；不完整短语在 EOF 时报
  解析错误。
- Tab 多候选列出候选（附类型或元数），再按 Tab 循环；前缀完全等于会话绑定时不替换；
  会话绑定优先于同前缀原语。
- 历史保存多行短语时可逐行召回与编辑；不显示不可编辑的折叠占位符。

### 3.4 指令体系与指令帮助（#6279）

`:help` 按「求值与加载 / 类型与文档 / 活代码与世界线 / AI」分组列出全部指令
（含已有 `:undo`、`:redo`、`:at`、`:context`）；未知指令输出 `unknown` 与最接近
指令提示，不打印整页帮助。`#` 别名仅在 `#` 后为已知指令时生效
（`#use`、`#load`、`#require`、`#directory`、`#time`、`#trace`、`#quit`）；`#t`、
`#\a`、`#| … |#` 保持读者语法。`:save FILE` 保存会话定义，启动时在初始化文件存在时
恢复；默认不存在任何初始化文件时行为不变。

### 3.5 活代码：`:reload`、`:ws`、`:src`（#6282）

- `:ws` 的 `(not live)` 仅标记真正不可调用/非 live 的定义；已加载且可调用的定义不
  误标；`:src NAME` 对 `:load`/`:reload` 进入的定义返回 live 源码，不再 `no-workspace`。
- `:reload` 比较 live 源码（工作区当前定义）与文件文本；`set-code` 等途径改动 live
  后，`:reload` 给出漂移提示或重新对齐，不能只报告 `changed [-] unchanged N` 而保留
  不一致 live。
- `:reload` 与 `:propose` 输出本次 rebind 的耗时（ms）和受影响依赖定义（改动半径），
  复用 mutation log / 依赖查询，不改变 rebind 语义与权限检查。

### 3.6 AI 指令回路（#6286）

- `:ask` 无焦点时提示可操作路径（先 `:focus NAME`），不输出裸 `no-focus`；
  `:ask` 无网络授权时在提示中列出需要的参数（如 `--grant network`）与 `aura trust` 入口。
- 候选先展示 diff、推导类型和契约检查结果，再由用户 KEEP/丢弃；模型输出不直接提交。
- 候选失败时把错误与类型信息写入下一轮 `:context` / `:ask` 上下文。
- 遵守 v0.3.18 对生成代码的授权限制；测试可用固定候选替换模型调用。

## 4. 管道记录协议（#6285）

当前单条记录字段：

```
(hash "status" "ok"
      "value" "<display 文本>"
      "type" "<类型>"
      "wrote" ("<本短语定义/重绑的名字>")
      "focus" "<当前焦点或 #f>")
```

错误记录：`(hash "status" "error" "message" "<可读错误>" ["line" N] ["column" N] "wrote" … "focus" …)`。

v0.3.19 要求：

- 每个输入短语（含跨行短语与 `:指令`）在管道模式恰好返回一条记录；不再输出 TTY
  形式的 `- : …` 行。
- 追加可选字段（只追加，不改已有字段含义）：`signature`（定义/表达式的推导或声明
  签名）、`duration-ms`（求值/rebind 耗时）、`diagnostics`（位置、severe/kind/message）、
  `verdict`（本次 `:propose` 的 `KEEP`/`ROLLBACK`/`REFUSED`）。
- `value` 与 `display` 一致（#6275）。
- Emacs `aura-lang` 只用 `status`/`message` 与追加字段识别错误与展示，不依赖
  `"type" "unknown"` 字符串。

## 5. 现状基线与子 Issue 证据（v0.3.18 / `b90570ec3`）

pty/管道回归清单：`python3 tests/python/repl_pty_checklist.py`（基线模式）与
`--strict`（W4 验收）。当前基线：**7 项 PASS / 22 项已知缺口 / 0 项意外失败**（23.6s）。

| Issue | 复现证据（当前输出） | 依赖与根因方向 |
|---|---|---|
| #6275 | `(quote (a b))` → `(<symbol[3]> <symbol[2]>)`；`(vector 1 2 3)` → `<vector[2]>`；管道 record `value` 同样内部编号 | `Repl::format_` 调 `format_value` 未传 vector heap / symbol table；hash 仅打印内部编号 |
| #6276 | REPL/管道 `(map sq (list 1 2 3))` → `(#<procedure> #<procedure> #<procedure>)` 且 stderr 三次 `uncalled function`；文件/`-e` 正确 `(1 4 9)` | 逐句求值路径把命名用户函数当结果返回；定位 `eval_and_print_`/`CompilerService` 逐句入口 |
| #6277 | define 回显空行；`(sq 7)` → `- : Any = 49`；`:type string-join` → `- : string-join/2`；注解 define `:type dbl` → `- : Any` | 缺少 top-level define 名字/签名回显；`:type` 原语只给元数，std 导出未读 `.aura-type` |
| #6278 | `#\a` → `- : Int = 97`；`(range 0 200)` 完整 837B；`(+ 1 2) (+ 3 4)` 只显示 `- : Int = 7`；无 `:printer` | 打印无截断/多形式提示；字符走整数路径；需新增 printer 命令并回退 |
| #6280 | `make-<Tab>` 直接替换为 `make-comparator` 不列候选；`sq<Tab>` 变成 `sqrt`；多行历史显示 `(define [... 2 pasted lines ...](+ x 1))`；续行中 `:type map` 仅追加到缓冲区；管道 `(+ 1\n2)` 两条 parse error | linenoise completion/history/续行状态与 REPL 指令处理未协调；管道按行 eval |
| #6279 | `:help` 缺 `:undo/:redo/:at/:context`；`:wat` 打印整页帮助；`#use` 报 `invalid character '#'`；无 `:time/:save/:directory` | `command_` 帮助串与分派表未单源；`#` 别名未接入；未知命令错误分支缺失 |
| #6282 | `:src price` → `no-workspace`；`set-code` 把 live `total` 改为 `* 2` 后 `(total 3)` → `60`，`:reload` 仍 `changed [-] unchanged 2`；`:reload` 无 ms/半径 | `:reload` 只比较文件文本缓存；`:ws` live 标记与实际节点来源不一致；缺少耗时/依赖查询输出 |
| #6285 | 管道 `:type map` 输出 `- : map/*` 非 record；管道多行短语拆成两条错误记录；value 受 #6275 影响 | 管道模式 `command_` 直接 TTY 打印；缺逐短语缓冲与追加字段 |
| #6286 | `:ask "define double"` 无焦点仅输出 `no-focus`；有焦点时无网络提示需完整参数；候选直接进入 `:propose` | 需焦点/网络预检、候选展示与 KEEP/丢弃确认、错误回填 `:context` |

已知通过项（回归底线）：TTY bare `aura`、`aura repl`、`aura repl FILE`、管道
`aura repl`/文件入口的基本求值与记录字段；TTY 续行 `.. `；Ctrl-C 丢弃未完短语并恢复；
`:propose` 的 KEEP/ROLLBACK（`:gate #f` 回滚）与 `:undo`。

## 6. 子 Issue 与执行顺序

1. W0 基线：本 RFC + pty/管道回归清单（#6274）
2. W0 修复一致性：#6275（打印）、#6276（map/逐句函数调用）
3. W1 体验：#6277（类型/签名）、#6278（截断/多形式/printer）、#6280（补全/多行/历史/续行指令）、#6279（指令体系）
4. W2 活代码：#6282（`:reload`/`:ws`/`:src`/耗时与半径）
5. W3 协议与 AI：#6285（管道记录协议 + Emacs/LSP 对齐）、#6286（`:ask`/`:context`）
6. W4 收尾：#6287（端到端验收、文档、全量门禁）

每个修复 issue 完成后：把对应清单项的 `known_gap` 标记评估为 PASS（移除标记），
更新本节证据表；最终在 `--strict` 下全绿，且 `aura-lang` Emacs 回归不退化。

## 7. 非目标

- 不引入 OCaml 兼容语法或第三方行编辑器/终端库。
- 不改变 `--serve` / `--serve-async` 的 JSON 协议与现有文件运行输出。
- 不新增 REPL 专用权限旁路；`:propose`、`:load`、`:ask` 继续受 preset/grant/audit 约束。
- 不把 REPL 快照/世界线扩展到非 REPL 跟踪的 require 模块节点。
