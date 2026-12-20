# NBL → Weft 迁移指南（生成式 shim 与可选兼容层）

本文说明如何把基于龙芯 NBL 的生成式 shim（例如
`loong-apps/scripts/baidunetdisk-8.11.2/nbl-bridge`）切换到 Weft 后端，同时保持
生成 wrapper 源码与调用约定不变。适配层位于 `compat/`，不修改 `libweft.so`
的公开 API/导出面，也不依赖、复制或链接任何 NBL 二进制。

> 许可证约束见第 6 节。NBL SDK 仅作为只读行为参考；仓库不包含
> `libnbl.so` / `libbox64-shared.so` 或其头文件作为构建依赖。

## 1. 交付物

```text
compat/
  weft_nbl_runtime.c          Weft 后端的 NBL 生成 wrapper 运行时适配层
  runtime/nbl_runtime.h       与生成 wrapper 兼容的运行时接口声明
  nbl_compat/
    nbl_compat.h              可选独立 Nbl 风格函数表（Nbl / nbl_load / nbl_unload）
    nbl_compat.c              基于 libweft.so 公开 API 的实现
tests/compat/
  test_nbl_shim_swap.sh       端到端测试（本任务验收命令）
  gen_fixture_shim.py         最小生成器，按 nbl-bridge 生成 wrapper 形态生成夹具
  fixture_api.json            生成器输入（函数/回调 proto）
  guest_shim.c                生成式 wrapper 调用的 x86_64 guest 夹具
  guest_hostbridge.c          符号解析、hostdata、变参/va_list 回调 guest 夹具
  guest_req_hostsym.c         注销后按名加载失败的负向 guest 夹具
  runner_shim.c               生成式 wrapper + weft_nbl_runtime 测试程序
  runner_compat.c             Nbl 风格 compat 层测试程序
docs/nbl-migration.md         本文
```

## 2. 迁移步骤

### 2.1 用 `compat/weft_nbl_runtime.c` 替换旧 `runtime/nbl_runtime.c`

旧方案中 `generated/nbl_shim.c` 只通过下面的运行时契约访问底层加载器：

```c
bool   nbl_rt_ensure(void);
void  *nbl_rt_resolve(const char *name, const char *nbl_signature);
int    nbl_rt_register_cb(void *fn_ptr, uint32_t proto_id, const char *sig);
void   nbl_rt_log(const char *fmt, ...);
void   nbl_rt_error(const char *fmt, ...);
```

`compat/weft_nbl_runtime.c` 实现了同一契约（额外提供 `nbl_rt_shutdown()` 与
`nbl_rt_unregister_cb()` 两个 Weft 扩展辅助函数，生成 wrapper 不需要调用），
底层全部改为 `libweft.so` 公开 API：

| 旧 NBL 运行时动作 | 新 Weft 适配动作 |
| --- | --- |
| `dlopen(libnbl.so)` + `nbl_load()` | `weft_load(&cfg)` |
| `nbl->dlopen(guest, RTLD_NOW)` | `weft_dlopen(w, guest, RTLD_NOW)` |
| `nbl->dlsym_with_signature()` | `weft_dlsym_with_signature(w, h, name, sig)` |
| `nbl->register_hostfunc()` | `weft_register_hostfunc(w, entry, name, sig)` |
| `nbl->dlerror()` | `weft_dlerror(w)` |
| 回调按指针调用 | 原宿主函数指针直接传给 guest；Weft 生成 x86 bridge + alternate |

迁移时保留 `generated/nbl_shim.c` 不变，只需：

1. 编译时加入 `-I<patch>/compat`，让 `#include "runtime/nbl_runtime.h"` 命中
   `compat/runtime/nbl_runtime.h`；
2. 用 `compat/weft_nbl_runtime.c` 取代原 `runtime/nbl_runtime.c`；
3. 链接 `-lweft`（并设置 `-Wl,-rpath` 或安装路径解析到 `libweft.so`）。

示例编译命令（在 Weft 仓库根目录，先生成/构建好 `build/libweft.so` 与
`build/libweft-engine.so`）：

```sh
cd /home/wgq/workspace/weft
TMPD=$(mktemp -d)
tests/initial/build_guest.sh tests/compat/guest_shim.c "$TMPD/guest_shim.so"
python3 tests/compat/gen_fixture_shim.py \
  --api tests/compat/fixture_api.json --out "$TMPD/gen"
cc -std=c11 -O2 -Wall -Wextra \
  -Iinclude -Icompat -Itests/compat \
  tests/compat/runner_shim.c "$TMPD/gen/shim_fixture.c" \
  compat/weft_nbl_runtime.c \
  -Lbuild -Wl,-rpath,"$PWD/build" -Wl,--no-as-needed \
  -lweft -ldl -lpthread -lm \
  -o "$TMPD/runner_shim"
WEFT_NBL_LIB_PATH="$TMPD/guest_shim.so" "$TMPD/runner_shim"
rm -rf "$TMPD"
```

真实应用迁移时，将 `tests/compat/runner_shim.c "$TMPD/gen/shim_fixture.c"`
替换为应用的宿主/生成文件，并将 `-Icompat` 指向本仓库 `compat/`；生成的
`libbrowserengine.so` 仍按应用原有方式加载。

### 2.2 运行时环境变量

`compat/weft_nbl_runtime.c` 支持以下可选环境变量（均可缺省）：

| 变量 | 说明 |
| --- | --- |
| `WEFT_NBL_LIB_PATH` / `BE_LIB_PATH` | 要加载的 guest x86_64 `.so`；默认 `<shim 所在目录>/libbrowserengine-x86_64.so` |
| `WEFT_NBL_LIBRARY_PATH` / `NBL_GUEST_LIBRARY_PATH` | guest 动态库搜索路径，传给 `weft_config.library_paths`；默认 `<shim 目录>:<shim 目录>/x86_64:/usr/gnemul/lat-x86_64/...` |
| `WEFT_NBL_DYNAREC` / `BE_NBL_DYNAREC` | `0`=解释器，`1`=dynarec；缺省 `-1` 交给引擎默认 |
| `WEFT_NBL_HOST_SIGNAL` / `BE_NBL_HOST_SIGNAL` | 非 `0` 设置 `host_dispatch_signal=1` |
| `WEFT_NBL_TRACE` | 非 `0` 打开引擎 trace |
| `WEFT_NBL_LOG` / `BE_NBL_LOG` / `BE_DEBUG` | 非 `0` 输出适配层诊断到 stderr |

`nbl_compat` 层同样读取 `WEFT_NBL_LIBRARY_PATH` / `NBL_GUEST_LIBRARY_PATH`、
`WEFT_NBL_DYNAREC` / `BE_NBL_DYNAREC`、`WEFT_NBL_TRACE`；`host_dispatch_signal`
由 `nbl_load(..., bool host_dispatch_signal)` 参数控制。

### 2.3 部署 Weft 引擎

`libweft.so` 从自身 `$ORIGIN` 查找并加载 `libweft-engine.so`。部署时把
`build/libweft.so` 与 `build/libweft-engine.so` 放在同一目录即可；宿主只需按原方式
链接/加载 `libweft.so`。不需要部署 `libnbl.so`、`libbox64-shared.so` 或
`libbox64.so`，也不需要修改宿主 `LD_PRELOAD` / 系统库。

## 3. 签名、变参、回调语义对照

兼容层保留 NBL 0.8.53 已验证的调用语义，同时遵守 Weft 的显式错误契约。

| 主题 | NBL 0.8.53 行为 | Weft 适配层行为 |
| --- | --- | --- |
| 基本签名 | `<ret>F<args>`，`v/B/b/S/s/I/i/L/l/p/f/d/D/H{}/U{}/V/A` | 同一签名语法；由 Weft 签名解析器/ABI 层处理 |
| `D`（`long double`） | 可调用但按 double 舍入，丢失 80-bit 扩展精度 | 按值执行 x86 80-bit x87 ↔ IEEE binary128 转换，保留 64-bit 有效位（例如 `1 + 2^-60` 精确） |
| host→guest `V` / `A` stub | `dlsym_with_signature` / `method_stub` 直接 `guarantee failed` abort | 明确失败：返回 `NULL` + 错误文本（`V` 由静态 libffi closure 限制拒绝；`A`/不支持布局按 Weft 规则返回错误），不 abort |
| `register_hostfunc` | 固定签名宿主函数注册，guest 可按指针或符号名调用 | `weft_register_hostfunc`；同指针/同名冲突返回错误；支持名称解析与原始宿主指针 |
| `register_hostdata` | 数据符号重定位 | `weft_register_hostdata`；仅数据重定位，guest 当函数调用会明确失败 |
| `with_callback` | 变参固定签名尾部 `V`/`A`；`ctx`=最后一个固定参数值 | 相同 `ctx` 语义；`c_signature` **仅允许 `vFpp`**（`vFppp`/其它形式返回错误） |
| `with_callback_arg` | `callback_arg_index` 为固定参数 0-based 索引（尾部 `A`/`V` 不计入）；`ctx`=该参数值 | 相同索引与 `ctx` 语义；同样强制 `c_signature == "vFpp"` |
| 运行时签名 `out_sig` | 期望完整 `<ret>F<args>`（如 `vFppp`）；只给参数部分会错误编组 | 必须为完整 NBL 签名（如 `vFppp` / `iFii`），不能是参数部分或带尾部 `V`；非法输出由 Weft 拒绝，调用安全失败且不调用宿主函数 |
| `A`（va_list）尾部 | guest x86 va_list → 宿主 va_list（标量/指针/浮点） | 相同方向支持标量/指针/提升后的浮点；聚合体与 `long double` 在 va_list 内返回 `WEFT_ERR_UNSUPPORTED` |
| `NULL_TERMINATED` 策略 | 仅支持 `vaargs_type='p'`；`include_terminator=true` 把终止 NULL 作为额外 `p` 传入，`false` 扫描到 NULL 但不传终止符 | 语义一致；非 `'p'` 类型返回错误（不 abort）。C 语言 `va_arg` 直到 NULL 的消费函数必须用 `include_terminator=true`；`false` 仅在宿主按其它方式知道参数个数时使用 |
| 参数省略/错误签名 | 非法签名/策略/c_signature 触发 `guarantee failed` + SIGABRT | 返回 `false`/`NULL` 并设置可读错误文本（`nbl_compat` 用 `weft_nbl_compat_last_error()`；运行时层写入日志/`weft_dlerror`），宿主进程不终止 |
| `unregister_hostfunc` | 注销条目；未定义旧指针行为 | 注销立即移除按名解析可见性并回收 entry/bridge 记录；再次注销返回失败；注销后再次注册可使用新条目；旧 guest 指针/旧 bridge 立即失效，再次调用属调用方 UB |
| 生命周期 | `nbl_unload` 销毁实例 | `nbl_unload` 调 `weft_unload` 清理注册表/bridge/句柄；可再次 `nbl_load`；卸载后旧指针/旧桩立即失效（卸载时不得有并发 guest 调用，旧指针调用属调用方 UB） |

说明：

- `NULL_TERMINATED` 的 `include_terminator=false` 是 NBL 兼容语义而非“自动补 NULL”；
  如果宿主函数自己用 `while ((p = va_arg(ap, void *)) != NULL)` 读取，必须设
  `include_terminator=true`，否则会读到寄存器/栈中的非 NULL 垃圾值。
- `with_callback` 默认 `ctx` 是固定参数中最后一个（`V` 前或 `A` 前）参数的值，
  不是栈帧指针；`with_callback_arg` 按固定参数 0-based 索引选择 `ctx`。
- Weft 的 `register_hostfunc*` 对同一宿主函数指针以不同名字注册会判冲突；一个宿主
  函数需要多个名字时请使用不同的包装函数（与原 API 契约一致）。

## 4. 可选 Nbl 风格兼容层 `compat/nbl_compat/`

如果宿主代码直接持有 `Nbl *` 函数表（而不是走生成 wrapper + `nbl_rt_*`），
可以使用独立的 `compat/nbl_compat` 小模块。它不进入 `libweft.so`，主 API/导出
面不变，按需单独编译链接：

```sh
cd /home/wgq/workspace/weft
cc -std=c11 -O2 -Wall -Wextra -fPIC -shared \
  -Iinclude -Icompat \
  compat/nbl_compat/nbl_compat.c \
  -Lbuild -Wl,-rpath,"$PWD/build" -Wl,--no-as-needed \
  -lweft -ldl -lpthread \
  -o /tmp/libweft-nbl-compat.so
```

测试程序包含 `#include "nbl_compat/nbl_compat.h"` 并链接
`-L/tmp -lweft-nbl-compat` 即可；`tests/compat/test_nbl_shim_swap.sh` 就是这样构建
并验证的。支持的最小入口：

```c
Nbl *n = nbl_load(1, NULL /* nbl_lib_base 未使用 */, false);
if (!n) { /* weft_nbl_compat_last_error() */ }
void *h = n->dlopen("/path/libguest.so", RTLD_NOW);
void *stub = n->dlsym_with_signature(h, "add", "iFii");
/* n->register_hostfunc / register_hostdata / register_hostfunc_with_callback* /
   register_hostfunc_with_vaargs_policy / unregister_hostfunc /
   method_stub / dlclose / dlinfo / dlsym / dlerror / tr_signalhandler */
n->dlclose(h);
nbl_unload(n);
```

兼容层差异与限制：

- **单例**：`Nbl` 结构体本身没有实例参数，兼容层同一时间只允许一个活动实例
  （第二次 `nbl_load` 返回 `NULL` 并报错）；`nbl_unload` 后可重新加载。
- `tr_mode` 仅接受 `1`；`nbl_lib_base` 被忽略（Weft 由自身部署路径定位引擎）。
- `is_tr_handle` 对非 NULL 非伪句柄返回 `true`；`is_tr_symbol` / `is_tr_signal`
  保守返回 `false`；`get_extension` 返回 `NULL`；`tr_signalhandler` 转发给
  `weft_handle_signal` 并将 `WEFT_SIGNAL_HANDLED` 映射为 `true`。
- 错误统一通过 `weft_nbl_compat_last_error()` 或 `nbl->dlerror()` 读取，不 abort。

## 5. 测试与可复现命令

验收命令（自动定位 `WEFT_BUILD_DIR`，默认 `<repo>/build`，不重建 box64，不污染
源目录，临时文件放在 `mktemp` 目录并在退出时清理）：

```sh
cd /home/wgq/workspace/weft
tests/compat/test_nbl_shim_swap.sh
tests/compat/test_nbl_shim_swap.sh --compile
tests/compat/test_nbl_shim_swap.sh --no-fork
tests/compat/test_nbl_shim_swap.sh --tamper   # 负向自检：篡改期望值必须报 FAIL
```

测试覆盖：

- 用生成器生成的 wrapper 形态源码（`nbl_rt_ensure` / `nbl_rt_resolve` /
  `nbl_rt_register_cb`）调用 x86_64 guest：`shim_add`、`shim_hello`、
  `shim_str_dup`/`shim_free_str`、`shim_ld_exact`（80-bit `D` 精度）、
  `shim_make_pair`/`shim_pair_sum`（结构体）、`shim_call_cb`（回调指针）；
- 运行时错误路径：未知符号、非法签名、host→guest `V` 拒绝、非法回调签名、
  NULL 参数、回调重复/冲突、注销后不再调用旧指针、注销后再次注册与新回调可用、
  二次注销返回错误、`nbl_rt_shutdown()` 后重新 `nbl_rt_ensure()`；
- `nbl_compat` Nbl 风格路径：`nbl_load`/`dlopen`/`dlsym_with_signature`/
  `method_stub`/`dlclose`/`nbl_unload`，按名称解析宿主导出函数与 hostdata 读写，
  `with_callback` / `with_callback_arg`（`V` 与 `A`）/ `NULL_TERMINATED`
  `include_terminator` 0/1、非法 `c_signature`/策略/索引错误不 abort、非法运行时
  签名安全失败且不调用宿主、注销后解析可见性移除与重复加载/卸载。

当前实测结果（`tests/compat/test_nbl_shim_swap.sh`）：

```text
[PASS] shim.generated_wrapper
[PASS] shim.runtime_errors
[PASS] shim.callback_unregister_contract
[PASS] shim.shutdown_reload
[PASS] compat.basic_and_symbols
[PASS] compat.vaargs_callbacks
[PASS] compat.bad_runtime_signature
[PASS] compat.errors_no_abort
[PASS] compat.repeat_load_unload
```

`--tamper` 输出 `[FAIL] shim.generated_wrapper: shim_add expected 6` 并返回 0
（脚本确认已检测到篡改）；`--compile` 输出 `[PASS] compat.compile`。

## 6. 许可证与边界约束

- 不复制、不链接、不分发龙芯 NBL SDK 二进制（`libnbl.so`、
  `libbox64-shared.so` 及其修改版）；`compat/` 与测试仅包含独立编写的头文件与
  实现，不把 NBL 头文件作为构建时依赖。
- Weft 引擎基于 box64（MIT）；box64 的版权与许可声明保留在仓库根目录
  `THIRD-PARTY-NOTICES.txt` 及 `third_party/box64` 子模块内，分发 `libweft.so` /
  `libweft-engine.so` 时需一并保留。
- `libweft.so` 运行时使用系统 libffi（MIT-like，不随仓库再分发），部署环境需有
  系统 libffi 3.4.x。
- Weft 与 guest 共享进程地址空间，不是恶意代码安全沙箱；guest 分配的指针
  （如 `FreeStr`）必须由对应 guest 分配器释放。

## 7. 已知限制与注意项

- 生成式 wrapper 会把 `nbl_rt_resolve` 结果缓存在函数内静态变量中；正常运行期
  间应保持 `nbl_rt_ensure()` 上下文存活。`nbl_rt_shutdown()` 是测试/生命周期
  辅助扩展，卸载后旧 wrapper 缓存桩立即失效（再次调用属调用方 UB），且不会自动
  重新解析，因此不要在生成的 wrapper 仍被调用时关闭运行时；需要重载时由宿主
  丢弃旧 wrapper 或直接重新调用 `nbl_rt_resolve`。
- `nbl_compat` 的 `unregister_hostfunc` 按 entry 匹配（`name` 仅作诊断/匹配提示），
  与 NBL 文档一致；已注销桥的旧指针立即失效，再次调用属调用方 UB，不作为安全
  失败契约。
- 调用 `weft_unload`/`nbl_unload` 时必须保证没有并发 guest 调用或回调正在执行；
  这是 Weft 的卸载契约。
- `D` 标量已保留 80-bit 数值精度；含 `long double` 的聚合体在宿主调用桩/va_list
  转换路径仍按 Weft 公开限制返回 `WEFT_ERR_UNSUPPORTED`，不做位拷贝。
