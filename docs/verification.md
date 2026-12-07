# BoarOS 接口行为与验证

BoarOS 用同一用户程序对照 Linux 应用二进制接口（Application Binary Interface，ABI）的行为。比较项目包括返回值、输出数据和调用后的对象状态。并发实验用显式握手控制操作顺序，存储实验可以在设备完成前暂停请求或注入错误。下文以三个系统调用为例，列出调用条件、内核动作和测试断言。

## 代表性系统调用的执行与验证

### 跨核内存屏障

`membarrier(283)` 用于协调多个处理器核上的内存访问顺序。例如，数据结构的一方可以请求其他核执行完整内存屏障，再继续更新共享状态。使用 `MEMBARRIER_CMD_PRIVATE_EXPEDITED` 时，应用先用 `MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED` 为当前地址空间登记。普通用户可以登记和调用。未登记就执行私有加速屏障会得到 `EPERM`，表示当前地址空间缺少该命令所需的登记。应用可用 `MEMBARRIER_CMD_QUERY` 查询内核支持的命令位图。无效命令和不适用于该命令的标志返回 `EINVAL`。 [分派与参数检查](../kernel/syscall/membarrier.c)

调用核先执行本地屏障，再从当前地址空间的活动处理器核中选取远端目标，发布带代次的请求并发送核间中断（Inter-Processor Interrupt，IPI）。远端核执行屏障后确认本次代次。调用核等到所有目标确认才返回，等待期间也处理其他核发来的请求，使两个调用能够同时推进。单核运行只需执行本地屏障。跨核取指同步命令 `MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE` 当前返回 `EINVAL`。 [跨核请求与确认](../kernel/syscall/membarrier.c) · [支持的命令](modules/kernel-syscall.md#24-跨核内存屏障membarrier283)

[定向程序](../tests/workloads/resource/linux_abi_wave1.c) 检查未登记调用、非法参数、重复登记和子进程继承。在可使用至少两个核时，它将两个线程绑定到不同核，并在一个线程持续请求屏障期间由另一线程发起全局与私有屏障，要求两边的调用均成功且对端实际完成过请求。[客机执行器](../tests/userland/linux-abi-wave1.py) 可用同一可执行文件对照 Linux，跨核用例需要在两边都分配至少两个核。

### 用户态缺页处理

`userfaultfd(282)` 把指定地址范围的缺页交给用户程序处理。例如，应用可以在另一个线程首次读取某段内存时再提供页面。普通用户可以用 `UFFD_USER_MODE_ONLY` 接收用户态访问触发的缺页。省略该标志时，BoarOS 要求调用者具备 `CAP_SYS_PTRACE` 能力，否则返回 `EPERM`。应用通过 `UFFDIO_API` 协商接口，再用 `UFFDIO_REGISTER` 登记按基页对齐的地址范围。当前登记范围为支持写入的普通私有匿名映射，处理模式为页面尚未建立的 `UFFDIO_REGISTER_MODE_MISSING`。其他登记模式返回 `EINVAL`。 [描述符创建与控制命令](../mm/userfaultfd.c) · [内存区域登记](../mm/vma.c)

另一个线程访问尚未装入的页面时，内核记录缺页地址和访问类型，释放修改地址空间的资格，再让该线程等待。同一页的等待者共用一条缺页事件。处理线程可用 `poll()` 等待就绪，再用 `read()` 取事件。非阻塞描述符暂时没有事件时，`read()` 返回 `EAGAIN`，表示稍后可重试。

处理线程用 `UFFDIO_COPY` 提供页面数据，或用 `UFFDIO_ZEROPAGE` 提供零页。内核在安装页表项前重查登记与映射。如果复制数据期间同一地址被重新登记，本次填页返回 `EAGAIN`。填页后默认唤醒等待者，处理线程也可用填页操作的 `DONTWAKE` 标志延迟唤醒，再显式调用 `UFFDIO_WAKE`。解除登记或最后释放该打开文件描述时，等待者会重新检查映射。页写保护通知、后备页已在内存但尚未建立映射时的次要缺页通知，以及向下扩展的栈登记仍待支持。 [内存管理实现](../mm/mm.c) · [缺页登记与生命周期](modules/kernel-mm.md)

[定向程序](../tests/workloads/resource/userfaultfd.c) 检查缺页事件地址、两个读取线程恢复后读到的字节、零页写入的隔离性，以及解除登记和最后关闭后等待线程能否继续。它还让子进程借助继承的描述符为父进程的地址空间填页，再由父进程检查填入的数据。使用[客机执行器](../tests/userland/linux-abi-wave1.py) 对照同一可执行文件时，可用 `--expect 'UFFD PASS'` 核对完成标记。参考 Linux 内核需启用 `CONFIG_USERFAULTFD`。

### 文件同步与持久化

`write()` 成功说明内核已经接收返回值所示的字节。对于缓冲写入，这些字节此时可以仍在内存的页缓存里。应用调用 `fsync()` 可以要求同步文件数据和相关元数据，调用 `fdatasync()` 可以要求同步文件数据和读取这些数据所必需的元数据。内核从文件描述符表取得并持有对应的打开文件描述，使同步期间即使有其他线程关闭文件描述符，请求也仍指向原对象。普通文件可以通过只读打开的描述符同步。无效描述符或 `O_PATH` 描述符返回 `EBADF`，管道返回 `EINVAL`。 [文件同步入口](../fs/files/io.c) · [描述符检查](../fs/files/table.c) · [客机接口断言](../tests/userland/sync.h)

对于启用日志的 ext4，虚拟文件系统（Virtual File System，VFS）先推动相关脏页写回。ext4 再为本次调用确定要持久化的日志事务序号。日志提交前，内核先将该事务所依赖的文件数据写入设备。内核等待提交进度达到目标序号，并按对应的块设备写入代次确认所需的缓存刷新（`FLUSH`）已经完成。同步期间产生的新脏页可以留给后续写回。写回、日志或刷新失败时，内核向调用者报告错误，例如 `EIO` 表示输入输出失败。这里的持久化边界以块设备确认结果为准。 [虚拟文件系统的同步路径](../fs/vfs.c) · [ext4 的事务等待](../fs/ext4_backend.c)

`make test-page-cache-concurrency-host` 使用可控制的块设备暂停刷新。[并发用例](../tests/host/page_cache_concurrency.c) 先确认旧版本的同步尚未返回，再对同一文件写入新版本。恢复设备后，旧同步完成，测试仍能观察到新版本的脏页。另一个用例注入刷新失败，检查两个等待者都收到 `EIO`，并检查等待节点已经摘除。

`make test-lwext4-recovery-host` [在事务的选定写入或刷新位置模拟失电](../tests/host/lwext4-recovery.sh)。测试重新打开镜像并重放日志，检查事务创建的文件要么连同目录一起出现且数据完整，要么文件和目录均未出现。随后用 `e2fsck -fn` 检查文件系统结构。上述断言针对设备模型中的指定中断点和故障类型。实际硬件的掉电行为还取决于设备和缓存配置。

---

## 一、验证方法

| 验证方法 | 观察对象 |
| --- | --- |
| 宿主并发与故障注入 | 用握手控制并发执行顺序，在指定操作注入错误，检查资源归还和恢复。 |
| 三架构客机 | 分别启动 RISC-V 64、LoongArch 64 与 AArch64，检查架构相关的异常、中断、页表、硬件扩展及多核执行。 |
| Linux 专题对照 | 在相同的可执行与可链接格式（Executable and Linkable Format，ELF）程序和磁盘输入下，比较两套内核的返回值与状态。 |
| 真实用户程序 | 运行现有工具、数据库与编译器，检查内核能力怎样组合成应用行为。 |

并发专项通过显式握手让各线程停在指定位置，例如让写者在旧版本尚未写回时再次写入。资源专项记录运行前后的物理页、内核对象或描述符引用数，检查所操作对象是否归还。存储验证使用独立的磁盘镜像副本，正常退出时检查文件系统一致性，恢复专项继续检查选定中断点之后可恢复的数据和元数据。

---

## 二、各类验证怎样运行

### 宿主并发与故障注入

许多关键的内核缺陷（例如物理内存耗尽时的半成品回滚、磁盘写入中途返回硬件错误、两颗核同时撤销与固定同一物理页）在普通用户态程序里极难稳定触发。

BoarOS 的 `tests/host/` 套件将**真实的内核生产源码**（调度器、等待原语、可睡眠锁、虚拟内存与页表遍历器、页缓存、`lwext4` 事务层、`lwIP` 适配层、eBPF 校验器等）直接链接到宿主机测试程序中，仅用极薄的硬件替身屏蔽特定指令，从而实现：
- **精确故障注入**：在任意一次页分配、堆分配、磁盘块读写或用户拷贝中精确注入失败，验证内核是否完整回滚、不泄漏任何引用且不破坏原有有效状态。
- **确定性并发交错**：利用宿主机多线程与显式屏障握手，稳定覆盖 `futex` 重排、共享映射并发打洞（`MADV_REMOVE`）、ext4 多目录并发创建与单方事务中止、锁序审计（开启 `LOCK_DEBUG=1`）以及四组“单核/多核 × 锁调试开关”矩阵。

### 架构客机与多核组合测试

QEMU `virt` 客体测试运行各架构的内核镜像，检查内存管理单元（Memory Management Unit，MMU）、异常陷入、指令缓存同步与虚拟外设直接内存访问（Direct Memory Access，DMA）。

- **三架构基础验证**。各架构验证异常恢复、页表、写时复制、原生大页及浮点和向量寄存器现场切换。RISC-V 与 AArch64 使用 4 KiB 基页和 2 MiB 大页，LoongArch 使用 16 KiB 基页和 32 MiB 大页。外设中断验证使用各平台支持的设备和路由，包括外设组件互连（Peripheral Component Interconnect，PCI）、内存映射输入输出（Memory-Mapped I/O，MMIO）和扩展消息信号中断（Message Signaled Interrupts Extended，MSI-X）。
- **AArch64 专项验证**。`make test-aarch64-boot` 检查从异常级别（Exception Level，EL）1 和 EL2 启动。执行器在 EL2 用例中向 QEMU 传入 `virtualization=on`，并分别为两种入口配置 512 MiB 和 1 GiB 内存。`make test-aarch64-smmuv3` 验证系统内存管理单元第三版（System Memory Management Unit version 3，SMMUv3）的 DMA 隔离。`make test-aarch64-sme-context` 对照 Linux 检查可伸缩矩阵扩展（Scalable Matrix Extension，SME）的寄存器现场、信号和调试接口。 [AArch64 平台验证入口](modules/aarch64-platform.md) · [处理器扩展验证入口](modules/aarch64-extensions.md)
- **多核受控与压力组合**：`tests/smp/` 在 1～8 核与 512 MiB / 1 GiB 内存配置下验证从核启停、每核就绪队列与实时/公平负载均衡、跨核 TLB 失效与页退休，并通过真实组合压力测试同时运行共享内存回收、管道/`futex` 取消、SQLite 日志/WAL 事务与重启恢复。
- **AArch64 多核组合对照**：`make test-user-smp-composition-aarch64` 复用相同的组合程序，在 1、2、4、8 核的 BoarOS 和参考 Linux 上检查并发缺页、跨核降权和换页、文件访问、线程同步、子进程等待、进程时钟与 SQLite 重启恢复。每次启动记录程序、磁盘和内核的摘要，并检查关机及磁盘一致性。RISC-V 专用内核控制器继续负责强制缺页交错、分配失败和页归还时机等验证。

### Linux 专题对照

每个专题有独立程序和结果清单。执行器从同一个磁盘模板为 BoarOS 和参考 Linux 各创建一张运行盘，再启动同一程序。程序记录返回值、错误码、文件内容或退出状态。执行器按清单提取记录并比较，同时检查退出状态和磁盘一致性。参考 Linux 版本见仓库固定资料。

例如，`make test-selected-abi-riscv` 用跨页无效缓冲区检查定位向量写入已经完成的前缀。`make test-sigreturn-boundary-riscv` 检查信号处理结束时恢复的执行状态。各主题的入口和输出见[专题对照指南](modules/differential-abi.md)。接口语义见[系统调用索引](syscalls.md)。

### 真实程序、离线编译与上游工具

通过单点系统调用测试后，最终试金石是运行未经修改的真实 Linux 软件生态：

1. **229 项真实用户程序清单（`tests/userland/inventory/`）**：
   - 清单包含 10 项完整 BusyBox 测试、107 项静态链接和 110 项动态链接的 musl `libc-test`，以及两个未修改的上游 `libc-test` 批量脚本。每项向 BoarOS 和固定版本的 Linux 提供同一个可执行文件与相同的初始根盘，核对退出状态、标准输出和标准错误。包含时钟或进程编号等运行数据的脚本按各自的输出要求核对。
   - `make inventory-userland-aarch64` 默认在 QEMU `virt` 的 Cortex-A57、第三版通用中断控制器（Generic Interrupt Controller version 3，GICv3）、单核、512 MiB 配置上运行清单。结果位于 `build/aarch64/program-inventory/runs-512M/suite.json`。可用 `PAHOLE=/usr/bin/pahole` 指定已安装的宿主构建工具。可用 `AARCH64_INVENTORY_ARGS='--reuse-builds --output build/aarch64/inventory-compare --case busybox.environment --require-pass'` 复用已编译的应用并严格检查单项。对照所用的内核变化后，另选输出目录。
   - `make test-user-smp-programs-aarch64` 默认严格对照 2、4、8 核的完整清单。两套内核的 1 号进程分别报告可用核数，BoarOS 还报告每核用户态执行计数，验收检查明确的关机请求、设备资源归还和次级核停驻。清单默认以 512 MiB 内存从 EL1 启动。设置 `AARCH64_INVENTORY_ARGS='--reuse-builds --cpus 8 --memory 1G --output build/aarch64/programs-el2-8'` 后，执行器复用已构建的应用，并为 1 GiB 配置加入 `virtualization=on` 以从 EL2 启动。每组结果保存到 `runs-<内存>-<核数>cpu/suite.json`。
   - glibc 动态程序、SQLite 与 Lua 有各自的测试入口。AArch64 多核下的内存、线程、文件和 SQLite 恢复由 `make test-user-smp-composition-aarch64` 验证。
2. **客体内离线 C 编译（`make test-offline-c-riscv` / `make test-offline-c-aarch64`）**：
   - BoarOS 和参考 Linux 各自在客体内运行同一套原生 Alpine 工具链，完成预处理（`-E`）、编译（`-S`）、汇编（`as`）、静态链接和运行。宿主机逐项比较各阶段退出码、产物的 SHA-256 摘要及运行输出，并用 `e2fsck` 检查磁盘。
   - AArch64 入口覆盖 512 MiB／EL1 和 1 GiB／EL2。`make test-offline-c-tmpfs-aarch64` 在同样的启动配置下使用临时文件系统（Temporary File System，tmpfs）作为编译工作目录，关机前把证据复制到根盘。
3. **真实上游系统级观测与调试工具**：
   - **原生 eBPF 工具链**：运行未经修改的 `bpftool`、`libbpf` 示例程序与 `bpftrace`，直接读取 BoarOS 内核通过 `pahole` 自生成的 `/sys/kernel/btf/vmlinux` 类型信息，并挂载套接字过滤与 `raw_syscalls` 系统调用跟踪点。
   - **进程调试器与权限库**：使用真实上游 `strace 7.3` 验证三架构 `ptrace` 系统调用拦截与寄存器读取；使用真实 `libacl` 与 Linux 测试项目（Linux Test Project，LTP）的 `acl1` 验证 POSIX 访问控制列表继承与重启持久化。

---

## 三、常用验证入口速查

| 验证层级 | 典型命令入口 | 验证内容 |
| :--- | :--- | :--- |
| **宿主并发与故障注入** | `make test-sync-host` / `make test-wait-host` / `make test-mm-pin-host` / `make test-ext4-backend-parallel-host` / `make test-bpf-host` | 锁序与并发交错、页固定借用、多核目录并行、eBPF 校验与 BTF 解析 |
| **三架构基础与驱动** | `make test-riscv` / `make test-loongarch` / `make test-aarch64-boot` / `make test-aarch64-shell` | RISC-V 64、LoongArch 64 与 AArch64 核心子系统与驱动回归 |
| **多核 SMP 验证** | `make test-user-smp-riscv` / `make test-user-smp-composition-riscv` / `make test-user-smp-composition-aarch64` | 真实用户态多核调度、跨核 TLB、并发缺页与多子系统组合压力 |
| **内核栈帧预算** | `make test-stack-usage` / `make test-stack-usage-la` / `make test-stack-usage-aarch64` | 核对编译器生成的单函数栈占用。AArch64 检查 8 核生产内核，按实际内核栈、异常帧和保留空间计算预算 |
| **Linux 专题对照** | `make test-selected-abi-riscv` | 定位向量读写、映射、套接字及其它边界 |
| **真实程序与离线编译** | `make test-offline-c-riscv` / `make test-offline-c-aarch64` / `make inventory-userland-aarch64` | 客体内离线 C 编译闭环与 229 项真实程序清单 |

更多测试目录组织方式见 [测试目录说明](../tests/README.md)；各模块的定向测试入口收束在对应子系统文档末尾。
