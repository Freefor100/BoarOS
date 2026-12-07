# AArch64 处理器安全与计算扩展

现代 Armv8 / Armv9 处理器除了基础通用指令和浮点/单指令多数据（Single Instruction, Multiple Data，SIMD）寄存器外，还引入了一整套面向**内存安全、控制流完整性和高密度向量/矩阵计算**的硬件扩展。对不熟悉 Arm64 Linux 接口的读者而言，这些特性通常同时涉及硬件能力发现（`AT_HWCAP` / `AT_HWCAP2`、`/proc/cpuinfo` 与用户态 `MRS` 读特性寄存器）、进程控制（`prctl`）、缺页与信号帧布局，以及调试（`ptrace`）和核心转储（coredump）的协同支持。

BoarOS 在 AArch64 后端系统性地接入了这些扩展，并与固定版本 Linux 进行逐项差分验证。平台基础架构见[AArch64 平台架构、内存管理、中断与设备隔离](aarch64-platform.md)。

---

## 一、源码组织与能力发现机制

| 源码路径 | 负责的硬件扩展 |
| :--- | :--- |
| `arch/aarch64/features.c` | 在线核公共能力交集计算、`AT_HWCAP`/`AT_HWCAP2` 与 `/proc/cpuinfo` 生成、用户态 `MRS` 模拟（`HWCAP_CPUID`）、TBI、BTI、FP8/FPMR、MOPS |
| `arch/aarch64/mte.c` | 内存标记扩展（MTE v2/v3）：带标记物理页初始化、检查模式切换、`ptrace` 标签读写与核心转储 |
| `arch/aarch64/pauth.c` | 指针认证（PAuth）：内核返回地址签名（`pac-ret`）与用户态密钥管理、继承及调试/转储 |
| `arch/aarch64/gcs.c` | 受保护控制栈（GCS）：专用控制栈页权限、`map_shadow_stack(453)`、信号令牌与调试/转储 |
| `arch/aarch64/sve.c`、`sve_regs.S` | 可伸缩向量扩展（SVE / SVE2 / SVE2.1）延迟分配、上下文切换、信号扩展帧与调试 |
| `arch/aarch64/sme.c`、`sme_regs.S` | 可伸缩矩阵扩展（SME / SME2 / SME2.1）流式向量、ZA 矩阵与 ZT0 查找表切换及信号/调试 |
| `arch/aarch64/pmu.c`、`hwdebug.c` | 硬件性能监控单元第三版（PMUv3）计数/采样，以及硬件执行断点、数据观察点与指令单步 |

### 跨核能力交集与用户态特性查询

多核启动完成后，内核对所有在线核的硬件能力取**公共交集**，通过三条完全一致的渠道向用户程序公布：
1. ELF 辅助向量的 `AT_HWCAP` 与 `AT_HWCAP2` 位图；
2. `/proc/cpuinfo` 的 `Features` 字段；
3. 当公布 `HWCAP_CPUID` 时，用户程序可直接执行 `MRS` 指令读取 Linux 允许的标识与特性寄存器（如 `MIDR_EL1`、`ID_AA64ZFR0_EL1`、`ID_AA64ISAR2_EL1` 等）——内核捕获未授权寄存器访问并模拟返回已支持的能力字段，越界读写投递 `SIGILL`（非法指令信号）。

用户程序还可直接读取缓存类型寄存器 `CTR_EL0`，使用 `DC ZVA` 清零缓存行，以及按 Arm 规范通过 `DC CVAU`、`IC IVAU` 和屏障自行发布即时编译生成的代码。

---

## 二、内存安全与控制流完整性扩展

| 扩展名称 | 解决什么问题（通俗说明） | Linux 用户态接口与关键宏 | BoarOS 实现要点 |
| :--- | :--- | :--- | :--- |
| **最高字节忽略（Top Byte Ignore，TBI）与带标签地址** | 允许内存分配器把 64 位指针的最高 8 位用来存放软件元数据或硬件标记，而不影响硬件访存。 | `prctl(PR_SET_TAGGED_ADDR_CTRL / PR_GET_TAGGED_ADDR_CTRL)`；信号标志 `SA_EXPOSE_TAGBITS` | 缺页时剥离标签查表；`siginfo.si_addr` 默认清标签、带 `SA_EXPOSE_TAGBITS` 时保留标签；启用控制位后允许系统调用缓冲区携带标签并记录于调试/核心转储。 |
| **内存标记扩展（Memory Tagging Extension，MTE v2/v3）** | 启用标签检查后，硬件比较指针中的 4 位逻辑标签与所访问的 16 字节内存单元的分配标签。越界或访问已释放对象时，如果碰到的分配标签不同，就会触发标签错误。越界访问仍落在同一个 16 字节单元，或错误地址上的标签恰好匹配时，访问可以通过检查。同步模式在错误访问处报告，异步模式可稍后报告。 | `AT_HWCAP2` 的 `HWCAP2_MTE`，`mmap` 和 `mprotect` 的 `PROT_MTE(0x20)`，`prctl` 的同步、异步和非对称检查模式，以及 `PTRACE_PEEKMTETAGS` / `PTRACE_POKEMTETAGS` | 发布新的 `PROT_MTE` 页前，将分配标签清零。发生写时复制时，内核将数据和分配标签一同复制到新页，让写入方继续用原来的合法指针访问。大页拆分继承标签初始化状态。核心转储按段保存标签，每字节打包两个。应用同时请求同步和异步模式时，内核按各处理器核的偏好选择检查模式。 |
| **指针认证（Pointer Authentication，PAuth）** | 用加密密钥为函数返回地址或数据指针的高位写入签名（PAC），函数返回前校验签名，防范面向返回编程（ROP）劫持。 | `PR_PAC_RESET_KEYS`、`PR_PAC_SET_ENABLED_KEYS`、`PR_PAC_GET_ENABLED_KEYS`；`NT_ARM_PACA_KEYS` / `NT_ARM_PACG_KEYS` | **内核态**：默认启用 `-mbranch-protection=pac-ret`，每普通任务独立内核密钥，栈切换时切换密钥。<br>**用户态**：按线程保存密钥并在陷入/返回时通过 `SCTLR_EL1.EOS` 与 `ERET` 同步；`fork` 继承，`exec` 重生；完整支持 `ptrace` 读写与核心转储。 |
| **分支目标识别（Branch Target Identification，BTI）** | 限制间接跳转/间接调用只能落到带有 `BTI` 着陆指令的地址，防范面向跳转编程（JOP）攻击。 | `HWCAP2_BTI`；`mmap`/`mprotect` 的 `PROT_BTI(0x10)`；ELF `PT_GNU_PROPERTY` | 静态 ELF 由内核按属性声明为可执行段设置 `PROT_BTI`，动态 ELF 由内核保护解释器、其余对象交由解释器设置；信号投递按间接调用置 `BTYPE` 并在信号帧保存旧值。 |
| **受保护控制栈（Guarded Control Stack，GCS）** | 为每个线程维护一份“硬件影子栈”，仅由调用/返回指令与专用控制栈指令修改，普通写指令无法篡改返回地址。 | 系统调用 `map_shadow_stack(453)`（`SHADOW_STACK_SET_TOKEN` / `SET_MARKER`）；`prctl` `PR_GET/SET/LOCK_SHADOW_STACK_STATUS`；`NT_ARM_GCS` | 专用页允许普通读但拦截普通写；`fork` 时以普通只读共享并在控制栈访问时触发写时复制；信号投递压入返回入口与一次性令牌并在 `rt_sigreturn` 校验清除；支持 `ptrace` 与核心转储。 |

---

## 三、可伸缩向量、矩阵计算与内存加速指令

### 3.1 可伸缩向量扩展（SVE / SVE2 / SVE2.1）

与固定宽度的传统 SIMD 不同，**可伸缩向量扩展（Scalable Vector Extension，SVE）**允许同一份程序在不同硬件向量长度（如 16～256 字节）上自动伸缩运行：
- **长度控制**：线程通过 `prctl(PR_SVE_GET_VL / PR_SVE_SET_VL)` 查询与设置向量长度及 `execve` 继承方式；系统默认长度由 `/proc/sys/abi/sve_default_vector_length` 控制。
- **按需分配与切换**：首次执行 SVE 指令时为线程分配向量现场；调度与迁核时保存恢复向量寄存器、谓词寄存器与首次故障寄存器（First Fault Register，FFR）；普通系统调用按 Linux ABI 保留低 128 位（与 `V0`～`V31` 共享）并清除其余向量位与谓词。
- **扩展版本与调试**：SVE2 与 SVE2.1（含加密、位排列、矩阵乘与 BF16 指令，以及计数谓词寄存器 `PN8`）复用该现场；信号帧使用 `sve_context`（超长时经 `extra_context` 扩展），调试与核心转储使用 `NT_ARM_SVE`。SVE2.2 及更新版本暂未接入。

### 3.2 可伸缩矩阵扩展（SME / SME2 / SME2.1）

**可伸缩矩阵扩展（Scalable Matrix Extension，SME）**提供流式向量模式（Streaming SVE）、二维矩阵累加数组 `ZA` 与 SME2 新增的查找表寄存器 `ZT0`：
- **长度控制**：`prctl(PR_SME_GET_VL / PR_SME_SET_VL)` 与 `/proc/sys/abi/sme_default_vector_length`（写入 `-1` 选取最大支持长度；不支持的值向下取整，低于最小值取最小值）。
- **状态生命周期**：首次使用时按需分配现场；普通系统调用进入时退出流式模式但保留已启用的 `ZA`；信号处理函数在流式模式关闭、`ZA` 关闭、`TPIDR2_EL0` 清零的现场中开始，`AT_MINSIGSTKSZ` 计入最大矩阵现场空间，`rt_sigreturn` 在读取用户信号帧缺页切走时会等待完整恢复后再装入硬件寄存器。
- **调试与转储**：`ptrace` 与核心转储支持 `NT_ARM_SSVE`、`NT_ARM_ZA`、`NT_ARM_ZT`，并通过 `NT_ARM_TLS` 第二字读写 `TPIDR2_EL0`。SME2.2 及更新版本暂未接入。

### 3.3 八位浮点（FP8 / FPMR）与内存操作指令（MOPS）

- **FP8 与浮点模式寄存器（Floating-point Mode Register，FPMR）**：面向机器学习推理的 8 位浮点格式转换与矩阵乘加指令。调度切换与迁核时在装入流式模式后恢复 `FPMR`，子进程继承、执行新程序重置；信号帧使用 `fpmr_context`，调试与转储使用 `NT_ARM_FPMR`。
- **硬件内存操作指令（Memory Operations，MOPS）**：`HWCAP2_MOPS` 公布三阶段硬件 `memcpy`/`memset` 指令（序言/主阶段/末段）。正常执行由硬件完成；若在主阶段或末段因缺页或异常打断，内核依据异常综合寄存器（`ESR_EL1`）中的操作数编号、格式和阶段重建剩余地址与长度，返回序言重试，并兼容带 MTE 标签的填充操作。

---

## 四、硬件性能监控（PMUv3）与调试支持

- **PMUv3 硬件计数与采样**：接入 `perf_event_open(241)` 的 `PERF_TYPE_HARDWARE`（处理器周期 `PERF_COUNT_HW_CPU_CYCLES`、退休指令 `PERF_COUNT_HW_INSTRUCTIONS`）与对应 `PERF_TYPE_RAW` 原始事件，支持按线程或按核计量、固定周期溢出采样（PPI 23 中断）及沿 `x29` 帧指针展开并剥离 PAC 签名的用户调用链（详见[eBPF 与跟踪手册](kernel-bpf.md#45-aarch64-硬件性能计数)）。
- **硬件断点、观察点与指令单步**：`ptrace(PTRACE_SINGLESTEP)` 启用硬件单步异常；`NT_ARM_HW_BREAK` / `NT_ARM_HW_WATCH` 与 `perf_event_open(PERF_TYPE_BREAKPOINT)` 共用每线程硬件比较器槽位并随线程迁核自动加载（详见[进程调试跟踪手册](kernel-ptrace.md)与[eBPF 手册](kernel-bpf.md#46-aarch64-硬件断点事件)）。

---

<details>
<summary>展开查看：AArch64 扩展特性定向验证入口（均对照固定 Linux）</summary>

| 特性 | Make 入口 | 重点验证内容 |
| :--- | :--- | :--- |
| **用户态能力与 `MRS`** | `make test-aarch64-user-features` | 覆盖 `cortex-a57`、`neoverse-v1` 与 3 种 `max` 配置，单/双核对照 `AT_HWCAP*`、`/proc/cpuinfo`、`MRS` 模拟与代码自改写 |
| **TBI 与 MTE** | `make test-aarch64-tagged`、`make test-aarch64-mte` | 带标签指针与系统调用缓冲、MTE 关闭/v2/v3 检查模式、迁核偏好、`PROT_MTE` 写时复制、调试标签读写与核心转储 |
| **PAuth 与 BTI** | `make test-aarch64-pauth`、`make test-aarch64-bti` | 4 种认证配置（含 QARMA3）、密钥继承/重置与 `NT_ARM_PAC*`；BTI 匿名/大页映射、信号入口与 `PT_GNU_PROPERTY` |
| **GCS 受保护控制栈** | `make test-aarch64-shadow-stack`、`make test-aarch64-gcs-thread`、`make test-aarch64-gcs-regset` | `map_shadow_stack(453)` 令牌布局、线程切换与写时复制、嵌套信号令牌检验、`NT_ARM_GCS` 调试与双线程转储 |
| **SVE / SME / FP8 / MOPS** | `make test-aarch64-sve`、`make test-aarch64-sme-context`、`make test-aarch64-fp8`、`make test-aarch64-mops` | 64/256 字节向量与 `PN8`、SME2.1 矩阵/查表与信号缺页恢复、FP8 转换与 FPMR、MOPS 重叠复制/跨页故障恢复 |
| **PMUv3 与硬件调试** | `make test-aarch64-pmu`、`make test-aarch64-single-step`、`make test-aarch64-hwdebug`、`make test-aarch64-perf-breakpoint` | 硬件周期/指令计数与溢出调用链采样、指令单步、执行断点/数据观察点与 `ptrace`/`perf` 槽位共用 |

</details>
