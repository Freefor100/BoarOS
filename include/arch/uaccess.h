#ifndef BOAROS_ARCH_UACCESS_H
#define BOAROS_ARCH_UACCESS_H
#if defined(__riscv)
#include <arch/riscv/uaccess.h>
#define ARCH_UACCESS_NATIVE 1
#define arch_uaccess_result riscv_uaccess_result
#define arch_copy_to_user riscv_copy_to_user
#define arch_copy_from_user riscv_copy_from_user
#define arch_copy_string_from_user riscv_copy_string_from_user
#define arch_uaccess_fault_retryable riscv_uaccess_fault_retryable
#elif defined(BOAROS_ARCH_AARCH64)
#include <arch/aarch64/uaccess.h>
#define ARCH_UACCESS_NATIVE 1
#define arch_uaccess_result aarch64_uaccess_result
#define arch_copy_to_user aarch64_checked_copy_to_user
#define arch_copy_from_user aarch64_checked_copy_from_user
#define arch_copy_string_from_user aarch64_checked_copy_string_from_user
#define arch_uaccess_fault_retryable aarch64_uaccess_fault_retryable
#elif defined(__loongarch__)
#include <arch/loongarch/uaccess.h>
#define ARCH_UACCESS_NATIVE 1
#define arch_uaccess_result la_uaccess_result
#define arch_copy_to_user la_copy_to_user
#define arch_copy_from_user la_copy_from_user
#define arch_copy_string_from_user la_copy_string_from_user
#define arch_uaccess_fault_retryable la_uaccess_fault_retryable
#else
/* The host MM model uses the real software mapping/loan protocol. */
#define ARCH_UACCESS_NATIVE 0
#endif
#endif
