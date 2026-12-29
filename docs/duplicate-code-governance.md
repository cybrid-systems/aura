# W3 重复代码治理记录（#6155）

- 新增 `scripts/tools/check_duplicate_code.py`:对 `src/`、`lib/`、`tests/` 的 C/C++/Python/Aura 源文件做 12 行规范化窗口重复检测,基线 `scripts/duplicate_code_baseline.json` 只允许下降。
- 本批收敛 Python 测试等待工具:8 份 `wait_utils.py` 重复副本合并为指向 `tests/python/wait_utils.py` 的符号链接,消除约 400 行重复实现;所有目录直接执行测试仍可导入同目录 `wait_utils`。v0.3.16 删除根目录多余的 `wait_utils.py` 符号链接(根目录无代码 import 它),仅保留 `tests/` 下各测试目录直接运行所需的符号链接。
- W1/W2/W3 的 manifest 分组、测试脚手架收敛与生产空白压缩进一步收敛了测试脚手架重复;生产代码检测基线为 25,833(低于 v0.3.14 基线 26,097)。
- 验证命令:`python3 scripts/tools/check_duplicate_code.py`。
