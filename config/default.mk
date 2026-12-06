# Kernel diagnostics on RISC-V and LoongArch.
LOCK_DEBUG ?= 0
COST_DIAGNOSTICS ?= 0

# Fallback IPv4 address and netmask for a guest interface.
NET_IPV4 ?= 0x0a4d0002
NET_NETMASK ?= 0xffffff00

# RISC-V. SMP_CPUS takes effect when SMP is enabled.
SMP ?= 0
SMP_CPUS ?= 2
USER_SMP ?= 0

# LoongArch. LA_SMP_CPUS takes effect when LA_SMP is enabled.
LA_SMP ?= 0
LA_SMP_CPUS ?= 2

# AArch64. Multicore builds enable user scheduling on multiple CPUs by default.
AARCH64_CPUS ?= 1
AARCH64_USER_SMP ?= $(if $(filter-out 1,$(AARCH64_CPUS)),1,0)
