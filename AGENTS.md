# AGENTS.md

## 文件编辑规则

- 修改代码、测试和文档时，必须使用 agent 的 `edit` 或 `write` 工具逐处修改。
- 严禁使用 Python、sed、perl、awk、heredoc 重定向等脚本/命令直接写入或批量编辑源码和文档。
- Python 等脚本仅可用于只读检查、统计或生成临时验证数据，不得改写仓库内文件。
- 派发 subagent 或向 subagent 下达修复指令时，必须在任务说明中明确重申本规则。
