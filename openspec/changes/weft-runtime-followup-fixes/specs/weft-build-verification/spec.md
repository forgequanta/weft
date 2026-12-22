# Spec Delta

## ADDED Requirements

### Requirement: weft-exec 打包产物依赖与 RPATH 验收

打包验证脚本 MUST 校验 `weft-exec` 作为可执行 ELF 被正确安装并与构建产物字节一致，其 `DT_NEEDED` 仅允许宿主 libc 与 `libweft-engine.so`，RPATH/RUNPATH 仅允许 `$ORIGIN`，MUST 拒绝构建机绝对路径、`libbox64`/`libnbl`/`libpython3` 依赖及缺失 helper；同时校验 SDK/deb payload 清单包含 `weft-exec` 且文件数量与文档一致。

#### Scenario: 构建目录 RUNPATH 泄漏被拦截

- **WHEN** `weft-exec` 带有类似 `$ORIGIN:/home/.../build` 的 RUNPATH 或缺失于打包 payload
- **THEN** `packaging/verify_package.sh` 返回非零失败并指出非法 RPATH/缺失文件

#### Scenario: weft-exec 依赖检查

- **WHEN** `weft-exec` 链接了 `libbox64.so`/`libnbl.so`/`libpython3` 或未依赖 `libweft-engine.so`
- **THEN** 打包验收失败，不产出通过状态

### Requirement: 后续修复回归测试覆盖

测试套件 MUST 为本次修复增加真实可执行回归：guest `pthread_once` 并发/取消或 `pthread_exit`/guest `longjmp`/fork 子进程/嵌套调用/errno 保持；embedded guest exec 的失败 `errno`、`posix_spawn` 同步错误、自定义 envp 精确继承与宿主环境隔离、shebang/原生 ELF/`/proc/self/exe`；callback 注销后同签名重新注册与并发 alternate 访问；LA64 LBT 信号帧与溢出窗口一致性；宿主/guest errno 边界。测试 MUST 使用强断言与超时，不以挂死/跳过伪装通过。

#### Scenario: 新增回归真实执行

- **WHEN** 运行对应单元/端到端/压力测试套件
- **THEN** 上述场景均有可执行 case 并真实通过；缺失环境按既有规则显式 SKIP/FAIL，不计入 PASS

#### Scenario: 并发与生命周期负向自检

- **WHEN** 在 TSan/ASan 或压力夹具下运行 alternate 并发映射与 callback 重新注册用例
- **THEN** 不报告数据竞争/UAF；人为回退修复时测试能失败

### Requirement: 后续修复文档与导出计数一致性

`docs/architecture.md`、`docs/api.md`、`docs/packaging.md`、`docs/testing.md`、`docs/acceptance.md`、`docs/real-browserengine.md`、`docs/perf.md`、`packaging/Weft-NOTICE.txt` 及相关测试注释 MUST 与实现同步：引擎允许导出计数（当前 14 个 `weft_engine_*` 接口）、payload 文件数（12）、`weft-exec` 部署与限制、guest exec 语义、`pthread_once`/信号/alternate 行为，不得保留“13 导出/11 payload/不支持 x86 exe CLI/宿主 re-exec 返回 126”等过时描述。

#### Scenario: 文档与验收脚本一致

- **WHEN** 审查公开/内部文档与打包脚本/测试注释中的导出与 payload 数量
- **THEN** 文档数字、产物列表与脚本允许列表一致，无过时限制描述

#### Scenario: 审查发现闭环更新

- **WHEN** 查看 `docs/review-findings.md` 或相关设计文档中的本次问题项
- **THEN** 每项均有最终处置、代码/测试证据或明确延后理由，与本文档契约一致
