# BoarOS OSComp 评测兼容分支

`oscomp-compat` 分支专门维护全国大学生计算机系统能力大赛操作系统内核赛（OS Kernel Competition，OSComp）的 **RISC-V 64** 与 **LoongArch 64** 双架构交付构建、官方双盘启动引导、单测例监督框架与评测环境适配。

所有通用操作系统内核代码均在 [main 分支](https://github.com/Freefor100/BoarOS/tree/main)开发与验证后再单向合入本分支；本分支聚焦于**按比赛规则挂载官方双盘并扫盘执行测例、补齐 [初赛](https://github.com/oscomp/testsuits-for-oskernel/tree/pre-2025) （尤其是复杂的 LTP 测评所需的配置）测试盘中缺失的LTP测例依赖的标准用户态工具、系统账户、设备节点等，以及测评需要的测例监督环境**，确保比赛交付与本地复现的一致性。

该分支独有测例相关文档，以及独有的针对oscomp相关的README。详细设计文档在docs/ 下，项目README请移步main分支
---

## 一、官方容器离线构建

本分支默认交付入口为 `make all`。在仓库根目录执行以下命令，即可在[官方评测构建镜像](https://github.com/oscomp/autotest-for-oskernel)中以**完全离线（`--network none`）**方式生成全部双架构提交产物：

```sh
docker run --rm --network none --user "$(id -u):$(id -g)" \
  --mount "type=bind,source=$PWD,target=/coursegrader/submit" \
  --workdir /coursegrader/submit \
  zhouzhouyi/os-contest:20260510 make all
```

构建完成后，仓库根目录将生成四份标准交付文件：

| 产物文件 | 适用架构 | 核心内容与用途 |
| :--- | :--- | :--- |
| `kernel-rv` | RISC-V 64 | 内嵌评测启动配置的 RISC-V 64 位内核镜像 |
| `kernel-la` | LoongArch 64 | 内嵌评测启动配置的 LoongArch 64 位内核镜像 |
| `disk.img` | RISC-V 64 | 2,304 MiB 主引导记录（MBR）辅助盘：一次性启动熵槽 + 只读工具分区（ext4）+ FAT32 分区 + 2 GiB LTP 暂存分区（ext4） |
| `disk-la.img` | LoongArch 64 | 对应 LoongArch 64 架构的 2,304 MiB MBR 辅助盘（另含 LoongArch musl 调度转发共享库 `linux-sched.so`） |

> [!NOTE]
> **双盘分工与本地可反复利用测试盘机制**
> - **两块虚拟磁盘**：虚拟机同时挂载两块盘——第一块盘（`/dev/vda`）是官方初赛发布盘（`sdcard-rv.img` / `sdcard-la.img`，装着官方测例并作为根文件系统 `/` 挂载），第二块盘（`/dev/vdb`）是我们构建的辅助盘（`disk.img` / `disk-la.img`，提供只读工具分区 `/boaros-tools`、FAT32 分区、2 GiB LTP 暂存分区与一次性启动熵种子）。
> - **保护官方原盘（在我本地固定位置）不被写脏**：运行初赛时，客机启动脚本需要在第一块根盘（`/dev/vda`）上补建缺失的 `/etc/passwd`、`/etc/group`，以及测例也会写入临时文件。为了避免改坏我的Linux上的官方原始原盘、同时省去每次完整复制几 GiB 镜像的开销，`make test-oscomp-pre` 会把宿主机官方原盘当作只读底盘（backing file），用 `qemu-img create -f qcow2 -b ...` 为其套上一层临时的 **QEMU 写时复制镜像（QEMU Copy-On-Write version 2，QCOW2）** 挂载为 `/dev/vda`——客机（Guest OS 即QEMU中运行的BoarOS）读取原盘内容时直接读只读底盘，所有启动补齐与测试写入都只落在临时 QCOW2 差分层中，原盘始终保持干净。官方测评环境不走这个路径，直接读写挂载的ext4测试盘。

---

## 二、本地评测与常用命令速查

| 命令 | 适用阶段与用途 |
| :--- | :--- |
| `make all` | 完全离线构建 `kernel-rv`、`kernel-la`、`disk.img` 与 `disk-la.img` |
| `make test-oscomp-host` | 运行评测脚本、双盘布局、离线工具哈希与引导逻辑的宿主机单元测试 |
| `make test-oscomp-riscv` / `make test-oscomp-loongarch` | 使用本地 QEMU 运行单架构初赛全组诊断 |
| `make test-oscomp-compat` | 使用本地 QEMU 串行运行 RISC-V 64 与 LoongArch 64 初赛全组诊断 |
| `make test-oscomp-pre` | 在官方容器环境中以“只读原盘 + QCOW2 写时复制层”完整复现初赛官方流程与判分 |
| `make test-oscomp-final` | 启动 8 核 / 8 GiB 内存配置运行 `final-2026` 公开镜像（CAgent 与 BuildStorm） |

---

## 三、专题文档导航（面向读者与评审）

关于测例问题的分析可供不熟悉测例的读者了解当前测例的一些问题，价值极高！

| 文档 | 核心内容 |
| :--- | :--- |
| **[OSComp 双架构评测环境适配](docs/modules/oscomp-compat.md)** | 官方双盘几何布局、离线交叉编译工具清单、一次性启动熵注入协议、PID 1 引导与基于 `pidfd` 的单项监督器、决赛运行入口 |
| **[OSComp 官方测例问题与兼容说明](docs/learning/oscomp-test-issues.md)** | 按问题成因逐类拆解官方测试盘与判分脚本的技术背景、涉及的 Linux 系统调用原型与宏常量含义、环境补齐依据与 188 项 LTP 跳过表分类说明，例如官方盘中测例问题、测例评分口径等分析 |
| **[系统调用覆盖与语义索引](docs/syscalls.md)** | 按名称或编号查阅 BoarOS 已接入的 Linux 应用二进制接口（ABI）系统调用、参数宏定义与错误码 |
| **[main 分支通用文档](https://github.com/Freefor100/BoarOS/tree/main)** | 内核总体架构、多核锁序与安全回收设计、性能工程、验证体系与开发环境指南 |
