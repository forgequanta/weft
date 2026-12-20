# weft-abi-integrity Specification

## Purpose

定义 Weft 公开 NBL 风格签名、结构化类型处理、宿主与 x86_64 ABI 编组、调用帧/栈所有权、va_list、x87 与重入状态的正确性契约，消除多份重复实现导致的静默 ABI 错误。

## Requirements

### Requirement: 公开签名语法与结构化类型

公开 API SHALL 继续使用 NBL 风格签名字符串作为输入语法，并 MUST 先解析为结构化类型 IR 后再用于布局、分类、编组、缓存与 libffi 类型构建；系统 MUST NOT 把公开签名字符串直接当作 box64 wrapper 名查表。系统 MUST 正确支持文档声明的标量、指针、结构体、联合体、数组、嵌套类型与位域，并 MUST 拒绝 `_Complex`、非法语法、顶层数组等不支持输入且不得崩溃。

#### Scenario: 结构体与位域签名解析
- **WHEN** 宿主使用包含嵌套结构体、数组成员和位域的合法 NBL 签名创建或复用调用
- **THEN** 类型布局与 x86_64/宿主 ABI 分类和 GCC 实测一致，调用参数与返回值正确往返

#### Scenario: 合法签名不再依赖 box64 字母表
- **WHEN** 宿主注册或调用签名 `iFS`、`iFb`、`iFI` 等与 box64 wrapper 字母冲突的函数
- **THEN** Weft 按 NBL 语义（`S`=uint16、`b`=int8、`I`=uint32）正确编组，不查询或调用 box64 同名 wrapper

### Requirement: 不支持的变参与 va_list 明确失败

host 调用 guest 的静态变参 `V` 与 `va_list` 参数 `A` SHALL 在无法完成两侧布局转换时明确返回 `WEFT_ERR_UNSUPPORTED`，不得静默按裸指针/截断参数传递；guest 调用宿主（含 A-tail、运行时签名回调与 NULL 终止策略）需要读取 guest `va_list` 时 MUST 通过带边界与 `mem_ops` 的 guest 内存访问接口，不得直接解引用 guest 传入指针或越过 guest 栈窗口。

#### Scenario: host stub 使用 A 参数
- **WHEN** 宿主通过 `weft_method_stub`/`weft_dlsym_with_signature` 请求含 `A` 的 host→guest 签名且未提供明确转换接口
- **THEN** 创建返回 `NULL`/错误并说明 host→guest `va_list` 不支持，不生成可错误调用的 stub

#### Scenario: guest 伪造 va_list 指针
- **WHEN** guest 调用宿主变参函数时把 `va_list` 的 `overflow_arg_area` 设为越界或宿主地址
- **THEN** 读取受 guest 内存模型/栈边界校验并安全失败，不读取越界内存或绕过 `mem_ops`

### Requirement: 统一 guest 调用帧与内存访问

固定签名、变参、host→guest stub、guest→host 回调 SHALL 共用统一的 guest frame 读取/写入规则（寄存器游标、栈溢出、sret、返回寄存器、`mem_ops`、地址/长度溢出与栈上下界）；系统 MUST NOT 依赖固定 4096 字节栈预拷贝或对不可读页做乐观读取；子字宽整数的 64 位归一化规则 MUST 在所有入口一致。

#### Scenario: 大栈参数调用
- **WHEN** guest 函数按值接收总大小超过 4 KiB 的结构体/栈参数并由宿主调用
- **THEN** 所有栈参数完整传递、返回值正确，不发生截断或越界读取

#### Scenario: guest 栈接近未映射页边界
- **WHEN** 变参调用点接近 guest 栈可访问页上界或调用只需要寄存器参数
- **THEN** 合法调用成功，不因固定预读 4096 字节而错误失败或 SIGSEGV

#### Scenario: 负的 int32 返回值跨入口一致
- **WHEN** guest 返回 `int32_t -1` 并分别经固定签名解包、变参解包与返回解包路径处理
- **THEN** 各路径产生一致的 64 位归一化值，公开 ABI 值的语义相同

### Requirement: 引擎管理 guest 栈与调用切换

引擎 SHALL 拥有每线程 guest 栈并直接在受保护栈上构造/切换调用帧；宿主调用 stub MUST NOT 每次调用分配并清零 64 KiB 伪 guest 栈，也不得依赖 `process_vm_readv` 或在其失败时回退到无 guard 的宿主堆栈执行任意 guest 栈帧；所有宿主→guest 调用 MUST 受配置的 `guest_stack_size` 及 guard 页约束。

#### Scenario: seccomp 环境调用 guest
- **WHEN** 宿主进程限制或禁止 `process_vm_readv` 后执行 host→guest 调用
- **THEN** 调用仍在引擎管理的受保护 guest 栈上正确执行，不返回 `WEFT_ERR_IO` 或回退到不安全栈

#### Scenario: guest 使用大栈帧
- **WHEN** guest 函数分配接近配置栈上限的局部栈帧并在合法范围内访问
- **THEN** 调用正常完成；真正越过 guard 页的访问触发受控故障/诊断而非静默写穿宿主堆

### Requirement: x87/long double 返回值正确且不依赖宿主堆机器码

引擎 SHALL 在调用返回时直接从模拟器 x87 状态导出 `long double`/x87 聚合体返回值并交给 ABI 层，不得依赖在宿主堆生成 x86_64 机器码 thunk、改写返回地址或约定 r14/r15；失败/失效回调路径 MUST 为 x87 返回类型压入零值/indefinite 并保持 x87 栈一致；`HAVE_LD80BITS` 宿主 MUST 执行 `C87_PC` 24/53-bit 精度控制，NaN quiet/signaling 与 payload 约定 MUST 明确并测试。

#### Scenario: 返回 long double 的 guest 函数
- **WHEN** 宿主调用返回 `D` 的 guest 函数并读取结果
- **THEN** 返回值由引擎 x87 状态正确转换为宿主 long double，不执行任何动态生成的 guest 机器码

#### Scenario: 已注销回调的 x87 返回值
- **WHEN** guest 调用已注销 hostfunc 或 dispatcher 失败的签名 `D` 回调后读取 `st(0)`
- **THEN** x87 栈得到约定的零值/indefinite 结果，不残留调用前旧值

#### Scenario: 精度控制字为 53/24-bit
- **WHEN** 在支持 80-bit long double 的宿主上 guest 将 x87 精度控制字设为 53-bit 或 24-bit 后执行算术
- **THEN** 结果按对应 significand 精度舍入，与非 LD80BITS 路径语义一致

### Requirement: 重入调用状态完整保存与恢复

嵌套 guest→host→guest 调用 MUST 完整保存并恢复外层模拟器状态，至少包含通用/向量/x87 寄存器之外的控制字段、段寄存器/基址、TLS 基址、critical section 与延迟信号队列；内层调用对 FS/TLS/段/信号状态或 context 的修改 MUST NOT 泄漏到外层调用。

#### Scenario: 内层 guest 修改 TLS 基址
- **WHEN** 外层 guest 调用宿主回调，宿主回调再调用 guest 函数且内层执行 `arch_prctl(ARCH_SET_FS)` 或 `wrfsbase`
- **THEN** 返回外层后外层 FS/TLS 基址与调用前一致，外层 libc/C++ TLS 访问正确

### Requirement: 位域布局与类型归一化边界

联合体中的零宽位域 MUST 按 C ABI 规则计算尺寸与对齐且不错误扩大 union；顶层数组/非法位宽等输入 MUST 返回明确签名错误；宿主 `va_list` 构造与 libffi CIF 使用 SHALL 在同一次注册/调用中缓存复用且保持线程安全，不得依赖未经校验的宿主 `va_list` 内部布局假设或每次调用重建全部类型树。

#### Scenario: 含零宽位域的 union
- **WHEN** 解析包含 `char` 成员与 `int :0` 零宽位域的联合体签名（等价 `union { char a; int :0; }`）
- **THEN** 计算出的 size/align 与 GCC 实测一致（1/1），ABI 分类不按 4 字节处理

#### Scenario: 同一签名高频回调
- **WHEN** 宿主以固定签名反复调用 guest 函数或宿主回调
- **THEN** 使用已缓存的 libffi 类型/CIF 与签名解析结果，不重复构建或泄漏类型节点
