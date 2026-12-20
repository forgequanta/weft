# weft-loader Specification

## Purpose

Weft 加载器负责在 LoongArch64 进程中解析、加载、重定位和卸载 x86_64 ELF 共享库，提供兼容 POSIX 习惯的动态加载接口，并明确 wrapped native 与 emulated x86 库的选择策略。

## Requirements

### Requirement: 动态加载接口语义

`weft_dlopen`、`weft_dlsym`、`weft_dlclose`、`weft_dlinfo`、`weft_dlerror` SHALL 遵循 POSIX 动态加载习惯并支持 `RTLD_NOW`/`RTLD_LAZY`/`RTLD_LOCAL`/`RTLD_GLOBAL`/`RTLD_NOLOAD`/`RTLD_DEEPBIND`；失败时 MUST 返回 NULL 或错误码并设置非空 `weft_dlerror`，未知句柄、缺失库和未知符号 MUST 明确报错。

#### Scenario: 加载并查找符号
- **WHEN** 宿主调用 `weft_dlopen("./libguest.so", RTLD_NOW)` 后用 `weft_dlsym` 查找 `add`
- **THEN** 返回非 NULL 句柄与符号地址，调用结果正确

#### Scenario: 重复加载引用计数
- **WHEN** 同一库被连续 `dlopen` 两次并 `dlclose` 一次
- **THEN** 库保持加载状态且符号仍可查找；第二次 `dlclose` 后按卸载规则释放

#### Scenario: 未知符号与缺失库
- **WHEN** 查找不存在的符号或打开不存在的 `.so` 路径
- **THEN** 返回 NULL 且 `weft_dlerror` 返回非空错误说明，进程不崩溃

#### Scenario: 错误句柄与 dlinfo
- **WHEN** 对已关闭或伪造句柄调用 `weft_dlclose`/`weft_dlinfo`
- **THEN** 返回明确错误；`RTLD_DI_LINKMAP` 有支持结果，不支持的请求返回明确错误

#### Scenario: 无效符号地址不可直接调用
- **WHEN** 宿主拿到 guest 原始地址但未通过 `weft_dlsym_with_signature`/`weft_method_stub` 生成宿主调用桩
- **THEN** API 文档与实现不把该原始地址当作宿主函数指针使用，调用桩接口返回可调用的宿主入口

### Requirement: x86_64 ELF 特性支持

加载器 SHALL 支持 `DT_NEEDED` 递归依赖、`DT_RPATH`/`DT_RUNPATH` 与 `$ORIGIN` 展开、TLS 四种模型、IFUNC（`R_X86_64_IRELATIVE`）、weak 符号、symbol versioning、copy relocation、构造/析构函数以及 `STB_GNU_UNIQUE` 保护；加载与会话过程 MUST 遵守 x86_64 ELF 语义并正确调用初始化/析构回调。

#### Scenario: 依赖链与 $ORIGIN
- **WHEN** 加载 `liba.so`，其 `DT_NEEDED` 指向位于 `$ORIGIN` 目录的 `libb.so`
- **THEN** 依赖库被递归加载，符号解析与构造函数执行顺序正确

#### Scenario: TLS 模型
- **WHEN** guest 测试库分别使用 initial-exec、local-dynamic、global-dynamic TLS 变量并由多个线程访问
- **THEN** 每个线程访问到独立值且加载器正确处理 TLS 重定位

#### Scenario: IFUNC 与 weak 符号
- **WHEN** guest 库包含 IFUNC 解析器与未定义 weak 符号
- **THEN** IFUNC 返回正确实现，未定义 weak 符号解析为 0 且不导致崩溃

#### Scenario: 符号版本
- **WHEN** guest 库依赖带版本需求的宿主/模拟库
- **THEN** 加载器按所需版本解析符号，缺失版本时明确报错

#### Scenario: 构造与析构顺序
- **WHEN** 库包含 constructor、`.init_array`、`.fini_array`、析构函数和 `atexit` 注册
- **THEN** 加载时按 ELF 顺序执行构造，卸载时按逆序执行析构与清理且次数正确

### Requirement: 卸载与 RTLD_NODELETE

`weft_dlclose` SHALL 基于句柄与库引用计数决定是否真正卸载；真正卸载前 MUST 执行 guest `__cxa_atexit`/`.fini_array`/`.fini`、移除该库注册的 atfork 项、清理关联 JIT block 并解除映射；以 `RTLD_NODELETE` 加载的库 MUST 保持映射且符号仍可解析；卸载后再次 `dlopen` MUST 可重新加载。

#### Scenario: dlclose 归零卸载与重新加载
- **WHEN** 对引用计数归零的库调用 `dlclose`，随后再次 `dlopen` 同一路径
- **THEN** 首次卸载执行 fini/析构，第二次加载重新执行构造并可调用

#### Scenario: RTLD_NODELETE
- **WHEN** 以 `RTLD_NODELETE` 加载库后调用 `dlclose` 至引用计数归零，再尝试 `dlopen(RTLD_NOLOAD)`
- **THEN** 库仍处于加载状态且符号可解析

#### Scenario: 仍有依赖引用时不提前卸载
- **WHEN** `liba.so` 依赖 `libb.so`，仅关闭 `liba.so` 句柄
- **THEN** 按引用关系处理 `libb`，正在被其它句柄使用的库不会被提前卸载

#### Scenario: dlclose 后 JIT 代码不引用已卸载页
- **WHEN** 库被 dynarec 翻译执行后正常 `dlclose` 且引用归零
- **THEN** 关联 dynablock 被清理或失效，后续调用不访问已解除映射内存

### Requirement: wrapped 与 emulated 库策略

引擎 SHALL 对每个 `DT_NEEDED` 库按显式策略选择 wrapped native 或 emulated x86：用户配置的 `forced_wrapped`/`forced_emulated` 优先；默认系统基础库（libc/libm/libpthread/libdl/librt 等）wrapped，应用自带 x86 库 emulated，X11/GL/ALSA 等可配置；wrapped 符号缺失时 MUST 尝试明确回退或报错，不得静默返回错误地址；库搜索路径 MUST 来自显式配置而非宿主 `LD_LIBRARY_PATH`/`LD_PRELOAD` 污染。

#### Scenario: 强制模拟与强制包装
- **WHEN** 用户把某库加入 `forced_emulated` 或 `forced_wrapped` 并加载依赖它的 guest 库
- **THEN** 该库按指定模式加载并解析符号

#### Scenario: 强制模拟绕过包装符号缺口
- **WHEN** 默认 wrapped 库缺少 guest 所需符号且配置允许回退到 emulated 实现
- **THEN** 引擎加载 emulated x86 库并成功解析符号，或在禁止回退时返回明确缺失符号错误

#### Scenario: 宿主环境变量不污染
- **WHEN** 宿主环境存在指向宿主库的 `LD_LIBRARY_PATH`/`LD_PRELOAD`
- **THEN** guest 库搜索与依赖解析按 `weft_config.library_paths` 与策略进行，不加载宿主任意库

### Requirement: 依赖缺失检查与错误报告

引擎 MUST 在加载失败、重定位失败或存在未解析符号时提供可读错误，包含库名与符号名；系统 SHALL 提供检查工具或 API 能列出缺失依赖/符号清单，便于启动前自检。

#### Scenario: 未解析符号清单
- **WHEN** guest 库引用未定义且未被任何库或 hostfunc 提供的符号
- **THEN** 加载或绑定失败并报告缺失符号名和所属库，不产生延迟崩溃

#### Scenario: 检查工具输出
- **WHEN** 对真实或测试 guest 库运行依赖检查工具
- **THEN** 输出已解析依赖、缺失符号及 wrapped/emulated 选择结果，退出码区分成功与失败
