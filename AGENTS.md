# AGENTS.md — CrystalNet AI 开发约束

> 本文件是所有 AI 编程助手（CodeBuddy / Cursor / Copilot / Codex / Claude Code 等）在本仓库工作时**必须无条件遵守**的约束。任何涉及 `kernel/` 目录的开发，以及在其他模块中引用 kernel 组件时，一律以本文件为准。约束均来自现有代码实证，新代码必须与存量代码风格保持一致。

## 0. 项目速览

- CrystalNet 是 C++ 跨平台（Windows + Linux）网络框架，`kernel/` 是最底层核心库，CenterServer/Gateway/service/testsuit 等上层模块均依赖它。
- kernel 目录约定（`kernel/README.md`）：头文件在 `kernel/include/`，实现在 `kernel/source/`，公共宏/类型在 `kernel/include/kernel/common/`，全部组件在 `kernel/include/kernel/comp/`。

---

### 0.1 设计优先、简单性与低耦合（硬性约束）

- **出问题时必须优先从设计下手，通过边界、生命周期和调用顺序优雅规避问题**；不得先通过增加分散状态、计数器、锁或跨模块补丁把问题复杂化。简单、可解释、可维护的方案优先。
- **高内聚、低耦合，局部问题局部修复**。组件自己的问题应在组件内部形成单一闭环，禁止为了单个 HTTP/业务问题把状态分散侵入 `LibSession`、`LibPacket`、通用 Poller 或其他无关模块。
- 涉及 kernel 通用状态机、收发/连接/关闭语义、公共基类或非目标业务共享代码时，**必须先提出设计并与用户讨论，得到确认后才能修改**。不能用连续叠加补丁代替设计，也不能以“测试已通过”为理由扩大改动面。
- 评估改动必须覆盖非目标业务的兼容性；默认行为、宏开关和性能路径不得因局部需求被无意改变。通用代码无法做到行为完全隔离时，优先选择上层设计规避。
- Windows 验证不能替代 Linux 验证。涉及公共网络路径的改动，必须在 Windows + Linux 分别构建和运行相关回归后，才允许声称跨平台正确。

### 0.1.1 致命缺陷与崩溃处理（硬性约束）

- 遇到进程崩溃、UAF、双重释放、死锁、内存破坏或测试异常退出，必须优先查明根因，结合转储、崩溃栈、对象所有权、线程归属和事件顺序形成可解释的证据链。禁止归因为“偶发”“环境问题”后继续开发，也禁止用后续转绿覆盖或淡化已经发生的崩溃。
- 发现致命缺陷后必须及时向用户反馈：当前证据、触发条件、影响范围、拟修复方案及风险。不得等到最终汇报才披露，不得仅因缺陷位于非目标模块或公共代码就静默跳过。
- 根因未解释前不得声称任务完成或系统稳定；连续回归通过不能抵消一次未解释崩溃。确认属于既有缺陷且不在本次修复范围时，也必须明确标注并交由用户决定处理方式。
- 修复风险较高、改动范围较大，或涉及通用网络状态机及非目标业务共享路径而无法安全完成时，必须暂停相关修改并及时说明，不得盲目扩大改动、连续叠加补丁或带病收尾。需要先提出设计和回归方案并获得用户确认。

### 0.3 接口单一职责（硬性约束）

- **每个接口必须遵循单一职责，名称必须准确反映其唯一行为。**禁止把关闭、等待、计时、重试、隐式调度或其他编排藏在一个名称简单的接口里。
- 生命周期接口尤其严格：`Release()` 只负责释放对象；`Shutdown()` 只承担其明确约定的关闭动作；等待、分阶段关闭及最终释放必须由调用方按明确顺序显式执行，不能通过隐藏协程、延迟任务或兜底流程吞掉这些步骤。
- 发现接口职责混杂时，优先删除隐藏行为并调整调用方，不得为兼容错误用法继续叠加状态。新增接口必须同时审查命名、调用方心智成本及是否让使用方式与直观语义一致。

### 0.2 高性能与实现质量（硬性约束）

- 写代码时必须反复审查性能影响，尤其是 kernel、网络收发、解析/序列化、内存和协程调度等底层热路径；不能等出现明显性能事故后才考虑。提交前主动检查分配/释放、内存复制、容器扩容、算法复杂度、锁与原子竞争、系统调用、线程切换和缓存热点。
- **Lambda 捕获（硬性约束）**：禁止使用 `[&]`、`[=]` 以及任何隐式默认捕获形式（如 `[&, x]`、`[=, &x]`）；必须根据实际使用到的变量逐项显式列出捕获列表（如 `[this, &state, value]`）。逐项判断按值/引用/移动捕获的成本、生命周期与线程归属，禁止因捕获便利而引入隐性复制、额外引用计数或悬垂引用。写代码必须考虑高质量、高性能，禁止写出笼统捕获、垃圾代码。
- 修改后先自行推演高频路径和极端输入，再通过编译、回归及必要的 profile/基准验证。性能优化必须有可读性和实证依据，禁止无意义分层、多余对象和无意识的重复工作。

---

## 1. 架构红线

### 1.1 目录结构

- 头文件一律放 `kernel/include/kernel/`，实现文件（.cpp/.cc/.cxx）一律放 `kernel/source/`。禁止在 include 目录新增 .cpp，禁止在 source 目录新增对外头文件。
- `kernel/include/kernel/common/`：只放基本宏定义、基本函数、基本类型定义（如 `BaseMacro.h`、`BaseType.h`、`status.h`、`func.h`）。公共宏/类型只能放 common/，禁止在组件内定义全局通用宏。
- `kernel/include/kernel/comp/`：所有组件的目录。**新增组件必须在 `comp/` 下建独立子目录**（如 `comp/MyComp/`）并提供聚合入口头文件；禁止塞进既有组件目录或在 comp/ 根目录散放。
- 现有拼写以代码库为准，引用时不得"纠正"：`comp/Pipline/`（非 Pipeline）、`MemoryAlloctor`（非 Allocator）、`comp/memory/`、`comp/thread/`、`comp/params/`（小写目录）。

### 1.2 导出宏（KERNEL_EXPORT）

- **所有需要导出给外部模块使用的类、函数、全局变量必须带 `KERNEL_EXPORT`**，机制见 `kernel/include/kernel/kernel_export.h`。
- 类导出写法：`class KERNEL_EXPORT LibTimer { ... };`；导出全局变量用 `KERNEL_EXTERN_DEFINE` 声明。
- 外部模块定义 `CRYSTAL_NET_IMPORT_KERNEL_LIB` 导入符号；静态库场景定义 `CRYSTAL_NET_STATIC_KERNEL_LIB`。
- ❌ 禁止给仅库内使用的实现类加 `KERNEL_EXPORT`；❌ 禁止绕过导出宏直接写 `_declspec(dllexport)`。

### 1.3 依赖方向

- **kernel 是最底层基础库，严禁反向依赖任何上层业务模块**：CenterServer、Gateway、client、service、service_common、testsuit、XProject、OptionComponent 等。
- kernel 只允许依赖：`3rd/` 下的第三方库、系统库、C++ 标准库。
- 上层需要 kernel 不具备的能力时：能力下沉为 kernel 通用组件，或在业务层实现，**禁止在 kernel 内 #include 业务模块头文件**。

### 1.4 命名空间（红线）

宏定义见 `kernel/include/kernel/common/BaseMacro.h`，实际命名空间为 `::CRYSTAL_NET::kernel`。

- **kernel 内所有类、函数、枚举的定义必须包裹在 `KERNEL_BEGIN` / `KERNEL_END` 中**（头文件和源文件都要）。
- **在命名空间之外使用 kernel 组件时，必须显式带 `KERNEL_NS::` 前缀**，如 `KERNEL_NS::LibTimer`、`KERNEL_NS::SmartPtr<KERNEL_NS::LibThread>`。
- ❌ 禁止 `using namespace KERNEL_NS;` / `using namespace CRYSTAL_NET::kernel;`
- ❌ 禁止在 kernel 头文件中用裸 `namespace xxx { }` 替代宏。

```cpp
// ✅ kernel 头文件中
KERNEL_BEGIN

class KERNEL_EXPORT MyComp : public CompObject
{
};

KERNEL_END

// ✅ 外部模块使用
KERNEL_NS::LibTimer *timer = KERNEL_NS::LibTimer::NewThreadLocal_LibTimer();

// ❌ 裸写无命名空间
LibTimer *timer = ...;

// ❌ using namespace
using namespace KERNEL_NS;
```

### 1.5 日志（红线）

- **日志输出只允许使用 `CLOG_XXX` 系列宏**，定义于 `kernel/include/kernel/comp/Log/LogMacro.h`，包含聚合头文件 `<kernel/comp/Log/log.h>` 即可使用。
- ❌ 禁止使用 `printf`、`std::cout`、`std::cerr`、`OutputDebugString`、`CRYSTAL_TRACE` 输出业务日志。
- 类成员函数内用 `CLOG_INFO(fmt, ...)`（自动以 this 类名做 tag）；静态/全局函数用 `CLOG_INFO_GLOBAL(ClassName, fmt, ...)`。

```cpp
// ✅
CLOG_ERROR("on host init fail:%s, st:%d", GetObjName().c_str(), st);
CLOG_INFO_GLOBAL(ConfigExporter, "init finish.");

// ❌
printf("init fail %d\n", st);
std::cout << "init fail" << std::endl;
```

### 1.6 include 路径

- kernel 库内部 include **统一使用尖括号全路径**：`#include <kernel/comp/Timer/Timer.h>`。
- ❌ 禁止相对路径（`#include "../Timer/Timer.h"`）。
- ⚠️ include 路径**大小写敏感**（Linux 构建）：目录是 `Log/`、`memory/`、`thread/`，写错大小写会导致 Linux 编译失败。

### 1.7 跨平台

- kernel 必须保持 **Windows + Linux 跨平台**：平台相关代码用平台宏隔离（`_WIN32` / `CRYSTAL_TARGET_PLATFORM_WINDOWS`），禁止在公共路径直接调用单平台 API。
- 新增第三方依赖必须放 `3rd/` 目录并提供 Windows(.lib) 与 Linux(.a) 双平台产物。

---

## 2. 编码规范

### 2.1 文件头模板

每个头文件/源文件必须包含统一 MIT License 注释块（含 Date/Author/Description 字段，与现有文件一致），头文件**同时使用 include guard 与 `#pragma once`**：

```cpp
/*!
 * MIT License
 * ...（与现有文件一致的完整许可证文本）
 *
 * Date: 2026-09-24 10:00:00
 * Author: xxx
 * Description: 一句话说明本文件用途
*/

#ifndef __CRYSTAL_NET_KERNEL_INCLUDE_KERNEL_COMP_MYCOMP_MY_COMP_H__
#define __CRYSTAL_NET_KERNEL_INCLUDE_KERNEL_COMP_MYCOMP_MY_COMP_H__

#pragma once

#include <kernel/kernel_export.h>

KERNEL_BEGIN

class KERNEL_EXPORT MyComp
{
};

KERNEL_END

#endif
```

- include guard 命名：`__CRYSTAL_NET_KERNEL_INCLUDE_KERNEL_<路径大写_下划线分隔>_H__`，与文件相对 `include/` 的路径一一对应。
- ❌ 禁止只写 `#pragma once` 不写 guard，或反之。

### 2.2 命名约定

| 对象 | 约定 | 示例 |
|------|------|------|
| 基础库类 | `Lib` 前缀，PascalCase | `LibString`、`LibTimer`、`LibThread`、`LibLog` |
| 接口类 | `I` 前缀 | `IObject`、`ILog`、`ITask`、`IPollerMgr` |
| 文件名 | 与主类同名、大写开头 | `SpinLock.h` ↔ `class SpinLock` |
| 成员变量 | `_` 前缀 | `_ptr`、`_ref`、`_errCode` |
| 私有/保护方法 | `_` 前缀 | `_OnCreated()`、`_InitMemRange()` |
| 宏 | `KERNEL_` / `CRYSTAL_` 前缀（对象池宏除外） | `KERNEL_EXPORT`、`CRYSTAL_DELETE`、`POOL_CREATE_OBJ_DEFAULT` |
| 枚举 | PascalCase，`: Int32` 指定底层类型 | `enum StatusEnum : Int32` |

### 2.2.1 接口类与对象池（唯一允许的例外）

- 接口类默认只声明纯虚接口与极少量内联转发，不得携带业务实现。
- **唯一例外**：具体实现类以 `POOL_CREATE_OBJ_DEFAULT_P1/P2/P3/P4(接口类, 实现类)` 池化派生时，接口类**必须**挂对应的 `POOL_CREATE_OBJ_DEFAULT*` 宏。
- 原因：派生宏会展开出 `this->ObjPoolCollect_<接口类>(collector)` 与 `this->ObjPoolCollectThreadLocal_<接口类>(collector)`（见 `kernel/include/kernel/comp/memory/Defs/Defs.h` 的 `*_ADD_PARANT`），这两个函数只由父类自己的池化宏生成；缺失即编译失败，对象池统计/自检链也会断。
- 抽象接口挂池化宏不会实例化抽象类（`New_/NewThreadLocal_<接口类>` 是模板，未被调用就不实例化），因此是安全的；但**禁止**对抽象接口调用 `New_/NewThreadLocal_<接口名>`，创建一律走工厂 + 实现类的 `NewByAdapter_实现类`。
- 参考实现：`OptionComponent/OptionComp/Http/Interface/IHttpClient.h` 的 `POOL_CREATE_OBJ_DEFAULT(IHttpClient)` ↔ `Impl/HttpClient.h` 的 `POOL_CREATE_OBJ_DEFAULT_P1(IHttpClient, HttpClient)`；`IHttpServer`/`HttpServer` 同理（池化链：`IObject` → `CompObject` → `CompHostObject` → `IHttpServer` → `HttpServer`）。

### 2.2.2 注释与关键原理（硬性要求）

- 代码必须有**充足且有效的注释**，不能只写类名、函数名复述或逐行翻译语句。公共接口、核心类型、关键算法必须让维护者无需阅读全部实现即可理解“做什么、为什么这样做”。
- **每个类/结构体、每个数据成员、每个成员函数和每个自由函数都必须有注释（硬性约束）**。新增和修改代码必须在提交前立即满足，不允许以“内部类型”“私有成员”“简单 getter/setter”或“代码自解释”为理由省略；存量被修改区域同步补齐。简洁注释可以只有一句，但必须表达职责、行为或约束，禁止仅把名称换一种写法。
- 类型/核心数据结构及其数据成员应说明职责、关键不变量、所属线程及生命周期；涉及所有权转移、引用计数、跨线程共享、异步回调、对象池回收时，必须写清创建者、持有者、释放者和安全释放时点。裸指针、容器、句柄尤其要注明是否拥有对象、由谁释放以及何时可安全访问。
- 函数注释必须说明实际行为、副作用、线程归属和调用时机，并**逐项列出全部参数、返回值及模板参数**：参数使用 `@param(名称)`，返回值使用 `@return(...)`，模板类型/非类型参数使用 `@tparam 名称`。每个参数须说明用途、有效输入、所有权/生命周期（若适用）及输入输出方向；返回值须说明成功、失败、空指针/边界值和释放责任。`void` 函数可省略 `@return`，无参函数必须保留行为注释；重载需说明差异，不能只复制名称。协程函数另须写明 `co_await` 要求及等待完成代表的含义。
- 模板参数必须说明允许的类型或取值约束、所需接口能力、是否复制/引用/移动对象、性能和生命周期要求；参数包（如 `Args &&...args`）也需说明展开参数的用途和转发语义。简单函数允许一句有效注释，但不能只复述函数名。
- **包含多阶段、分支、异步等待、状态迁移或资源清理的方法，必须在函数体内按实际执行顺序注释步骤**（如“1. 校验并定位 Poller”“2. 构造报文并移交所有权”“3. 提交异步发送”）。每一步都要说明“做什么”和“为什么这样做”，不得只在函数声明处写一句总述后直接堆放实现；算法原理、关键数据结构、输入输出不变量及步骤之间的依赖关系必须可解释。
- 复杂算法必须注释关键原理、执行顺序、失败回滚、边界条件和溢出/并发防护。例如原子预算要写清两级预留顺序、CAS 失败重试、为何用减法防溢出、释放如何保持账目一致；内存序、锁、协程恢复等不能靠读者猜。有显著算法或分配成本时还应说明时间/空间复杂度、复制次数和优化依据。
- 非显然的性能取舍、兼容性限制、平台差异、暂不支持的协议行为也应注释或写入对应文档。关键路径不得以“代码自解释”为由省略设计说明。纯访问器等无处理步骤的函数可用一句职责注释，不得为逐行翻译而制造废话。

函数注释统一采用以下结构（可酌情增加线程、所有权和错误说明）：

```cpp
/*
 * 读取当前报文负载, 由协议栈统一推进输入流读位置
 * @tparam StreamType 输入流类型, 需支持 GetReadableSize/GetReadBegin, 调用方负责其生命周期
 * @param stream 输入流, 仅读取数据, 本函数不释放也不推进读位置
 * @return true 表示当前负载已接受; false 表示读取或内容校验失败
 */
```

模板函数同时列出 `@tparam` 与 `@param`，不能只写“模板参数同上”或“参数意义见其他函数”。Lambda 也应按实际复杂度注释捕获对象的所有权、线程归属和悬垂风险，禁止用隐式默认捕获替代生命周期说明。

### 2.2.3 协程调用规则（硬性要求）

- **所有协程函数返回的 `CoTask`/协程任务必须通过 `co_await` 驱动，禁止丢弃任务、绕过调度或擅自即发即弃。**不加 `co_await` 属于调用方使用错误，由调用方承担任务未执行、超时未生效及资源生命周期方面的后果。
- 新增协程接口必须在函数注释中明确“必须 `co_await`”；`Request`、`AddListen` 等现有接口及其文档同样遵守。不得为了容忍调用方不启动任务而擅自增加隐式执行、后台接管或额外调度语义。
- 确实需要“发出后不等待结果”时，仍须先用 `co_await` 驱动到完成后再忽略结果；不得直接丢弃协程对象。接口实现应审查惰性启动、等待器注册和任务销毁路径，不能破坏这一调用约定。

### 2.2.4 定时器超时回调内删除（项目约定）

- 定时器的超时 callback 如果需要删除定时器，应当在超时回调的**最后一步**删除；删除定时器后不得再有任何逻辑代码，也不得再访问该定时器、其 handler 或已随定时器销毁的状态。
- 满足上述顺序时，在超时 callback 末尾删除定时器是本项目认可的安全模式，不得仅因“在 callback 内删除”就判定为缺陷。
- 如果删除后仍需执行其他逻辑，应先完成这些逻辑再删除；无法在同一 callback 内保证该顺序时，才把删除投递到后续 Poller 事件执行。

### 2.3 错误码

- **函数通过 `Int32` 返回值报告错误**，返回值为 `kernel/include/kernel/common/status.h` 中 `Status::StatusEnum` 的常量（`Status::Success = 0` 成功，其余为错误码）。
- 接口注释注明：`// 返回: Status::Success成功, 其他为错误码`。
- 新增错误码：在 `status.h` 对应数值段内追加（通用段 `[-1, 499]`，框架层截止 `FrameStatusEnd = 65535`），禁止与现有值冲突。
- ❌ **业务/组件/网络层禁止抛 C++ 异常**（存量 throw 仅限 Lua 绑定、内存分配器、协程等基础设施内部），错误一律走 Status 码 + `IObject::_errCode`。

```cpp
// ✅
Int32 MyComp::Connect()
{
    if(!_inited)
        return Status::NotInit;
    return Status::Success;
}

// ❌
throw std::runtime_error("not init");
```

### 2.4 日志宏用法细则（CLOG_XXX）

所有宏为 **printf 风格 fmt + 可变参数**，自带级别开关判断：

| 场景 | 宏 | 示例 |
|------|----|------|
| 类成员函数内（自动以 this 类名做 tag） | `CLOG_DEBUG/INFO/WARN/ERROR(fmt, ...)` | `CLOG_ERROR("created fail st:%d", st);` |
| 静态/全局函数内（首参显式给 tag 类名） | `CLOG_XXX_GLOBAL(ClassName, fmt, ...)` | `CLOG_ERROR_GLOBAL(ConfigExporter, "init fail err:%d", err);` |
| 致命错误 | `CLOG_CRASH(fmt, ...)` | 进程无法继续时 |
| 网络收发类 | `CLOG_NET_DEBUG/INFO/WARN/ERROR/TRACE` | 网络层专用 |
| 系统/监控/链路 | `CLOG_SYS` / `CLOG_MONITOR` / `CLOG_TRACE` | 按场景选用 |
| SQL 相关 | `CLOG_FAIL_SQL` / `CLOG_DUMP_SQL` | 存储层 |

- 字符串参数统一用 `LibString::c_str()` 取出后传 `%s`。
- **错误路径必须可追踪**：函数发生错误并返回非 `Status::Success` 或其他失败结果时，必须根据当前函数掌握的信息输出必要日志，禁止静默失败。日志应包含失败操作、关键上下文（如 session/request/connect ID）及 `errCode`，确保线上能够定位问题；底层已经完整记录相同错误时，上层不得机械重复刷屏，但跨层调用和业务边界必须补足自身上下文。
- 按实际情况选择日志级别：
  - `ERROR`：当前操作失败且无法继续、状态不一致、资源/生命周期破坏或其他需要立即关注的异常。
  - `WARN`：可恢复错误、预期内的外部失败、超时、拒绝连接/请求、资源限制及对端异常等需要关注但不必按系统故障处理的情况。
  - `INFO`：初始化、启动、停止、监听、重要配置和关键正常状态迁移等生命周期信息，禁止用 `INFO` 代替错误日志。
  - `DEBUG`：详细分支、参数、重试和诊断信息。**线上通常不会开启 DEBUG，真实错误不得只记录 DEBUG，否则线上将无法追踪。**
- **网络线程及网络收发/连接/TLS/协议栈路径使用 `CLOG_NET_DEBUG/INFO/WARN/ERROR`**；路由 handler、业务编排及普通组件业务逻辑使用 `CLOG_DEBUG/INFO/WARN/ERROR`。静态/全局函数继续使用对应的 `_GLOBAL` 形式，不得因为图方便混用网络与业务日志宏。

### 2.5 既有设施优先复用

**禁止重复造轮子**（组件详单见第 5 节索引）：

| 需求 | 使用 | 禁止使用 |
|------|------|----------|
| 字符串 | `LibString`（`<kernel/comp/LibString.h>`） | 接口/成员中直接用 `std::string` |
| 智能指针 | `SmartPtr<T>`（单线程）、`AutoDel`（RAII 守卫） | 随意引入 `std::shared_ptr` 跨线程语义 |
| 单例 | `Singleton<T>::GetInstance()` | 手写全局静态对象 |
| 委托/回调 | `IDelegate` / `LibDelegate` / `Delegate` | 裸函数指针散播 |
| 拷贝控制 | `DISABLE_COPY_ASSIGN_MOVE` 宏或 `= delete` | 默认拷贝语义泄漏 |
| 释放 | `CRYSTAL_DELETE` / `CRYSTAL_DELETE_SAFE` / `CRYSTAL_RELEASE_SAFE` | 裸 `delete` 后不置空 |
| 分支预测 | `LIKELY(x)` / `UNLIKELY(x)` | `__builtin_expect` 直写 |
| 强制/禁用内联 | `ALWAYS_INLINE` / `FORBID_INLINE` | 平台相关 attribute 直写 |
| 对象实例与内存分配 | 新增类型一律对象池（见第 3.1 节）；原始内存用 `KERNEL_ALLOC_MEMORY_TL/MT` | 直接 `new/delete`、`CRYSTAL_NEW/CRYSTAL_DELETE` 创建新增类型实例 |
| 临时/收发/编解码缓冲区 | 优先用池化对象 `LibStream<_Build::TL/MT>`（`NewThreadLocal_LibStream()` + `Init()`，用完 `Release()` 回池）；或用 `KERNEL_ALLOC_MEMORY_TL/MT` 分配后由 `SmartPtr<..., AutoDelMethods::CustomDelete>` 自动回收 | 用 `LibString` / `std::string` / `std::vector` / `new[]` 承载固定大小或高频二进制缓冲区 |

---

## 3. 内存管理

涉及内存分配、对象创建/销毁、智能指针、内存池开发时必读。内存池设计细节（GC 机制、中央收集器）见 `kernel/include/kernel/comp/memory/ReadMe.md`。

### 3.1 分配方式选择（按优先级）

| 场景 | 使用 | 定义位置 |
|------|------|----------|
| 高频/线程内小块内存 | `KERNEL_ALLOC_MEMORY_TL(sz)` / `KERNEL_FREE_MEMORY_TL(ptr)`（线程本地池） | `kernel/common/func.h` |
| 跨线程共享内存 | `KERNEL_ALLOC_MEMORY_MT(sz)` / `KERNEL_FREE_MEMORY_MT(ptr)`（全局池） | `kernel/common/func.h` |
| 池化对象（类声明内） | `POOL_CREATE_OBJ_DEFAULT(ObjType)` / `POOL_CREATE_OBJ_P1~P4(...)` | `kernel/comp/memory/ObjPoolMacro.h` |
| 池化对象创建/销毁 | `OBJ_POOL_NEW(ObjType, BuildType, ...)` / `OBJ_POOL_DEL(ObjType, BuildType, ptr)` | `kernel/comp/memory/MemoryAssist.h` |
| 普通堆对象（仅限存量代码或用户明确批准的例外） | `CRYSTAL_NEW(type)` / `CRYSTAL_DELETE(ptr)` / `CRYSTAL_DELETE_SAFE(ptr)` | `kernel/common/macro.h` |

- **新增动态创建的 C++ 类型实例一律池化（硬性约束）**：组件、内部实现类、请求/Session 状态、辅助 `class/struct`、引用计数控制块、跨线程共享控制块均不例外。类声明必须挂 `POOL_CREATE_OBJ_DEFAULT*` / `POOL_CREATE_OBJ_P1~P4*`，创建与销毁必须使用对象池生成的配对方法（如 `NewThreadLocal_MyType()` / `DeleteThreadLocal_MyType(ptr)`）。
- 禁止以“内部类型”“不导出”“低频分配”“只是控制块”“工厂内部使用”为理由直接 `new/delete`、`CRYSTAL_NEW/CRYSTAL_DELETE`、`malloc/free` 或改用 `std::shared_ptr/std::make_shared` 绕开对象池。确需例外必须先获得用户明确批准。
- 带自定义引用计数的池化对象，最后一个引用释放时同样调用对应 `DeleteThreadLocal_类型` / `Delete_类型`，不得在 `Release()` 内退化为 `CRYSTAL_DELETE(this)`。
- **缓冲区优先池化（硬性约束）**：固定大小或高频使用的收发、TLS、压缩、编解码等二进制缓冲区，**优先使用池化对象 `LibStream<_Build::TL/MT>`**（内部 buffer 由内存池分配，`Release()` 回池，下次复用从池中取，成本远低于堆分配）；确实无法使用 `LibStream` 时，使用 `KERNEL_ALLOC_MEMORY_TL/MT` 创建池化缓冲区，并配合 `SmartPtr<..., AutoDelMethods::CustomDelete>`（或 `AutoDel`）在闭包中调用配套 `KERNEL_FREE_MEMORY_TL/MT` 自动回收。禁止用 `LibString`（字符串语义，底层为堆分配的 `std::string`）、`std::string`、`std::vector` 或 `new[]` 充当这类缓冲区，即使作为成员缓存复用也不允许。`LibString` 仅用于字符串/文本/协议字段语义，不得拿来替代池化二进制缓冲。

```cpp
// ✅ 类声明池化（参考 kernel/comp/Timer/LibTimer.h）
class KERNEL_EXPORT LibTimer
{
    POOL_CREATE_OBJ_DEFAULT(LibTimer);
};

// ✅ 池化 Stream 缓冲区(内部 buffer 走内存池, 用完 Release 回池)
KERNEL_NS::SmartPtr<KERNEL_NS::LibStream<KERNEL_NS::_Build::TL>, KERNEL_NS::AutoDelMethods::Release> buf =
    KERNEL_NS::LibStream<KERNEL_NS::_Build::TL>::NewThreadLocal_LibStream();
buf->Init(16 * 1024);

// ✅ 无法用 LibStream 时: TL 池化缓冲 + SmartPtr 自动回收
KERNEL_NS::SmartPtr<Byte8, KERNEL_NS::AutoDelMethods::CustomDelete> raw(
    reinterpret_cast<Byte8 *>(KERNEL_ALLOC_MEMORY_TL(1024)));
raw.SetClosureDelegate([](void *p)
{
    KERNEL_FREE_MEMORY_TL(p);
});

// ❌ 高频路径裸分配
char *buf = new char[1024];

// ❌ 用 LibString/std::vector 充当固定大小二进制缓冲
LibString tlsScratch;
tlsScratch.resize(16 * 1024);
```

### 3.2 SmartPtr 使用限制（重要陷阱）

定义于 `kernel/include/kernel/comp/SmartPtr.h`：

1. **引用计数线程不安全**：`SmartPtr<T>` 只能在单线程内使用，禁止跨线程传递/并发操作。
2. **循环依赖死循环陷阱**：SmartPtr 的引用计数本身用内存池分配（`KERNEL_ALLOC_MEMORY_TL`），**用 SmartPtr 包装内存池/对象池对象会导致创建依赖内存池、取池对象又创建 SmartPtr 的死循环**，必须避免。
3. `pop()` 弹出所有权：仅当引用计数为 1 时才能弹出成功，否则返回 `NULL` 并打日志。
4. `AutoDel`（闭包守卫）不可拷贝/赋值/转移，要转移必须 `pop()`。

### 3.3 内存池 GC 与性能要点

- 内存池由 `MemoryBuffer`（内存块）→ `MemoryAlloctor`（分配器）→ `MemoryPool` 三层组成；buffer 用光后触发 `NewBuffer`。
- **避免频繁触发 NewBuffer**：预判大量分配需求时预先创建若干 `MemoryBuffer`（不触发 NewBuffer 时分配性能约为系统的 5 倍）。
- buffer GC：使用计数归零后按 flag 移位周期回收，越大的 block 生命周期越短；不希望被 GC 可在分配时 `flag |= 1`。
- 跨线程释放：block 由非创建线程释放时走**中央收集器**定时归并；线程退出时若仍有 block 被持有会死等，超 5 分钟打印 `CRYSTAL_TRACE` 告警——**严禁在线程退出前泄漏该线程分配的内存块**。

### 3.4 常见错误

- ❌ 混用分配/释放宏（`KERNEL_ALLOC_MEMORY_TL` 配 `delete`）。
- ❌ 跨线程使用 `SmartPtr`。
- ❌ `SmartPtr` 包装 `MemoryPool`/`MemoryAlloctor`/`ObjPool` 对象。
- ❌ 用 `std::shared_ptr`/`std::unique_ptr` 管理池化对象。
- ❌ 线程退出前未释放持有的 TL 内存块。

---

## 4. 组件（ECS）开发

新增组件、继承组件基类、开发宿主对象时必读。完整设计文档见 `kernel/include/kernel/comp/CompObject/README.md`。

### 4.1 四个核心对象

| 对象 | 角色 | 头文件 |
|------|------|--------|
| `IObject` | 所有组成 ECS 系统对象的基类（id、生命周期标志、`_errCode`） | `kernel/comp/CompObject/IObject.h` |
| `CompObject` | 组件对象基类（所有接口可缺省，需要时重写） | `kernel/comp/CompObject/CompObject.h` |
| `CompHostObject` | 宿主组件对象（持有并管理一组组件） | `kernel/comp/CompObject/CompHostObject.h` |
| `CompFactory` | 对外提供的组件工厂 | 同目录 |

### 4.2 生命周期

`IObject` 维护原子标志：`_isCreated` → `_isInited` → `_isStarted` →（运行）→ `_isWillClose` → `_isClose`，就绪标志 `_isReady`。对应可重写钩子（返回 `Int32`，默认 `Status::Success`）：`_OnCreated()` / `_OnInit()` / `_OnStart()` 及关闭阶段钩子。

- **必须实现 `virtual void Release() = 0;`**。
- 钩子返回非 `Status::Success` 会中断流程并记录到 `_errCode`；失败时必须同时打 `CLOG_ERROR`。
- **`DefaultMaskReady(bool)` 默认在 start/WillClose 时调用**：内部有线程的组件**必须重写该接口**，改为线程真正就绪后再标记 ready。

### 4.3 开发新组件（继承 CompObject）

```cpp
// ✅ kernel/include/kernel/comp/MyComp/MyComp.h
KERNEL_BEGIN

class KERNEL_EXPORT MyComp : public CompObject
{
    POOL_CREATE_OBJ_DEFAULT(MyComp);

public:
    virtual void Release() override;

protected:
    Int32 _OnInit() override;      // 需要时才重写
    Int32 _OnStart() override;
};

KERNEL_END
```

- 错误通过返回值（`Status::` 码）上报；❌ 禁止抛异常。
- 高频对象用 `POOL_CREATE_OBJ_DEFAULT` 池化（见第 3 节）。

### 4.4 开发宿主对象（继承 CompHostObject）

**两个纯虚接口必须重写**：

```cpp
virtual void OnRegisterComps() = 0;   // 注册本宿主持有的组件
virtual Int32 _OnHostInit() = 0;      // 创建组件之前对宿主自身初始化
```

- 通过 `GetComp<ICompXxx>()` **按接口类**获取组件（依赖接口而非实现）：

```cpp
// ✅
auto *log = GetComp<ILog>();

// ❌ 依赖具体实现类
auto *log = GetComp<LibLog>();
```

- ⚠️ **宿主循环依赖死循环**：HostC 持有 HostA 且 HostA 持有 HostC 会导致注册死循环，内部仅有运行时检测，**设计上必须避免**，宿主间依赖保持单向。
- 禁止直接访问宿主内部的 `_comps` 等容器，统一走 `GetComp<接口类>()`。

### 4.5 常见错误

- ❌ 继承 `CompObject` 不实现 `Release()`。
- ❌ 继承 `CompHostObject` 不重写 `OnRegisterComps()` / `_OnHostInit()`。
- ❌ 内部有线程的组件不重写 `DefaultMaskReady`。
- ❌ 生命周期钩子里抛异常或不返回 Status 码。
- ❌ 宿主间相互持有造成循环注册。

---

## 5. 现有组件索引（开发前先查，禁止重复实现已有能力）

路径前缀均为 `kernel/include/kernel/comp/`；框架总入口为 `comp/comp.h`。

### 框架与应用层

| 组件 | 用途 | 入口头文件 |
|------|------|-----------|
| App | 应用框架基类（IApplication 生命周期、启动选项） | `App/app.h`、`App/IApplication.h` |
| Service | 服务代理框架（IServiceProxy 及工厂） | `Service/Service.h`、`Service/IServiceProxy.h` |
| CompObject | 组件对象模型（框架核心） | `CompObject/CompObject.h`（README: `CompObject/README.md`） |
| ShareLibraryLoader | 动态库（dll/so）加载器 | `ShareLibraryLoader/ShareLibraryLoader.h` |
| Config | 内核配置（KernelConfig 全局配置项） | `Config/Config.h`、`Config/KernelConfig.h` |
| params | 启动参数解析/参数处理器 | `params/params.h` |
| Lua | Lua 脚本绑定与类型注册 | `Lua/Lua.h`、`Lua/KernelLua.h`（README: `Lua/README.md`） |

### 基础容器、字符串与时间

| 组件 | 用途 | 入口头文件 |
|------|------|-----------|
| Variant | 万能类型（算术运算、类型 traits） | `Variant/Variant.h` |
| Endian | 大小端字节序转换 | `Endian/LibEndian.h` |
| Utils | 工具集：字符串/哈希/容器/数学/GUID/IP/Socket/信号/堆栈回溯/Yaml 等 | `Utils/Utils.h`、`Utils/StringUtil.h` |
| Delegate | 委托/回调封装 | `Delegate/LibDelegate.h`、`Delegate/IDelegate.h` |

### 并发、协程与任务

| 组件 | 用途 | 入口头文件 |
|------|------|-----------|
| Lock | 锁体系：自旋锁、互斥锁、进程锁、锁适配器 | `Lock/Lock.h`、`Lock/Impl/SpinLock.h` |
| Coroutines | C++20 协程框架：CoTask、等待器、调度、Gather 并发 | `Coroutines/Coroutines.h`、`Coroutines/CoTask.h`（README: `Coroutines/README.md`） |
| ConcurrentPriorityQueue | 无锁并发队列：MPMC/SPSC 及优先级队列 | `ConcurrentPriorityQueue/ConcurrentPriorityQueue.h`（README 同目录） |
| thread | 线程、线程池、事件循环线程 | `thread/thread.h`、`thread/LibThreadPool.h`、`thread/LibThread.h` |
| Task | 任务抽象（ITask、委托任务、带参任务） | `Task/Task.h`、`Task/ITask.h` |
| MessageQueue | 消息队列与消息块 | `MessageQueue/MessageQueue.h` |
| Tls | 线程本地存储：TLS 智能指针、对象池、类型系统 | `Tls/Tls.h`、`Tls/TlsPtr.h` |
| Poller | 轮询器/事件分发组件 | `Poller/Poller.h`（README: `Poller/README.md`） |

### 定时与时间轮

| 组件 | 用途 | 入口头文件 |
|------|------|-----------|
| Timer | 定时器：时间轮、定时器管理器 | `Timer/Timer.h`、`Timer/TimerMgr.h` |
| Timing | 计时组件（接口 + 工厂实现） | `Timing/Timing.h` |

### 内存

| 组件 | 用途 | 入口头文件 |
|------|------|-----------|
| memory | 内存池/分配器：MemoryPool、MemoryAlloctor、中央收集器、GC 线程 | `memory/memory.h`、`memory/MemoryPool.h`（README: `memory/ReadMe.md`） |
| MemoryMonitor | 内存监控与统计 | `MemoryMonitor/MemoryMonitor.h` |
| Pipline | 内存/文件管道（IPipe、MemoryPipe、FilePipe） | `Pipline/pipeline.h`、`Pipline/IPipe.h` |

### 日志、事件与监控

| 组件 | 用途 | 入口头文件 |
|------|------|-----------|
| Log | 日志系统：ILog 接口、CLOG_XXX 日志宏、配置、全局日志 | `Log/log.h`、`Log/LogMacro.h` |
| Event | 事件管理器（LibEvent 事件定义） | `Event/event_inc.h`、`Event/EventManager.h` |
| FileMonitor | 文件变更监听 | `FileMonitor/FileMonitor.h`（README 同目录） |

### 网络

| 组件 | 用途 | 入口头文件 |
|------|------|-----------|
| NetEngine | 网络引擎：Socket/Epoll/IOCP 封装、LibPacket、TCP/UDP Poller、协议栈、会话管理 | `NetEngine/NetEngine_Inc.h`、`NetEngine/LibSocket.h` |

### 文件、序列化与编解码

| 组件 | 用途 | 入口头文件 |
|------|------|-----------|
| File | 文件操作、INI 文件、日志文件、控制台配置/颜色 | `File/File.h`、`File/LibFile.h`、`File/LibIniFile.h` |
| Archive | 归档文件读写 | `Archive/archive.h` |
| Coder | 编解码：Base64、Base62、URL 编码、短 ID 生成 | `Coder/coder.h`、`Coder/base64.h` |
| xml | XML 解析（tinyxml2 封装） | `xml/xml.h` |
| xlsx | xlsx 表格读写（workbook/worksheet/cell） | `xlsx/xlsx.h` |

### 安全、随机数与系统信息

| 组件 | 用途 | 入口头文件 |
|------|------|-----------|
| Encrypt | 加解密：AES、RSA、摘要、FF1 格式保留加密、Xor | `Encrypt/Encrypt.h`、`Encrypt/LibAes.h`、`Encrypt/LibRsa.h` |
| Random | 随机数：随机源、分布、Int64 随机 | `Random/Random.h`、`Random/LibRandom.h` |
| IdGenerator | ID 生成器 | `IdGenerator/IdGenerator.h` |
| BlackWhiteList | 黑/白名单匹配 | `BlackWhiteList/BlackWhiteList.h` |
| Cpu | CPU 信息、特性检测、性能计数器 | `Cpu/cpu.h`、`Cpu/LibCpuCounter.h` |

### comp/ 根目录散文件（高频基础设施）

| 文件 | 用途 |
|------|------|
| `SmartPtr.h` | 智能指针（单线程引用计数，限制见第 3.2 节） |
| `Singleton.h` | 单例模板 `Singleton<T>::GetInstance()` |
| `AutoDel.h` | 作用域自动释放（RAII 闭包守卫，不可拷贝/转移） |
| `LibString.h` / `LibBasicString.h` / `LibStringOut.h` / `LibStringYaml.h` | 字符串类（定长/栈上）、输出、Yaml 序列化 |
| `LibTime.h` / `TimeSlice.h` | 时间类与时间段及其 Yaml 支持 |
| `LibStream.h` | 字节流（读写序列化流） |
| `LibList.h` / `LibStack.h` | 侵入式链表、栈容器 |
| `BinaryArray.h` | 二进制数组及默认比较组件 |
| `BigNum.h` | 大数运算 |
| `LibDirtyHelper.h` | 脏数据标记辅助 |
| `LibTraceId.h` | 链路追踪 ID |
| `GlobalLifeCtrl.h` / `ObjLife.h` | 全局对象生命周期控制 |
| `KernelFinally.h` | 作用域结束执行的 Finally 守卫 |
| `PerformanceRecord.h` | 性能记录/耗时统计 |
| `TlsMemoryCleanerComp.h` | TLS 内存清理组件 |

---

## 6. Windows 默认工程文件生成与测试构建入口

- **默认工程文件构建脚本统一为 `scripts/builds/winsolution_build.bat`**。该脚本通过 premake 生成 Visual Studio solution/project；Windows 构建与运行测试所使用的工程文件必须来源于此入口。
- 源码文件新增、删除或工程配置变化后，构建/测试前必须先重新运行该脚本生成工程，再构建并运行对应测试目标。需要 VS2022 时在脚本提示中选择 `vs2022`。
- ❌ 禁止默认绕过该脚本，直接挑选 `build/vs*/` 下可能过期的 `.vcxproj`、临时 `build_check.bat` 或手写 MSBuild 命令作为测试构建流程；只有用户明确指定其他脚本/平台时才可例外。

## 7. 速查清单（每次提交前自检）

1. 头文件在 `kernel/include/`、实现在 `kernel/source/`，新组件在 `comp/` 独立子目录；接口类若作为池化基类（`POOL_CREATE_OBJ_DEFAULT_P1(接口类, 实现类)`）必须挂池化宏（§2.2.1）
2. 对外符号带 `KERNEL_EXPORT`
3. 全部代码包裹在 `KERNEL_BEGIN`/`KERNEL_END`，外部引用带 `KERNEL_NS::`
4. 日志只用 `CLOG_XXX`，无 printf/std::cout
5. 错误返回 `Status::` 码，不抛异常
6. include 用 `<kernel/...>` 尖括号全路径，大小写与磁盘一致
7. 所有新增动态类型实例均挂对象池宏并使用配对 New/Delete（内部控制块也不例外），原始内存走内存池宏，SmartPtr 不跨线程；固定大小/高频二进制缓冲区优先 `LibStream` 或 `KERNEL_ALLOC_MEMORY_TL/MT` + `SmartPtr` 自动回收，禁止用 `LibString`/`std::vector` 充当
8. 新组件实现 `Release()`，宿主重写 `OnRegisterComps()`/`_OnHostInit()`
9. 功能实现前查第 5 节索引，优先复用既有组件
10. 代码保持 Windows + Linux 双平台可编译
11. Windows 测试构建先使用 `scripts/builds/winsolution_build.bat` 生成/更新工程，不直接沿用过期工程或临时构建脚本
12. 每个类/结构体、数据成员、成员函数和自由函数均有有效注释；函数逐项使用 `@param`/`@return`，模板参数使用 `@tparam` 说明约束；多阶段/分支/异步方法在实现内按步骤写清做什么、为什么、算法原理和失败清理，线程归属、所有权、生命周期与边界条件不得靠读者猜
13. Lambda 一律逐项显式捕获，禁止 `[&]`、`[=]`、`[&, x]`、`[=, &x]` 等隐式默认捕获；逐项评估捕获方式、成本与生命周期，禁止垃圾代码
