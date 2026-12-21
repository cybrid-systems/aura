# std::abort() 审计清单(#6139)

由 `python3 scripts/tools/audit_aborts.py` 扫描 `src/` 生成。
结论:可恢复资源耗尽改为显式错误/计数/降级;其余不可恢复不变量与显式硬契约/测试开关保留。

- 代码行调用点数: **48**
- 分类: opt-in-diag/invariant=13, unrecoverable-invariant=35

## 已修复的可恢复资源场景(#6139)

- `src/compiler/hot_update_registry.cpp`: storm listener slots exhausted 不再 `std::abort()`,改为告警并返回 id 0(降级)。

| 文件:行 | 调用 | 分类 | 结论 |
| --- | --- | --- | --- |
| `src/compiler/evaluator_fiber_mutation.cpp:2329` | `std::abort();` | opt-in-diag/invariant | 保留: 显式诊断/硬契约测试开关,默认生产路径不触发 |
| `src/compiler/evaluator_mutation_boundary.cpp:6725` | `std::abort();` | opt-in-diag/invariant | 保留: 显式诊断/硬契约测试开关,默认生产路径不触发 |
| `src/compiler/evaluator_mutation_boundary.cpp:7224` | `std::abort();` | opt-in-diag/invariant | 保留: 显式诊断/硬契约测试开关,默认生产路径不触发 |
| `src/compiler/evaluator_mutation_boundary.cpp:7662` | `std::abort();` | opt-in-diag/invariant | 保留: 显式诊断/硬契约测试开关,默认生产路径不触发 |
| `src/compiler/fiber_bridge.cpp:197` | `std::abort();` | unrecoverable-invariant | 保留: 内部不变量/链接/契约破坏,无法安全继续执行 |
| `src/compiler/fiber_bridge.cpp:215` | `std::abort();` | unrecoverable-invariant | 保留: 内部不变量/链接/契约破坏,无法安全继续执行 |
| `src/compiler/fiber_bridge.cpp:264` | `std::abort();` | unrecoverable-invariant | 保留: 内部不变量/链接/契约破坏,无法安全继续执行 |
| `src/compiler/fiber_bridge.cpp:435` | `std::abort();` | unrecoverable-invariant | 保留: 内部不变量/链接/契约破坏,无法安全继续执行 |
| `src/compiler/fiber_bridge.cpp:449` | `std::abort();` | opt-in-diag/invariant | 保留: 显式诊断/硬契约测试开关,默认生产路径不触发 |
| `src/compiler/gc_coord_scope.h:180` | `std::abort();` | unrecoverable-invariant | 保留: 内部不变量/链接/契约破坏,无法安全继续执行 |
| `src/compiler/gc_coord_scope.h:183` | `std::abort();` | unrecoverable-invariant | 保留: 内部不变量/链接/契约破坏,无法安全继续执行 |
| `src/compiler/ir_soa.ixx:1057` | `std::abort();` | opt-in-diag/invariant | 保留: 显式诊断/硬契约测试开关,默认生产路径不触发 |
| `src/compiler/ir_soa.ixx:1881` | `std::abort();` | unrecoverable-invariant | 保留: 内部不变量/链接/契约破坏,无法安全继续执行 |
| `src/compiler/lock_order_audit.h:473` | `std::abort();` | unrecoverable-invariant | 保留: 不可恢复的运行时契约破坏(非资源耗尽) |
| `src/compiler/mutate_type_gate.hh:209` | `std::abort();` | opt-in-diag/invariant | 保留: 显式诊断/硬契约测试开关,默认生产路径不触发 |
| `src/compiler/root_remap_pass.ixx:440` | `std::abort();` | opt-in-diag/invariant | 保留: 显式诊断/硬契约测试开关,默认生产路径不触发 |
| `src/compiler/service.ixx:15302` | `std::abort();` | unrecoverable-invariant | 保留: 不可恢复的运行时契约破坏(非资源耗尽) |
| `src/compiler/soa_view.ixx:79` | `std::abort();` | unrecoverable-invariant | 保留: 不可恢复的运行时契约破坏(非资源耗尽) |
| `src/compiler/soa_view.ixx:96` | `std::abort();` | unrecoverable-invariant | 保留: 内部不变量/链接/契约破坏,无法安全继续执行 |
| `src/core/ast.ixx:3960` | `std::abort();` | opt-in-diag/invariant | 保留: 显式诊断/硬契约测试开关,默认生产路径不触发 |
| `src/core/contract_handler.cpp:127` | `std::abort();` | unrecoverable-invariant | 保留: 内部不变量/链接/契约破坏,无法安全继续执行 |
| `src/core/contract_stub.cpp:44` | `std::abort();` | unrecoverable-invariant | 保留: 内部不变量/链接/契约破坏,无法安全继续执行 |
| `src/core/cpp26_contract_stats.h:415` | `std::abort();                                                                          \` | unrecoverable-invariant | 保留: 内部不变量/链接/契约破坏,无法安全继续执行 |
| `src/core/cpp26_contract_stats.h:435` | `std::abort();                                                                      \` | unrecoverable-invariant | 保留: 内部不变量/链接/契约破坏,无法安全继续执行 |
| `src/core/cpp26_contract_stats.h:452` | `std::abort();                                                                      \` | unrecoverable-invariant | 保留: 内部不变量/链接/契约破坏,无法安全继续执行 |
| `src/core/cpp26_contract_stats.h:482` | `std::abort();                                                                          \` | unrecoverable-invariant | 保留: 内部不变量/链接/契约破坏,无法安全继续执行 |
| `src/core/cpp26_contract_stats.h:492` | `std::abort();                                                                          \` | unrecoverable-invariant | 保留: 内部不变量/链接/契约破坏,无法安全继续执行 |
| `src/core/gc_hooks.h:1422` | `std::abort();` | opt-in-diag/invariant | 保留: 显式诊断/硬契约测试开关,默认生产路径不触发 |
| `src/core/sandbox.hh:154` | `std::abort();` | unrecoverable-invariant | 保留: 内部不变量/链接/契约破坏,无法安全继续执行 |
| `src/core/type_impl.cpp:42` | `std::abort();` | unrecoverable-invariant | 保留: TypeRegistry 递归锁帧栈上限属于锁序不变量,超限前无安全降级路径 |
| `src/core/type_impl.cpp:74` | `std::abort();` | unrecoverable-invariant | 保留: TypeRegistry 递归锁帧栈上限属于锁序不变量,超限前无安全降级路径 |
| `src/core/type_impl.cpp:82` | `std::abort();` | unrecoverable-invariant | 保留: TypeRegistry 递归锁帧栈上限属于锁序不变量,超限前无安全降级路径 |
| `src/core/type_impl.cpp:88` | `std::abort();` | unrecoverable-invariant | 保留: TypeRegistry 递归锁帧栈上限属于锁序不变量,超限前无安全降级路径 |
| `src/core/type_impl.cpp:118` | `std::abort();` | unrecoverable-invariant | 保留: TypeRegistry 递归锁帧栈上限属于锁序不变量,超限前无安全降级路径 |
| `src/core/type_impl.cpp:135` | `std::abort();` | unrecoverable-invariant | 保留: TypeRegistry 递归锁帧栈上限属于锁序不变量,超限前无安全降级路径 |
| `src/orch/agent_scope.h:1702` | `std::abort();` | opt-in-diag/invariant | 保留: 显式诊断/硬契约测试开关,默认生产路径不触发 |
| `src/serve/fiber.cpp:1163` | `std::abort();` | unrecoverable-invariant | 保留: 不可恢复的运行时契约破坏(非资源耗尽) |
| `src/serve/fiber.cpp:1217` | `std::abort();` | unrecoverable-invariant | 保留: 内部不变量/链接/契约破坏,无法安全继续执行 |
| `src/serve/fiber.cpp:2454` | `std::abort();` | opt-in-diag/invariant | 保留: 显式诊断/硬契约测试开关,默认生产路径不触发 |
| `src/serve/runtime_production_abi.cpp:93` | `std::abort();` | unrecoverable-invariant | 保留: 内部不变量/链接/契约破坏,无法安全继续执行 |
| `src/serve/runtime_production_abi.cpp:194` | `std::abort();` | unrecoverable-invariant | 保留: 内部不变量/链接/契约破坏,无法安全继续执行 |
| `src/serve/runtime_production_abi.cpp:233` | `std::abort();` | unrecoverable-invariant | 保留: 内部不变量/链接/契约破坏,无法安全继续执行 |
| `src/serve/scheduler.cpp:1502` | `std::abort();` | opt-in-diag/invariant | 保留: 显式诊断/硬契约测试开关,默认生产路径不触发 |
| `src/serve/scheduler.cpp:1523` | `std::abort();` | unrecoverable-invariant | 保留: 不可恢复的运行时契约破坏(非资源耗尽) |
| `src/serve/worker.cpp:90` | `std::abort();` | unrecoverable-invariant | 保留: 内部不变量/链接/契约破坏,无法安全继续执行 |
| `src/serve/worker.cpp:127` | `std::abort();` | unrecoverable-invariant | 保留: 内部不变量/链接/契约破坏,无法安全继续执行 |
| `src/serve/worker.cpp:144` | `std::abort();` | unrecoverable-invariant | 保留: 内部不变量/链接/契约破坏,无法安全继续执行 |
| `src/serve/worker.cpp:522` | `std::abort();` | unrecoverable-invariant | 保留: 内部不变量/链接/契约破坏,无法安全继续执行 |
