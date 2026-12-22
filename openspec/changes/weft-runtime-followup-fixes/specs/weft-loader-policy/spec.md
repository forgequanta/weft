# Spec Delta

## ADDED Requirements

### Requirement: 嵌入式 guest exec 子进程搜索路径隔离

由嵌入式 Weft 启动的 guest helper 进程 MUST 沿用父引擎配置的显式 `library_paths` 与等价搜索顺序，并按与父进程一致的默认分类策略解析依赖；当父引擎配置了显式 `library_paths` 时，helper MUST NOT 读取宿主 `LD_LIBRARY_PATH`/`LD_PRELOAD`/`PATH`、当前工作目录默认项或主机默认 x86 目录作为 guest 库搜索源。父引擎配置了无法通过结构化通道序列化的自定义库策略时，启动 guest exec MUST 安全失败（如 `ENOTSUP`）或携带等价策略，不得静默回退到更宽松策略。

#### Scenario: 显式库路径下 helper 拒绝主机库劫持

- **WHEN** 父引擎以显式 `library_paths` 指向受控目录，同时宿主 `LD_LIBRARY_PATH` 与当前目录存在同名伪造 x86 依赖库，guest 执行需要该依赖的 x86 helper
- **THEN** helper 只从父引擎显式路径及目标 ELF 自身 RPATH/RUNPATH 解析依赖，不加载伪造库

#### Scenario: 自定义库策略不被静默丢弃

- **WHEN** 父引擎安装自定义 `library_policy` hook 后 guest 尝试执行 x86 helper
- **THEN** exec 要么把等价策略传给 helper，要么返回明确不支持错误，不以默认策略静默继续

#### Scenario: 默认配置 helper 与父策略一致

- **WHEN** 父引擎未显式配置 `library_paths` 并执行 x86 helper，宿主环境设置污染变量
- **THEN** helper 使用与父引擎相同的文档化默认搜索集与分类，不受宿主环境变量影响
