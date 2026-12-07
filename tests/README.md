# 测试目录说明

根目录的 `make test-*` 目标由 [`tests/build.mk`](build.mk) 与 [`tests/loongarch/build.mk`](loongarch/build.mk) 统一组织，各子系统手册末尾也列出了对应的定向检查入口。整体测试思路与验证闭环见[接口行为与验证](../docs/verification.md)。

---

## 一、目录职责划分

| 目录 | 定位与验证内容 |
| :--- | :--- |
| `host/` | **宿主机单元测试与故障注入**：直接编译内核生产源码，用确定性多线程握手和人为注入的内存/磁盘故障，验证原子回滚、引用计数归还、锁序审计与等待完成语义 |
| `riscv/`、`loongarch/`、`aarch64/` | **单架构客机验收**：在对应架构的 QEMU `virt` 虚拟机中验证启动引导、页表、异常陷入、向量/安全扩展、外设中断与 DMA 隔离 |
| `smp/` | **多核对称多处理（SMP）验证**：在 1～8 核配置下验证从核启停、跨核调度、负载均衡、跨核地址转换缓存（TLB）失效与多子系统组合压力 |
| `common/` | **三架构共用测试夹具**：跨架构复用的启动辅助、断言库与公共镜像工具 |
| `diff-abi/` | **Linux 系统调用专题差分对照**：将同一份用户程序与磁盘模板分别交给 BoarOS 和固定版本 Linux，逐条比对返回值、错误码与可观察状态 |
| `userland/`、`workloads/` | **真实程序与生态验收**：客机执行器、229 项真实程序清单（BusyBox、`libc-test`）、离线 C/Lua 自编译、数据库恢复及 eBPF/网络/安全功能消费者 |
| `cost/` | **性能诊断与观测工具**：诊断快照解析器、受控对照镜像夹具与 RISC-V 系统调用入口追踪插件 |
| `tools/` | **构建与预算检查**：外部输入清单校验与三架构生产内核单函数栈帧预算检查 |

---

## 二、快速运行示例

```sh
# 宿主并发与存储恢复测试（无需 QEMU，数秒完成）
make test-mm-pin-host
make test-lwext4-recovery-host

# 架构与多核基础验收
make test-riscv
make test-loongarch
make test-aarch64-boot

# 查看用户态测试执行器帮助
python3 -B tests/userland/run.py --help
```

一次性探针、运行盘副本与测量日志统一放置在已被 Git 忽略的 `build/` 目录下，不提交入仓库。修改单个子系统时，建议先运行对应模块文档末尾列出的短检查，再扩大回归范围。

相关文档：[接口行为与验证](../docs/verification.md) · [Linux 系统调用专题对照](../docs/modules/differential-abi.md) · [第三方来源与许可](../docs/third-party.md)
