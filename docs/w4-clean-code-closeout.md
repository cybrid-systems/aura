# W4 Clean Code 规范收口记录（#6156）

- 模块接口统一 `.ixx`：`src/repl/repl.cppm` 已在 #6154 改名为 `src/repl/repl.ixx`，CMake 同步；全仓无 `.cppm`，规范明确不再新增 `.cppm`。
- 头文件后缀规范写入 `docs/cpp-style.md`：模块接口 `.ixx`；内部 C++ 头文件 `.hh`；仅 C ABI/外部公开头保留 `.h`（历史存量按批迁移，新增不得混用）。
- 命名规范文档 `docs/naming_convention.md` 已恢复并由 `scripts/tools/check_new_test_files.py` + `scripts/coverage/modules/naming_convention.py` 硬校验（缺文档/缺章节/缺模板键直接失败）。
- `docs/cpp-style.md` 新增 Naming / Constants and units / Size and complexity / Testing 四节；明确禁止标识符、文件名、CTest 名携带 issue 编号，溯源使用注释或 `(hash "issue" N)`。
- 按 issue 区间命名的指标/契约开关：当前 `src/` + `lib/` 扫描为 0（#6149 已统一按功能命名）。
- W0 魔鬼数字/复杂度门禁升级为硬门禁：`tools/build/checks.py` 调用 `check_clean_code_metrics.py` 不再传 `--soft`，基线 `scripts/clean_code_baseline.json` 只允许下降；当前 hard 运行通过（magic=18791, long_funcs=204, many_params=111, deep_nesting=214, large_files=154）。
- 测试后门：现有 `*_for_test` helper 保持在测试构建可见的模块内联接口，本批未扩大导出面；后续批次迁入 `src/test/` 专用模块。
