# 第三方来源与许可

BoarOS 内核采用 GNU 通用公共许可证第 2 版（GNU General Public License version 2，GPL-2.0-only）。随仓库分发的组件保留各自的上游许可。 [BoarOS 许可证](../LICENSE)

## 随仓库分发的组件

| 组件 | 用途 | 上游来源与许可 |
| --- | --- | --- |
| lwIP 2.2.1 | 提供网络协议状态机。BoarOS 在接入层管理套接字、等待和连接归属。 | [lwIP](https://github.com/lwip-tcpip/lwip/tree/STABLE-2_2_1_RELEASE) · [BSD-3-Clause](../third_party/lwip/COPYING) |
| lwext4 | 解析 ext4 磁盘元数据，提供区段查询和分配。BoarOS 在其上实现页缓存、日志与写回。 | [lwext4](https://github.com/gkostka/lwext4) · [许可证](../third_party/lwext4/LICENSE) |
| BLAKE2s | 用于混合内核随机源。 | [Linux 内核实现](https://github.com/torvalds/linux/blob/master/lib/crypto/blake2s.c) · [本地源码及许可声明](../kernel/blake2s.c) |
| pahole 1.28、elfutils 0.192 | 供宿主离线构建。pahole 从内核调试信息生成伯克利包过滤器类型格式（BPF Type Format，BTF）。 | [dwarves](https://fedorapeople.org/~acme/dwarves/) · [elfutils](https://sourceware.org/elfutils/) · 许可见 `third_party/sources/` 内的原始归档 |

## 用户态程序

BusyBox 用于创建交互式根盘。其余表中程序作为独立的客体应用运行，用于验证兼容性和测量实际负载。

| 程序 | 在 BoarOS 中的用途 | 上游来源 |
| --- | --- | --- |
| BusyBox | 提供交互式命令解释器和基础命令。根盘使用 Alpine Linux v3.23 的静态包。 | [BusyBox](https://busybox.net/) · [Alpine 软件包](https://dl-cdn.alpinelinux.org/alpine/v3.23/main/) · GPL-2.0-only |
| Git | 检查工作树状态，覆盖目录遍历和文件属性查询。 | [Git](https://git-scm.com/) |
| SQLite | 运行事务与检查点，验证数据库持久化。 | [SQLite](https://sqlite.org/) |
| DuckDB | 测量冷、热列扫描和使用临时文件的排序。 | [DuckDB](https://duckdb.org/) |
| RocksDB | 测量随机读、持续写入与后台文件归并。 | [RocksDB](https://rocksdb.org/) |
| PostgreSQL | 运行建库、事务、检查点、排序和重启校验。 | [PostgreSQL](https://www.postgresql.org/) |
| NGINX | 运行回环反向代理，验证大响应和慢客户端并存时的进展。 | [NGINX](https://nginx.org/en/) |
| strace 7.3 | 验证 `ptrace` 系统调用跟踪。由 [构建脚本](../tools/build-strace.py) 生成客体程序。 | [strace](https://github.com/strace/strace/releases/tag/v7.3) · LGPL-2.1-or-later |
| e2fsprogs 1.47.2 | 在辅助盘提供格式化与检查工具，见[评测环境适配](modules/oscomp-compat.md)。 | [kernel.org 发布归档](https://www.kernel.org/pub/linux/kernel/people/tytso/e2fsprogs/v1.47.2/) · 原始归档内的 NOTICE 和许可证正文 |

## 开发参考

| 来源 | 用途 |
| --- | --- |
| [Linux 内核源码](https://github.com/torvalds/linux) · [Linux 内核文档](https://docs.kernel.org/) | 核对系统调用语义与内核机制，构建用于同程序差分验证的参考内核。 |
| [QEMU](https://gitlab.com/qemu-project/qemu) · [OpenSBI](https://github.com/riscv-software-src/opensbi) | 查模拟设备及 RISC-V 固件的引导与处理器核交接。 |
| [RISC-V 架构手册](https://docs.riscv.org/reference/isa/) · [LoongArch 架构手册](https://github.com/loongson/LoongArch-Documentation) · [VisionFive 2 板级文档](https://doc-en.rvspace.org/) | 核对指令、页表、异常和板级设备。 |
| [比赛规则](https://gitlab.eduxiji.net/csc1/csc-os/os2026) · [公开测例](https://github.com/oscomp/testsuits-for-oskernel) · [评测框架](https://github.com/oscomp/autotest-for-oskernel) | 查阅评测规则、测试程序及判分。 |

自动化构建读取 [外部输入清单](../references/sources.tsv)。
