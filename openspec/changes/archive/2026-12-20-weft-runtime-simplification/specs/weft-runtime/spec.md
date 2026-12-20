# Spec Delta

## MODIFIED Requirements

### Requirement: 动态库产物与原生 API

系统 SHALL 交付动态共享库 `libweft.so` 与 `libweft-engine.so`；公开 API MUST 使用 `weft_` 前缀并接受显式 `weft_ctx *` 上下文，内部引擎 API MUST 使用 `weft_engine_` 前缀或显式私有内部接口；`libweft.so` MUST 仅导出约定的 16 个公开 `weft_*` 符号；`libweft-engine.so` 为内部实现库，其导出 MUST 由显式白名单与隐藏可见性控制，不得泄漏未授权 `my_*`/`my32_*` 或任意新增 `weft_*` 符号。

#### Scenario: 导出符号受控
- **WHEN** 构建完成后检查 `libweft.so` 与 `libweft-engine.so` 的动态符号表
- **THEN** `libweft.so` 仅存在约定的 16 个公开 `weft_*` 导出；`libweft-engine.so` 仅存在显式允许列表中的内部接口，不存在未授权 `my_*` 内部符号或任意自动泄漏的 `weft_*`

#### Scenario: 不依赖 libbox64 与 NBL 二进制
- **WHEN** 检查构建产物及其 `DT_NEEDED`/运行时依赖
- **THEN** 不依赖 `libbox64.so`、`libnbl.so` 或 `libbox64-shared.so`

#### Scenario: 宿主动态加载 API
- **WHEN** 宿主程序使用 `dlopen` 加载 `libweft.so` 并调用 `weft_load`
- **THEN** 获得可用 `weft_ctx`，且不改变宿主进程已有的非 Weft 符号绑定

### Requirement: 上下文配置与引用计数生命周期

`weft_load(const weft_config *)` SHALL 初始化或引用计数获取引擎上下文，`weft_unload` SHALL 释放引用；`weft_load(NULL)` MUST 使用默认配置；最后一个引用释放时 MUST 清理引擎上下文与仍有句柄的已加载库；配置 MUST 支持库搜索路径、dynarec 开关、跟踪、日志路径、退出策略、信号转发开关与 guest 栈大小，且 MUST NOT 修改宿主环境变量。

#### Scenario: 初始化与卸载
- **WHEN** 宿主调用 `weft_load(NULL)` 后立即调用 `weft_unload`
- **THEN** 初始化与清理成功返回且进程不崩溃

#### Scenario: 重复加载引用计数
- **WHEN** 同一进程多次调用 `weft_load` 并依次调用 `weft_unload`
- **THEN** 上下文在最后一个引用释放前保持可用

#### Scenario: 配置隔离
- **WHEN** 宿主进程预先设置 `LD_LIBRARY_PATH`/`BOX64_*` 等环境变量并使用不同 `weft_config`
- **THEN** 引擎按显式配置解析库路径与选项，且不修改宿主原有环境变量

#### Scenario: 无效配置
- **WHEN** 传入非法配置（如非法退出策略或 dynarec 取值）
- **THEN** `weft_load` 返回 NULL 且错误信息可读，不崩溃

#### Scenario: 卸载前静默
- **WHEN** 宿主准备调用 `weft_unload` 时已无并发 guest 调用、回调或信号处理在执行
- **THEN** 卸载完成并释放引擎与库资源；后续旧句柄和旧调用桩失效，再次使用属于调用方 UB（不承诺安全返回）；若存在并发使用则属于调用方顺序错误，行为在文档中明确为 UB
