# eBPF 程序执行与事件跟踪

扩展伯克利包过滤器（Extended Berkeley Packet Filter，eBPF）允许用户态程序在经过内核严格静态安全验证后，以沙箱字节码的形式在内核挂接点执行，用于网络包过滤和事件跟踪。

RISC-V 64 与 LoongArch 64 共用程序校验器、每核解释器、数据映射和对象管理。用户可以把过滤器挂到套接字，也可以跟踪系统调用、调度交接和 VirtIO 块设备请求。内核从本身的调试信息生成 BPF 类型格式（BPF Type Format，BTF），供 `bpftool`、`libbpf` 和 `bpftrace` 查询或加载程序。

---

## 一、源码组织

| 源码路径 | 核心职责 |
| :--- | :--- |
| `kernel/bpf/syscall.c`、`objects.c` | `bpf(280)` 系统调用入口、对象引用计数与全局 ID 索引、冻结（Freeze）与权限校验 |
| `kernel/bpf/verify.c`、`classic.c` | eBPF 路径敏感静态校验器、常量折叠、经典 cBPF DAG 校验与指令翻译 |
| `kernel/bpf/vm.c`、`runtime.c`、`program.c` | 统一 eBPF 字节码解释器、每核预分配无锁执行工作区、辅助函数（Helper）与 `PROG_TEST_RUN` |
| `kernel/bpf/maps.c`、`ringbuf.c` | 数组、哈希表、队列、栈与共享环形缓冲 |
| `kernel/bpf/btf.c`、`tools/embed-btf.py` | BTF v1 解析、类型环路校验、映射/程序绑定以及内核 ELF 的内嵌 `vmlinux` BTF 管线 |
| `kernel/bpf/trace.c`、`fs/bpffs.c` | `perf_event_open(241)` 跟踪点绑定、软件 CPU 时钟计数器与 `bpffs` 对象持久化挂载 |

---

## 二、安全校验器与每核独立解释器

### 2.1 静态校验器（`kernel/bpf/verify.c`）

所有 eBPF 程序在加载发布前必须通过静态校验器验证，确保字节码绝不会越界读写内核内存、解引用空指针、陷入死循环或泄漏未初始化内核栈数据：

- **寄存器与栈精确追踪**：逐指令跟踪全部 11 个通用寄存器与每帧 **512 字节**（`KERNEL_BPF_STACK_SIZE`）栈帧的初始化位图、标量上下界、指针来源与偏移范围、可空 Map 指针判空检查、上下文访问边界以及 RingBuf 预留句柄的配对提交/丢弃。
- **有界复杂度与调用深度**：支持最多 **16 层**子程序调用帧（`KERNEL_BPF_MAX_FRAMES = 16`，拒绝递归），静态验证指令复杂度上限为 **1,000,000** 条（非特权程序指令数上限 `4,096`）；有界循环必须在加载时证明可终止。
- **只读冻结数组常量推导**：当单元素 `ARRAY` Map 具有 `BPF_F_RDONLY_PROG` 标志且已通过 `BPF_MAP_FREEZE` 冻结（且当前无任何用户态可写映射）时，校验器在加载期直接将其读取结果折叠为精确常量标量，满足现代 `libbpf` 全局只读数据段（`.rodata`）的校验需求。
- **经典 cBPF 兼容（`classic.c`）**：传统套接字过滤程序（最多 `4,096` 条指令）先通过有限前向无环图（DAG）与初始化校验，再通过 `kernel_bpf_classic_convert()` 转换为同一套 eBPF 解释器字节码执行。

### 2.2 每核预分配工作区执行

程序加载校验通过后即完成所有 Map 引用绑定，并为每个处理器核预分配独立的执行工作区（`struct execution`，内含虚拟机寄存器上下文、最多 64 项 RingBuf 预留表与运行区）。运行时在禁止抢占上下文中直接调用 `kernel_bpf_vm_execute()`，不持有对象索引锁或跟踪登记锁，保证多核并发执行互不干扰且低延迟。

---

## 三、数据映射（Map）、共享环形缓冲与 `bpffs`

```mermaid
flowchart LR
    User["用户态工具（bpftool / libbpf / bpftrace）"]
    Syscall["bpf(280) 系统调用 / mmap 映射 / bpffs 路径"]
    Maps["数组、哈希表、队列、栈、共享环形缓冲"]
    Prog["已校验 eBPF 程序（每核独立执行）<br/>通过 Helper 读写 Map 与提交 RingBuf 记录"]
    Hooks["内核挂载点<br/>套接字过滤 · 系统调用 · 调度 · 块设备"]

    User <--> Syscall
    Syscall <--> Maps
    Hooks --> Prog
    Prog <--> Maps
    Maps -. "通过共享页映射读取" .-> User
```

| 类型 | 元素与生命周期 |
| --- | --- |
| `HASH`（1）、`PERCPU_HASH`（5） | 支持原子查询并删除，以及按键批量操作。已被解释器借用的旧值在执行结束后回收。 |
| `ARRAY`（2）、`PERCPU_ARRAY`（6） | 数字索引的固定长度数组。普通 `ARRAY` 支持 `BPF_F_MMAPABLE`。 |
| `LRU_HASH`（9）、`LRU_PERCPU_HASH`（10） | 增加最近最少使用（Least Recently Used，LRU）淘汰。程序查询更新热度，用户查询与枚举保留原顺序。每核版本的值各核独立，淘汰顺序由同一映射共享。 |
| `QUEUE`（22）、`STACK`（23） | 分别按先进先出和后进先出读取。用户态用 `LOOKUP_ELEM` 查看、用 `LOOKUP_AND_DELETE_ELEM` 取出。满时可用 `BPF_EXIST` 丢弃最早写入的元素，为新元素腾出位置。 |
| `RINGBUF`（27） | 消费者位置、生产者位置及两段连续的虚拟地址映射共享物理页。`bpf_ringbuf_reserve()` 返回当前解释器的临时载荷空间，提交时把载荷复制到共享页，然后发布记录。用户态从映射直接消费。 |

用 `BPF_OBJ_PIN` 将程序、映射、类型信息或挂接对象保存在 `bpffs` 路径，其他进程可用 `BPF_OBJ_GET` 重新打开。路径持有自己的对象引用，删除路径、关闭文件描述符和执行结束分别归还各自的引用。

---

## 四、真实内核 BTF 管线、套接字过滤与系统调用跟踪

### 4.1 由 BoarOS 自身构建自动生成的 BTF

构建工具从当前内核的调试信息生成类型数据，步骤如下。
1. 编译内核生成带完整 DWARF 调试信息的 ELF；
2. 由离线构建或系统安装的 `pahole` 从本次编译出的 BoarOS 内核 ELF 直接提取生成真实二进制 BTF；
3. `tools/embed-btf.py` 将其嵌入最终内核段 `__boaros_btf_start..__boaros_btf_end`；
4. 运行时通过 `sysfs` 以只读共享页暴露于 `/sys/kernel/btf/vmlinux`，同时 `BPF_BTF_LOAD`（上限 16 MiB）支持校验加载用户态 BTF（检查 19 类类型定义、值依赖图无环性与位域边界）并绑定至 Map 和程序。

### 4.2 套接字过滤、跟踪点与线程软件时钟

- **套接字过滤（`BPF_PROG_TYPE_SOCKET_FILTER`）**：支持 `SO_ATTACH_FILTER` / `SO_ATTACH_BPF` / `SO_LOCK_FILTER`（TCP `accept` 自动继承过滤器与锁定状态）。UDP/TCP 在协议状态机变化前执行，直接跨 `pbuf` 链读取报文载荷而无需拼装完整副本；同时支持 `BPF_PROG_TEST_RUN` 离线测试以太网/三层输入。
- **系统调用。** 格式化的 `raw_syscalls:sys_enter` 提供调用号与六个参数，`sys_exit` 提供调用号和返回值。原始跟踪程序用 `BPF_RAW_TRACEPOINT_OPEN` 按 `sys_enter` 或 `sys_exit` 挂接。它读取两个 64 位参数槽，第一个指向当次寄存器快照，第二个在入口为调用号、在出口为返回值。快照只在当次程序执行期间有效。
- **调度。** `sched_wakeup` 在已阻塞任务加入可运行队列时记录任务和目标核。`sched_switch` 在调度器实际交接时记录离开和进入运行的任务。按线程编号和发生时间配对，可以测量唤醒到被调度的时间。
- **块设备。** VirtIO 驱动在发布可用描述符环后记录 `block_rq_issue`，回收设备完成项或复位结束在途请求时记录 `block_rq_complete`。记录包含设备、扇区范围、操作类型与请求代次，完成记录额外包含错误码。两端使用 `event_ns` 和 `request_id` 配对。同一槽位多次复用会产生不同代次。探针开启之前已提交的请求可能只有完成记录，其代次为零。
- **格式化事件挂接。** 跟踪文件系统 `tracefs` 的 `events/<类别>/<事件>/id` 和 `format` 描述事件编号与实际字段。用 `perf_event_open(241)` 打开事件，再用 `PERF_EVENT_IOC_SET_BPF` 或 `BPF_LINK_CREATE` 挂接。持锁路径只记录快照，程序在原核释放保护后执行。分析调度或设备延迟时读取 `event_ns`，它保留了事件发生时刻。`/sys/kernel/tracing/dropped_events` 给出每核暂存区溢出的累计丢失总数。
- **按需运行统计。** 具备 `CAP_SYS_ADMIN` 的调用者可用 `BPF_ENABLE_STATS` 返回一个统计文件描述符。只要仍有统计对象存活，解释器就累加各核的运行次数和耗时。最后一个对象释放后停止计量，已累计数据可继续从程序信息读取。
- **单线程软件 CPU 时钟计数器**：`perf_event_open(241)` 同时支持 `PERF_TYPE_SOFTWARE` + `PERF_COUNT_SW_CPU_CLOCK`（`cpu = -1`），利用调度器实际运行权交接记录的线程累计调度纳秒数（`kernel_task_scheduled_ns`），支持启停、清零、`PERF_FORMAT_ID` 读取及跨核迁移跟随，线程退出后仍可读出最终累计值。

---

<details>
<summary>展开查看：权限控制、支持范围边界与定向验证入口</summary>

### 权限、辅助函数与当前边界

| 项目 | 当前实现规则 |
| :--- | :--- |
| **特权与开关** | 加载特权程序与 Map 检查 `CAP_BPF`，跟踪检查 `CAP_PERFMON`（同时兼容 `CAP_SYS_ADMIN`）；`/proc/sys/kernel/unprivileged_bpf_disabled` 默认值 `2`，特权用户可在 `0`/`2` 间切换，置 `1` 后不可逆关闭。 |
| **支持的程序类型** | `SOCKET_FILTER`、`TRACEPOINT`、`RAW_TRACEPOINT` 以及供工具能力探测使用的 `KPROBE` 加载；尚未接入即时编译（Just-In-Time compilation，JIT）、`XDP`/`TC`、硬件性能监控单元（PMU）以及真实 `kprobe`/`uprobe`/`fentry` 挂载。 |
| **内置 Helper 集合** | 映射查找、更新、删除及队列／栈操作，单调／启动时间、PID/TID、UID/GID、`comm`、当前 CPU、跨片段报文读取、无缺页内存探测（`nofault`，不触发磁盘 I/O）以及 RingBuf 预留/提交/丢弃/输出/查询。 |

### 定向验证入口

- **宿主校验器、Map、BTF 与执行器验证**：`make test-bpf-host`、`tests/host/bpf-btf.sh`（可直接检验真实生成的 `vmlinux.btf` 及损坏反例）。
- **原版上游工具链验证（`bpftool` / `libbpf` / `bpftrace`）**：
  ```sh
  python3 tests/workloads/bpf/build.py --help
  python3 tests/workloads/bpf/linux.py --help
  ```
- **内核 BTF 离线工具链**：默认由 `tools/build-pahole.py` 静态链接 `libdw`/`libelf`/`libbpf` 构建并缓存于 `build/tools/pahole/`；已有系统 `pahole` 时可传 `PAHOLE=pahole`。

</details>
