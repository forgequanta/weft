# Spec Delta

## REMOVED Requirements

### Requirement: wrapped 与 emulated 库策略

**Reason**: 该需求保留已删除的公开 `forced_wrapped`/`forced_emulated` 配置与未接入真实加载的 fallback 承诺，与现有单一策略路径及 `weft-loader-policy` 契约冲突。

**Migration**: 使用 `weft-loader-policy` 中的 wrapped/emulated 单一策略路径与文档化默认分类表；不再提供公开强制分类配置，策略由核心注入或内置默认表决定。

## ADDED Requirements

### Requirement: wrapped/emulated 单一策略路径

引擎 SHALL 对每个 `DT_NEEDED` 库通过唯一显式策略路径选择 wrapped native 或 emulated x86：默认由与文档一致的静态分类表或核心注入的策略快照决定，不提供公开 `forced_wrapped`/`forced_emulated` 配置；wrapped 加载/符号失败不得静默回退到另一类别。库搜索路径 MUST 来自显式配置或默认搜索集，不得受宿主 `LD_LIBRARY_PATH`/`LD_PRELOAD` 污染。

#### Scenario: 默认策略与文档一致
- **WHEN** 加载基础运行时库、应用自带 x86 库或显式策略指定类别的库
- **THEN** 实际 wrapped/emulated 类别与文档化默认表及核心策略一致

#### Scenario: 不存在公开强制分类配置
- **WHEN** 审查公开 API、配置结构、聚合文档与规格
- **THEN** 不存在 `forced_wrapped`/`forced_emulated` 或等价未接入的强制分类承诺，真实加载只走单一策略路径

#### Scenario: 宿主环境变量不污染
- **WHEN** 宿主环境存在指向宿主库的 `LD_LIBRARY_PATH`/`LD_PRELOAD`
- **THEN** guest 库搜索与依赖解析按 `weft_config.library_paths` 与策略进行，不加载宿主任意库
