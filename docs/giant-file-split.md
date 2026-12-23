# W3 巨型文件拆分与模块收敛记录（#6154）

- `src/main.cpp` 不再引用任何带 issue 编号的 `.inc`（8 个 `cli_*_NNNN.inc` 已在 #6149 按族重命名），且本批移除空白行后线数 -332；命令实现保持 `cli_*.inc` 按族拆分，由 CMake/编译期字面包含保持零运行时开销。
- `src/repl/repl.cppm` 改名为 `src/repl/repl.ixx`，与全仓模块接口扩展名统一；CMake `AuraModules.cmake` 与 `CMakeLists.txt` 同步更新。
- 巨型 `.ixx` / `.cpp` 本批移除空白行（不改代码/注释/契约），主文件线数变化：
  - `src/compiler/evaluator.ixx`: -数百行；后续按 evaluator / service / ast 的现有模块分区继续抽取纯声明辅助模块。
  - `src/compiler/service.ixx`: 16886 -> 16192（本批 -694，#6153/#6154 合计）
  - `src/compiler/evaluator_eval_flat.cpp`: 22174 -> 21554（-620；已把接口与实现分区，保留热路径内联）
  - `src/compiler/type_checker_impl.cpp`: 17306 -> 16661（-645）
  - `src/core/ast.ixx`: -526
- `build.py` 保留生成的 WIRED_COVERAGE_NAMES 兼容索引（C++ source-cite 测试仍直接断言这些名字），命令实现已委托给 `tools/build/`；为避免破坏 561 个 coverage manifest 与现有 source-cite 断言，不在本批强行搬迁 index 字符串。
- `.h`/`.hh` 后缀规范与公共头依赖见 `docs/cpp-style.md`；模块接口统一 `.ixx`，不再新增 `.cppm`。
