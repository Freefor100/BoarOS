# 测试目录

根目录的 `make test-*` 目标由 [测试规则](build.mk) 和 [LoongArch 测试规则](loongarch/build.mk) 提供。各模块文档列出与其设计相对应的检查入口。

| 目录 | 用途 |
|---|---|
| `host/` | 在宿主机上编译生产源码，用受控的故障和并发交错检查回滚、引用归还与等待完成 |
| `riscv/`、`loongarch/`、`smp/` | 在客体机中验证启动、异常、硬件设备和多核执行 |
| `common/` | 两架构共用的测试夹具 |
| `diff-abi/` | 用同一个用户程序对照 BoarOS 和 Linux 的返回值与可观察副作用 |
| `userland/`、`workloads/` | 客体机执行器、实际功能消费者和上游程序清单 |
| `cost/` | 现用执行器共用的诊断快照解析、镜像夹具和系统调用追踪插件 |
| `tools/` | 构建输入与内核栈检查 |

```sh
make test-mm-pin-host
make test-lwext4-recovery-host
python3 -B tests/userland/run.py --help
```

一次性探针、运行镜像和测量日志放在 Git 忽略的 `build/`。修改几个模块时，从对应的短检查开始。 [验证方法](../docs/verification.md) · [第三方来源与许可](../docs/third-party.md)
