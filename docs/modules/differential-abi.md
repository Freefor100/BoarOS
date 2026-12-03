# Linux 系统调用专题对照

遇到返回值、错误顺序或可观察状态难以从手册判定的情况，可以在参考 Linux 和 BoarOS 上执行同一个原始系统调用程序。每个专题明确挑选要观察的调用、输入和结果字段。例如，向量写入测试把一个缓冲区横跨可读页和无访问权限的页，再比较两套内核返回的字节数和文件内容。进程创建和信号测试则观察子进程退出状态及退出前保存的状态。

## 选择专题

| 要检查的行为 | RISC-V 入口 | LoongArch 入口 |
| --- | --- | --- |
| 定位向量读写、文件锁、映射和套接字参数 | `make test-selected-abi-riscv` | `make test-selected-abi-loongarch` |
| 信号等待与返回帧 | `make test-signal-wait-abi-riscv test-sigreturn-boundary-riscv` | `make test-signal-wait-abi-loongarch test-sigreturn-boundary-loongarch` |
| 子进程状态、资源用量和间隔定时器 | `make test-waitid-abi-riscv test-usage-abi-riscv test-itimer-abi-riscv` | `make test-waitid-abi-loongarch test-usage-abi-loongarch test-itimer-abi-loongarch` |
| 程序装载和栈权限 | `make test-elf-boundary-riscv` | `make test-elf-boundary-loongarch` |
| 调度交接 | `make test-scheduler-handoff-riscv` | `make test-scheduler-handoff-loongarch` |

其它专题及各自的记录清单见[测试构建规则](../../tests/diff-abi/Makefile.inc)。公开接口的调用形式、实现边界和对应源码从[系统调用索引](../syscalls.md)进入。

## 两侧怎样执行和比较

构建规则为所选架构编译一个可执行与可链接格式（Executable and Linkable Format，ELF）程序。执行器将同一个程序装入 ext4 模板盘，分别复制出两张运行盘，两侧通过相同的虚拟机机型和内存配置启动。参考内核版本由仓库固定，配置启用该专题所用的接口。LoongArch 的默认对照覆盖 512 MiB 和 1 GiB。

程序按专题清单报告记录。执行器核对每项是否出现、记录顺序和字段是否一致，并检查两侧退出状态和磁盘一致性。以两个时间值的先后关系作为断言时，执行器比较这个关系，保留独立运行产生的原始时间戳供排查。比较器自测包含缺失记录、重复记录、数值不同和进程异常等输入。 [执行器](../../tests/diff-abi/harness.py) · [记录比较自测](../../tests/diff-abi/test_harness.py) · [固定参考内核](../../references/sources.tsv)

## 复跑一个专题

构建入口会准备该专题的程序，并给执行器传入程序和清单。已有内核和程序时，可以指定相同的两个参数复跑。例如，定位向量输入输出等边界使用下列命令。

```sh
make test-diff-abi-host
make test-selected-abi-riscv

python3 -B tests/diff-abi/harness.py \
  --arch riscv --kernel kernel-rv \
  --program build/diff-abi/selected-rv \
  --case-manifest tests/diff-abi/selected-cases.txt \
  --memory 512M --timeout 180 --output build/selected-abi-rv
```

输出目录保存输入身份、双方串口日志、提取后的记录和差异结果。复盘时先从 `metadata.json` 确定执行阶段，再按记录名称检查双方原始输出。只构建或缓存 RISC-V 参考内核时使用 `make build-diff-abi-linux`。
