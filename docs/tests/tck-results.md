# TCK 结果

> 状态：生成/参考。最后核验：2026-12-13，main `07c82af9`。
> 本文件由 `scripts/gen_tck_report.py` 生成；**当前结果以 PR/CI 的 TCK report 为准**。
> 2026-11-02 的历史快照在
> [docs/archive/tests/tck-results-2026-11-02.md](../archive/tests/tck-results-2026-11-02.md)。

## 当前口径

- 全量 TCK 是合并门禁，优先由 CI required checks 执行；
- 本地迭代只跑受影响 feature 子集，命令见 [tck-guide.md](tck-guide.md)；
- 报告分类（Passed/Failed/Undefined/Skipped）以测试 harness 输出为准，不手工维护数字。

需要生成快照时：

```bash
python3 scripts/gen_tck_report.py --tck-bin build/release/tests/tck/tck_tests \
  --features <feature-dir> --output docs/tests/tck-results.md
```
