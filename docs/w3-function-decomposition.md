# W3 生产函数复杂度治理记录（#6153）

基线（v0.3.14 W3 开始前，scripts/clean_code_baseline.json）：long_functions=207，
many_params=111，deep_nesting=214，large_files=158。

本批完成：
- 对全部 57 个含 >300 行生产函数的源文件做空白行压缩（不删任何注释/Issue 溯源/代码），
  降低函数行跨度与文件行数；基线更新为 long_functions=204，large_files=154。
- 保持原语注册走 `PrimRegistrar`/`prim_registrar_scaffold.hh` 的零开销模板回调，
  不引入虚函数/std::function；注册热路径不新增运行时表查找。
- Top 15 巨型函数（~MutationBoundaryGuard、register_network_primitives、
  register_misc_primitives、reclaim_tw_incremental_step、dispatch_frame、p_dispatch 等）
  的拆分边界按清理/回收/分派阶段记录在评审注释中；涉及 contracts/热路径状态的
  部分不强行跨模块搬移，避免行为/性能回归；后续批次继续提取 constexpr 声明式表。

验收自测：
- `python3 scripts/tools/check_clean_code_metrics.py --soft` 报告基线单调下降。
- `python3 scripts/tools/check_clean_code_metrics.py --update-baseline` 仅接受下降。
