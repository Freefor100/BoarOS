# 第三方来源与许可

BoarOS 内核采用 GNU 通用公共许可证第 2 版（GNU General Public License version 2，GPL-2.0-only）。随仓库分发的第三方组件保留各自的上游许可证。详见 [BoarOS 许可证](../LICENSE)。

---

## 一、随仓库分发的组件

| 组件 | 在 BoarOS 中的用途 | 上游来源与许可 |
| :--- | :--- | :--- |
| **lwIP 2.2.1** | 提供 IPv4 / IPv6、TCP、UDP 与 ICMP 协议状态机；BoarOS 在其外层实现套接字对象、多核 TCP 归属分片、等待唤醒与网络命名空间隔离。 | [lwIP](https://github.com/lwip-tcpip/lwip/tree/STABLE-2_2_1_RELEASE) · [BSD-3-Clause](../third_party/lwip/COPYING) |
| **lwext4** | 解析 ext2/ext3/ext4 磁盘格式、区段树与位图分配；BoarOS 在其上实现统一页缓存、延迟分配、多核目录锁与分组日志写回。 | [lwext4](https://github.com/gkostka/lwext4) · [GPL-2.0](../third_party/lwext4/LICENSE) |
| **BLAKE2s** | 为密码学安全伪随机数生成器混入外部熵材料。 | [Linux 内核实现](https://github.com/torvalds/linux/blob/master/lib/crypto/blake2s.c) · [GPL-2.0 OR MIT](../kernel/blake2s.c) |
| **ChaCha20 分组函数** | 在用户态生成随机数，分组运算期间密钥保存在寄存器中。 | [Linux 7.2](https://github.com/torvalds/linux/tree/v7.2/arch) · GPL-2.0 · [RISC-V](../arch/riscv/vdso_chacha.S)、[LoongArch](../arch/loongarch/vdso_chacha.S)、[AArch64](../arch/aarch64/vdso_chacha.S) |
| **pahole 1.28 / elfutils 0.192** | 供宿主机离线构建 `pahole`，从三架构内核的 DWARF 调试信息生成 BPF 类型格式（BPF Type Format，BTF）。 | [dwarves](https://fedorapeople.org/~acme/dwarves/) · [elfutils](https://sourceware.org/elfutils/) · 许可见 `third_party/sources/` 原始归档 |

### 内核所用的公开安全修复

下表记录通用漏洞与披露（Common Vulnerabilities and Exposures，CVE）编号、补丁来源及 BoarOS 的检查范围。两个组件均保留本地改动，表中列出的是按功能移植或核对的修复。

| 组件与编号 | 内核执行的检查 | 参考补丁 |
| :--- | :--- | :--- |
| lwIP · CVE-2026-147166 | 传输控制协议（Transmission Control Protocol，TCP）接收端在乱序报文段入队前，按接收窗口右边界裁剪数据，并确认连接结束标志占用的序号也在窗口内。 | [lwIP 3b94c1ab](https://github.com/lwip-tcpip/lwip/commit/3b94c1abb752ae416be47452b9c8c4a62a7eba22) |
| lwext4 · CVE-2025-71474、CVE-2026-138369、CVE-2026-138370 | 挂载时检查块组描述符表和预留块的数量。首次分配时先核对位图、索引节点表和块组的实际范围，允许合法的跨组布局。 | [lwext4 b9c842f1](https://github.com/gkostka/lwext4/commit/b9c842f168e6044bd03fe34e1237eda33c299908) · [Aladdin R&D 2760ed20](https://github.com/Aladdin-R-D/lwext4/commit/2760ed20808fd63b0fde9150157531fe8190c0b7) |
| lwext4 · CVE-2025-70100、CVE-2025-71473、CVE-2026-138371 | 设置逻辑块大小前核对物理扇区大小。挂载时检查索引节点大小、每组节点数和位图容量。 | [lwext4 b9c842f1](https://github.com/gkostka/lwext4/commit/b9c842f168e6044bd03fe34e1237eda33c299908) |
| lwext4 · CVE-2025-70101、CVE-2026-138368 | 区段树查找前检查节点深度、容量和条目数。读取或写入目录索引校验和时，检查条目数与所在块的可用空间。 | [lwext4 4cd34857](https://github.com/gkostka/lwext4/commit/4cd3485702a0b174c5a308a793ae1b7b0b3fbf5b) · [Aladdin R&D 2760ed20](https://github.com/Aladdin-R-D/lwext4/commit/2760ed20808fd63b0fde9150157531fe8190c0b7) |

---

### 比赛辅助盘

兼容分支还随仓库提供 e2fsprogs、Coreutils、Dash、Binutils、file、GNU Awk、Shadow 和 iproute2 的源码归档。它们在构建时编译为目标架构的用户态工具。各组件的版本与上游下载地址见[工具来源](../tests/oscomp/inputs.json)，使用这些工具的场景见[评测环境](modules/oscomp-compat.md#工具分区提供什么)。

## 二、用户态程序、运行库与验证工具

下表说明各程序用来验证哪些能力。构建所用的参考源码和工具链版本见[来源清单](../references/sources.tsv)。

| 类别 | 软件与固定版本 | 在 BoarOS 中的用途 | 上游来源 |
| :--- | :--- | :--- | :--- |
| **基础命令** | **BusyBox 1.37.0**（Alpine v3.23 静态/动态包，覆盖 RISC-V 64、LoongArch 64、AArch64） | 提供交互式根盘 Shell、基础命令与 229 项程序清单中的 BusyBox 测例 | [BusyBox](https://busybox.net/) · [Alpine 软件包](https://dl-cdn.alpinelinux.org/alpine/v3.23/main/) · GPL-2.0-only |
| **C 运行库与编译器** | **musl 1.2.5**、**glibc 2.44**、**GCC 15.1.0**、Alpine 原生工具链（RISC-V GCC 14.2.0 / AArch64 GCC 15.2.0 / GNU Make 4.4.1） | 验证静态与动态 ELF 装载、线程局部存储（TLS）与客体机内离线原生 C 编译 | [musl](https://musl.libc.org/) · [glibc](https://www.gnu.org/software/libc/) · [GCC](https://gcc.gnu.org/) |
| **数据库与脚本** | **SQLite 3.53.4**、**DuckDB**、**RocksDB**、**PostgreSQL**、**Lua 5.4.3** | 验证事务持久化、写前日志（WAL）恢复、临时文件排序、后台归并与客体机自编译项目 | [SQLite](https://sqlite.org/) · [DuckDB](https://duckdb.org/) · [RocksDB](https://rocksdb.org/) · [PostgreSQL](https://www.postgresql.org/) · [Lua](https://www.lua.org/) |
| **开发工具与网络服务** | **Git**、**NGINX**、**strace 7.3** | 验证工作树扫描、高并发回环反向代理以及三架构 `ptrace` 系统调用跟踪（`strace` 由 [`tools/build-strace.py`](../tools/build-strace.py) 构建） | [Git](https://git-scm.com/) · [NGINX](https://nginx.org/en/) · [strace](https://github.com/strace/strace/releases/tag/v7.3)（LGPL-2.1-or-later） |
| **原生构建** | **Ninja 1.13.2**、**zlib 1.3.1**、**Linux 内核源码** | 在客机中进行完整编译和增量构建，检查生成的程序或内核文件 | [Ninja](https://ninja-build.org/) · [zlib](https://zlib.net/) · [Linux](https://www.kernel.org/) |
| **数据访问与网络服务** | **LMDB 0.9.33**、**Redis**、**NATS Server 2.11.8**、**HAProxy 3.2.5** | 验证多个进程共享文件映射、后台快照期间更新键、订阅者接收消息和短连接转发 | [LMDB](https://git.openldap.org/openldap/openldap/-/tree/mdb.master/libraries/liblmdb) · [Redis](https://redis.io/) · [NATS](https://nats.io/) · [HAProxy](https://www.haproxy.org/) |
| **安全与权限测例** | **attr 2.5.2**、**acl 2.3.2**、**LTP `acl1`**、**libcap 2.76** | 验证扩展属性（xattr）、POSIX 访问控制列表（ACL）继承与进程能力集（Capabilities） | [Savannah attr/acl](https://savannah.nongnu.org/) · [LTP](https://github.com/linux-test-project/ltp) · [libcap](https://www.kernel.org/pub/linux/libs/security/linux-privs/libcap2/) |
| **eBPF 生态工具** | **bpftrace 0.27.1**、**libbpf**、**LLVM 23.1.4**、**BCC 0.35.0**、**elfutils 0.194** | 验证内核 BTF 读取、eBPF 程序加载校验、套接字过滤与跟踪点观测 | [bpftrace](https://github.com/bpftrace/bpftrace) · [libbpf](https://github.com/libbpf/libbpf) · [LLVM](https://llvm.org/) · [BCC](https://github.com/iovisor/bcc) |

---

## 三、规范与开发参考资料

| 参考来源 | 用途 |
| :--- | :--- |
| [Linux 内核源码](https://github.com/torvalds/linux) · [Linux 内核文档](https://docs.kernel.org/) · [Linux man-pages](https://www.kernel.org/doc/man-pages/) | 核对系统调用 ABI、错误码顺序与内核并发语义，并构建同程序差分验证所用的固定参考内核 |
| [QEMU](https://gitlab.com/qemu-project/qemu) · [OpenSBI](https://github.com/riscv-software-src/opensbi) | 核对 `virt` 平台设备模型、中断控制器、SMMUv3 及 RISC-V 固件引导/多核接口 |
| [RISC-V 架构手册](https://docs.riscv.org/reference/isa/) · [LoongArch 架构手册](https://github.com/loongson/LoongArch-Documentation) · [Arm Architecture Reference Manual (Armv8-A / GICv3 / SMMUv3)](https://developer.arm.com/documentation) | 核对三架构指令集、页表编码、异常级别、中断控制器与内存/安全扩展语义 |
| [NVMe Base / PCIe 规范](https://nvmexpress.org/specifications/) · [OASIS VirtIO 规范](https://docs.oasis-open.org/virtio/virtio/v1.2/virtio-v1.2.html) | 核对 VirtIO 分裂队列、PCIe MSI-X 与 NVMe 提交/完成队列协议 |
| [VisionFive 2 板级文档](https://doc-en.rvspace.org/) · [全国大学生计算机系统能力大赛规则](https://gitlab.eduxiji.net/csc1/csc-os/os2026) · [公开测例](https://github.com/oscomp/testsuits-for-oskernel) · [评测框架](https://github.com/oscomp/autotest-for-oskernel) | 规划实板移植与核对比赛评测规则及判分口径 |

全部自动化脚本下载或核验的外部输入统一登记在 [`references/sources.tsv`](../references/sources.tsv)。
