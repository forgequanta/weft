# weft-loader-policy Specification

## Purpose

定义 Weft 动态库搜索路径隔离、wrapped/emulated 唯一策略、ELF/IFUNC 解析、符号重定位与 `dlclose` 引用/清理的正确契约，消除未接入模块、隐式主机路径和策略/真实行为不一致。

## Requirements

### Requirement: 显式搜索路径隔离

当 `weft_config.library_paths` 被显式配置时，引擎 MUST 仅从该显式路径、ELF 自身 RPATH/RUNPATH/`$ORIGIN` 及必要依赖规则解析库，不得再隐式追加 `/lib/x86_64-linux-gnu`、`/usr/lib/...`、`/opt/box64/...` 等主机默认目录；默认目录仅可在未显式配置 `library_paths` 时作为默认搜索集使用；宿主 `LD_LIBRARY_PATH`/`LD_PRELOAD` MUST NOT 改变 Weft 搜索决策。

#### Scenario: 显式路径阻止主机库劫持
- **WHEN** 宿主设置 `LD_LIBRARY_PATH` 指向伪造 x86 依赖库并同时以受控 `library_paths` 调用 `weft_dlopen`
- **THEN** 依赖从受控路径加载，不读取 `LD_LIBRARY_PATH` 指向的伪造库，也不回退到主机默认 x86 目录

#### Scenario: 默认配置仍可发现系统库
- **WHEN** 宿主使用 `weft_load(NULL)` 且显式配置为空
- **THEN** 引擎按文档化的默认搜索集解析依赖，行为可重复且不受宿主环境变量污染

### Requirement: wrapped/emulated 唯一策略路径

wrapped native 与 emulated x86 的选择 SHALL 由单一显式策略路径决定并作用于真实加载；系统 MUST NOT 依赖全局 `prefer_emulated` 启发式或让带 `/` 的显式路径绕过策略；基础运行时与公共库的默认类别 MUST 与文档一致。本 change MUST 删除死代码 `dl_lifecycle.c` 与 `policy.c` 中无公开入口/未参与真实加载决策的 forced/optional 分支，不得保留两套承诺；仅真实加载使用的策略函数可保留并 MUST 由生产路径调用。

#### Scenario: 显式路径的 libc 仍按策略 wrapped
- **WHEN** guest 依赖以带 `/` 的显式路径指向 `libc.so.6` 且策略规定其 wrapped
- **THEN** 使用 wrapped native 路径而不是被 `precise`/路径启发式改为 emulated

#### Scenario: 基础 C++ 运行时类别一致
- **WHEN** 加载依赖 `libstdc++.so.6`/`libgcc_s.so.1` 的 guest 库
- **THEN** 实际加载类别与文档化策略一致，不出现策略测试通过而真实引擎选择相反路径

#### Scenario: 未接入策略不再被公开承诺
- **WHEN** 审查公开 API、文档与加载代码中的 forced/optional wrapped/emulated 配置
- **THEN** 不存在无公开入口或未参与真实加载决策的策略分支/文档承诺；真实策略决策只有一条被执行的生产路径

### Requirement: IFUNC eager fixup 正确性

IFUNC 收集与 eager 修补 MUST 使用与真实加载一致的搜索路径/已加载映射集合；必须以 `(对象基址, 符号名/解析器)` 区分同名 IFUNC，不得静默按固定数量截断；GOT 写入 MUST 覆盖完整目标跨度并同步 box64 页保护状态；执行 guest IFUNC resolver 时 MUST NOT 持有会阻塞 resolver 重入 Weft/loader API 的内部锁。

#### Scenario: 相对 soname 依赖含 IFUNC
- **WHEN** 宿主以 `weft_dlopen("libfoo.so.1", RTLD_NOW)` 加载的库间接依赖一个位于显式/默认搜索路径中的 IFUNC 库
- **THEN** eager fixup 能找到并修补该依赖的 IFUNC 槽位，调用命中实现函数而非 resolver 地址

#### Scenario: 同名 IFUNC 位于两个库
- **WHEN** 两个已加载 guest 库各自导出同名但不同 resolver 的 IFUNC
- **THEN** 两个库的 GOT/PLT 槽分别按各自 base/resolver 正确修补，不遗漏第二个库

#### Scenario: GOT 槽跨页边界
- **WHEN** 待修补的 8 字节 GOT 槽跨越两个宿主页且目标页权限不同
- **THEN** 写入前后两页权限均按受控方式处理并恢复，box64 保护树保持一致

### Requirement: ELF 元数据与版本匹配健壮性

ELF 分析（bind-now、IFUNC、版本诊断等）MUST 在缺少节头（sstrip）的合法共享库上工作，或至少不因此静默跳过必要重定位行为；版本化库名匹配 MUST 严格解析 `.so.<数字>` 后缀，不得把 `libfoo.so.1` 误匹配为 `libfoo.so.1.xxx`；库图/依赖循环扫描 MUST 有明确上限错误或安全终止，不得无限递归。

#### Scenario: 无节头共享库加载
- **WHEN** 宿主加载经 sstrip 移除节头但动态段完整、含 BIND_NOW/版本的 guest `.so`
- **THEN** 引擎仍能正确判断绑定模式并完成重定位/版本解析

#### Scenario: 版本 token 边界
- **WHEN** 搜索路径同时存在 `libfoo.so.1` 与 `libfoo.so.1.bad`
- **THEN** 对 `libfoo.so.1` 的请求只匹配精确版本名，不误选非数字后缀文件

### Requirement: dlclose 引用、清理与调用桩归属

`dlclose` SHALL 按真实库引用计数与 `RTLD_NODELETE`/`RTLD_NOLOAD` 语义决定是否卸载依赖/目标库；真正卸载前 MUST 运行 guest `__cxa_atexit`/`.fini_array`/`.fini`、移除 atfork 项、清理关联 JIT/dynablock；最后一次成功关闭后属于该目标/上下文的调用桩 MUST 被清理，之后旧指针失效，再次调用属于调用方 UB。非最终关闭或关闭无关库 MUST 保持其它仍加载库的调用桩有效；最终关闭若失败且 handle/库保持有效，既有调用桩 MUST 继续保持有效，不得因尝试关闭提前永久失效。调用方 MUST 保证最终 `dlclose` 时无其它线程使用目标库或调用桩，不保证顺序时的行为属于 UB。

#### Scenario: 重复引用与依赖保留
- **WHEN** guest 库 A 依赖 B，宿主对 A/B 存在多个引用并逐个 `dlclose`
- **THEN** 在仍有引用时 A/B 保持映射且符号可查；最后一个引用关闭后才按顺序执行清理并解除映射

#### Scenario: 关闭库 B 不影响库 A 的 stub
- **WHEN** 宿主持有库 A 的调用桩并随后关闭库 B 或 A 的一个非最后引用
- **THEN** 库 A 仍在加载且其调用桩继续正常调用

#### Scenario: NODELETE 库符号仍可解析
- **WHEN** 以 `RTLD_NODELETE` 加载的库被 `dlclose` 到零引用
- **THEN** 映射与符号仍保留可解析，字节码/JIT 缓存安全保留，后续可正常调用

#### Scenario: 关闭失败保留既有调用桩
- **WHEN** 最后一次 `dlclose` 过程中 engine 返回失败且 handle/库仍保持有效
- **THEN** 调用方此前获取的该库调用桩继续可用，不被提前 tombstone 或释放

#### Scenario: 最终关闭与并发使用重叠属 UB
- **WHEN** 其它线程仍执行目标库代码或调用其调用桩时另一线程执行最终 `dlclose`
- **THEN** 行为为调用方顺序错误（UB），不承诺 `WEFT_ERR_BUSY`、等待或安全失败

#### Scenario: 最终关闭成功后旧调用桩失效
- **WHEN** 最后引用关闭成功且调用方随后使用保存的旧调用桩
- **THEN** 旧指针已失效，行为属于 UB 并可能崩溃，不作为安全返回契约验证

### Requirement: 引擎符号解析与硬错误处理

loader 重定位 SHALL 区分“未找到”与 resolver/符号硬错误；硬错误 MUST 终止当前重定位并保留具体缺失/冲突诊断，不得被后续 wrapped/emulated scope 掩盖；解析失败 MUST 返回明确错误且不安装野指针/0 地址；`hostdata` 不得作为可调用函数解析，`UNKNOWN` 数据解析不得应用函数 alternate 映射。

#### Scenario: hostfunc 与 hostdata 同名冲突
- **WHEN** guest 重定位请求的函数名只注册为 hostdata
- **THEN** `dlopen`/`dlsym` 明确失败并报告该名字是数据不是函数，不继续尝试其它 scope

#### Scenario: 缺失符号诊断保留库名和符号名
- **WHEN** guest 依赖的符号在所有来源均不存在
- **THEN** 加载/解析失败，`weft_dlerror` 同时包含请求库名与缺失符号名，不返回随机/零地址成功结果
