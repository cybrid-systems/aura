# 容量耗尽与窄位宽打包审计（#6133）

本清单覆盖 v0.3.13 运行时固定容量表与编译器/运行时的窄位宽打包字段。
结论约定：**error** = 显式错误或计数的资源耗尽错误；**grow** = 安全扩容；
**contract** = C++26 契约/WALL 或编译期断言（写入前检查范围，不静默截断）；
**recycled** = 有界回收复用。

## 固定容量运行时表

| 对象 | 上限/容量 | 耗尽前行为 | 处理（#6133） |
| --- | --- | --- | --- |
| primitive error-cause store (`error_values_`) | 默认 `1<<15` 槽（`AURA_ERROR_STORE_SLOTS` 可配） | #5924 回收后仅在容量满时返回 slot 0（原为 `()`），仍像合法空错误 | 满时返回显式 error ref 0，cause 写入 `resource exhausted: error-cause store capacity exhausted`；计数 `gc-error-exhausted` / `primitive_error_exhausted_total()`；slot0 cause 由 GC 根护 |
| Evaluator `PairHeap` | `kMaxBlocks(2^13) * kBlockSize(2^12) = 2^25`（33,554,432）槽 | `push_back`/`reserve`/`resize` 超限抛 `std::length_error`；quota 拒绝返回 `kFileHeapMintDenied` -> Aura 错误 | 保持显式失败；ID 空间限制在 `[0, 2^25)`，与 JIT 区间分离（见下行） |
| JIT `PairSlotTable` 目录 | `2^16` 段 × `1024` = `2^26` 槽；JIT 区从 `2^25` 起（小 cap 测试用 `limit/4`） | #5518 耗尽返回 `void`（仍是合法值）；与 evaluator 2^25 空间在旧 base `2^24` 处可能重叠 | 耗尽返回显式 `RefError(0)`；计数 `gc-pair-ids-exhausted` / `aura_pair_capacity_exhausted_total()`；base 提升到 evaluator 上限 `2^25`；arena-scope id 回收复用 |
| JIT float pool | `2^16` chunks × `2^12` = `2^28` 槽 | 超限 `float_store` 失败后回退 slot 0（静默变成 0.0） | 超限返回显式 `RefError(0)` 并计数（不再回退 slot 0） |
| JIT string pool | `2^18` chunks × `2^10` = `2^28` 槽 | `pop_string_slot_tlab` 超限时可能产出不可寻址槽位 | 超限返回显式 `RefError(0)` 并计数（不再返回失效 string index） |
| FlatAST `TagArityKey` / node key | tag 32 位 + arity（#6121/#6133 前为 16 位） | `pack/unpack` 掩码 `0xFFFF`，>65535 的 arity 与低位 arity 别名 | 扩为 32 位 arity；hash 不再按两个 16 位字段压缩；`pack_tag_arity_node_key` 加 32 位契约；`query:pattern` 输入检查范围 |
| FlatAST `node_gen_` / `generation_` | `uint16_t`（1..65535 环绕，0 保留） | 环绕是设计语义（StableNodeRef 校验 stale） | 审计确认，非容量降级；超范围生成靠 stale 校验，不需扩容 |
| EnvFrame slot / `EnvId` | `deque` 增长；`Envs` 回收复用 | 由 `alloc_env_frame` 扩容/复用；`compact_env_frames` 重映射 | grow/recycled；`env_id_remap_` 用 `int64_t` 避免 16 位索引 |
| EnvFrame generation / effect bits / package frame | `uint16_t` | 位掩码或代次，不是索引；package 深度有上限检查 | 审计确认：位宽即语义；package 越界返回显式 depth error |
| `DefUseIndex::sym_to_range_` / `SymRange` | #6120 前 `uint16_t` | 65535 符号/范围后截断 | #6120 已改为 32 位索引；`evaluator_defuse_index.cpp` 保持 32 位 |
| string heap / vector heap / cell heap / hash table | 块状/`unordered_map` 增长 | 分配失败/配额拒绝返回显式错误；回收有 free list | grow/recycled；容量失败不返回合法 0 |
| closure registry / env-frame shards | `unordered_map` / `deque` 增长 | 无固定硬上限 | grow；closure id 为 `uint64_t` |
| opaque heap / channel table | 动态表 | 分配/回收走 FFI 显式错误路径 | grow/recycled |
| bus wire headers (`image_format.hh`, `transport.hh`) | 协议固定宽度（`uint16_t` 字段） | 线协议字段按 ABI 固定宽度编码，发送前校验/构造值域 | 审计确认：协议宽度不是可扩容索引；新增/越界值应拒绝而非截断 |

## 窄位宽打包点

| 位置 | 布局/旧风险 | 范围契约/处理 |
| --- | --- | --- |
| `dirty_propagation.ixx` `encode_block_node` | `(func_idx << 16) | block_idx`；`func_idx >= 0x8000` 会置 bit31 与 fn node 别名 | `contract_assert((func_idx & 0x8000)==0)`；`sync_from_block_dirty_matrix` / `push_to_block_dirty_matrix` 检查 `fi <= 0x7FFF`、block 范围 |
| `dirty_propagation.ixx` `encode_block_dep_node` | caller 15 位 / func 7 位 / block 8 位，旧代码直接 `&` 掩码截断 | 三个 `contract_assert` 写入前检查，去掉静默掩码；decode 保持对称 |
| `dirty_propagation.ixx` `encode_fn_node` / `encode_ast_dep_node` | fn slot 31 位 / AST 29 位截断 | 范围 `contract_assert`，不再依赖静默 `& 0x7FFFFFFF`/`0x1FFFFFFF` |
| `castop_typed_meta.h` / `dce_elided_deopt_meta.h` `make_site_key` | block 24 / instr 24 / result slot 16 位，旧代码 `& 0x00FFFFFF`/`& 0xFFFF` 静默截断 | 三段范围 `contract_assert`；边界测试覆盖最大可表示组合 |
| `dirty_propagation.ixx` `decode_block_dep_node` / `decode_block_node` | 位域解码 | 仅解码已由 encoder 契约保证的值；测试覆盖最大位段 |
| `cache_impl.cpp` `V7IrInstr::opcode` | IR opcode → `uint16_t` | 序列化前 `contract_assert(opcode <= 0xFFFF)` |
| `evaluator.ixx` `cached_required_effects` / `effect_bits` | 16 位 effect bitmask（不是索引） | 位掩码语义；不按索引截断；审计确认 |
| `evaluator_eval_flat.cpp` feedback `sample.len` | 字符串长度写入 `uint16_t` | 仅当 `text.size() <= feedback::kMaxValueStringLen`（小常量）时写入；无需扩容 |
| `adaptive_jit.hh` hash / `aot_c_emit` packed `(index<<32)|node` | 32 位索引打包 | 索引为 32 位类型；审计确认无窄于索引源的字段；新增字段须保持 32 位 |
| `evaluator_primitives_compile.cpp` packed generations | `uint16_t` 代次与 `uint32_t` node id 分开解包 | 代次环绕语义；不参与索引截断 |
| `evaluator_fiber_mutation.cpp` / `evaluator_primitives_*` casts | 多处 `static_cast<uint16_t>(as_int(...))` 用于生成/效果/小索引 | 审计逐项分类：生成/效果为位宽语义；用户输入路径需范围检查（新增编译契约/测试见 #6133 后续收紧） |

## 验证

- `tests/compiler/test_capacity_exhaustion_explicit_errors.cpp`：error-store 上限-1/上限/上限+1、JIT pair id 上限、tag-arity >65535 不别名、dirty/site-key 最大位段往返。
- `tests/compiler/test_gc_liveness_verify.cpp`：错误 slot-0 cause 根护在 GC 下保持有效（与 #6129 共同覆盖）。
