#include <kernel/random.h>
#include <kernel/vdso.h>

#include <arch/context.h>
#include <kernel/blake2s.h>
#include <kernel/scheduler.h>
#include <kernel/errno.h>
#include <string.h>
#include <stddef.h>
#include <stdint.h>

struct kernel_random_state {
    uint32_t key[8];
    uint8_t seeded;
    unsigned credited_bits;
};

static struct kernel_random_state random_state;
static struct kernel_raw_lock key_lock = {
    .rank = KERNEL_RAW_RANK_WAIT_QUEUE, .initialized = KERNEL_RAW_INITIALIZED
};
static struct kernel_wait_queue ready_queue;

void kernel_random_erase(void *buffer, size_t size)
{
    /* 同Linux memzero_explicit：复用宽字清零，指针和memory clobber防止擦除被删。 */
    memset(buffer, 0, size);
    __asm__ volatile("" : : "r"(buffer) : "memory");
}


static uint32_t load32(const uint8_t *bytes)
{
    return (uint32_t)bytes[0] |
           ((uint32_t)bytes[1] << 8U) |
           ((uint32_t)bytes[2] << 16U) |
           ((uint32_t)bytes[3] << 24U);
}

static void store32(uint8_t *bytes, uint32_t value)
{
    bytes[0] = (uint8_t)value;
    bytes[1] = (uint8_t)(value >> 8U);
    bytes[2] = (uint8_t)(value >> 16U);
    bytes[3] = (uint8_t)(value >> 24U);
}

static uint32_t rotate_left(uint32_t value, uint32_t amount)
{
    return (value << amount) | (value >> (32U - amount));
}

static void quarter_round(uint32_t *a,
                          uint32_t *b,
                          uint32_t *c,
                          uint32_t *d)
{
    *a += *b;
    *d ^= *a;
    *d = rotate_left(*d, 16U);
    *c += *d;
    *b ^= *c;
    *b = rotate_left(*b, 12U);
    *a += *b;
    *d ^= *a;
    *d = rotate_left(*d, 8U);
    *c += *d;
    *b ^= *c;
    *b = rotate_left(*b, 7U);
}

/* RV压缩指令可让32位store跨代码页；让热点block主体留在同一页内，
 * 避免QEMU反复拆分输出循环。当前主体小于2 KiB。 */
#if defined(__riscv)
__attribute__((aligned(2048)))
#endif
void kernel_random_chacha20_block(
    const uint8_t key[32],
    const uint8_t nonce[12],
    uint32_t counter,
    uint8_t output[64])
{
    static const uint8_t constants[16] = {
        'e', 'x', 'p', 'a', 'n', 'd', ' ', '3',
        '2', '-', 'b', 'y', 't', 'e', ' ', 'k',
    };
    uint32_t state[16];
    uint32_t working[16];
    uint32_t index;

    if (key == 0 || nonce == 0 || output == 0) {
        return;
    }
    state[0] = load32(constants);
    state[1] = load32(constants + 4U);
    state[2] = load32(constants + 8U);
    state[3] = load32(constants + 12U);
    for (index = 0U; index < 8U; index++) {
        state[4U + index] = load32(key + index * 4U);
    }
    state[12] = counter;
    state[13] = load32(nonce);
    state[14] = load32(nonce + 4U);
    state[15] = load32(nonce + 8U);
    for (index = 0U; index < 16U; index++) {
        working[index] = state[index];
    }
    for (index = 0U; index < 10U; index++) {
        quarter_round(&working[0], &working[4], &working[8], &working[12]);
        quarter_round(&working[1], &working[5], &working[9], &working[13]);
        quarter_round(&working[2], &working[6], &working[10], &working[14]);
        quarter_round(&working[3], &working[7], &working[11], &working[15]);
        quarter_round(&working[0], &working[5], &working[10], &working[15]);
        quarter_round(&working[1], &working[6], &working[11], &working[12]);
        quarter_round(&working[2], &working[7], &working[8], &working[13]);
        quarter_round(&working[3], &working[4], &working[9], &working[14]);
    }
    for (index = 0U; index < 16U; index++) {
        store32(output + index * 4U, working[index] + state[index]);
    }
    kernel_random_erase(state, sizeof(state));
    kernel_random_erase(working, sizeof(working));
}


struct kernel_wait_queue *kernel_random_wait_queue(void)
{
    if (ready_queue.initialized != KERNEL_WAIT_QUEUE_INITIALIZED)
        kernel_wait_queue_init(&ready_queue);
    return &ready_queue;
}

unsigned kernel_random_credited_bits(void)
{ return __atomic_load_n(&random_state.credited_bits, __ATOMIC_ACQUIRE); }
int kernel_random_ready(void) { return kernel_random_credited_bits() == 256U; }
int kernel_random_available(void) { return __atomic_load_n(&random_state.seeded, __ATOMIC_ACQUIRE) != 0U; }

void kernel_random_mix(const void *data, size_t size)
{
    const uint8_t *p = data;
    uint8_t input[64];
    if (!data || !size) return;
    while (size) {
        size_t n = size > 32U ? 32U : size;
        {
            KERNEL_IRQ_LOCK_SCOPE(guard, &key_lock);
            memcpy(input, random_state.key, 32U);
            memcpy(input + 32U, p, n);
            kernel_blake2s(input, 32U + n, (uint8_t *)random_state.key);
            __atomic_store_n(&random_state.seeded, 1U, __ATOMIC_RELEASE);
        }
        p += n;
        size -= n;
    }
    kernel_random_erase(input, sizeof(input));
#if KERNEL_HAS_VDSO_ELF
    if (kernel_random_ready()) kernel_vdso_random_reseed();
#endif
}

void kernel_random_credit_bits(unsigned bits)
{
    uintptr_t irq = arch_interrupt_save();
    unsigned old=kernel_random_credited_bits();
    unsigned next;
    do {
        if (old==256U || !bits) { arch_interrupt_restore(irq); return; }
        next=old+(bits<256U-old ? bits : 256U-old);
    } while (!__atomic_compare_exchange_n(&random_state.credited_bits,&old,next,0,
                                          __ATOMIC_RELEASE,__ATOMIC_RELAXED));
    if (next==256U) {
#if KERNEL_HAS_VDSO_ELF
        kernel_vdso_random_reseed();
#endif
        (void)kernel_wait_queue_wake_all(kernel_random_wait_queue());
    }
    arch_interrupt_restore(irq);
}

enum kernel_random_status kernel_random_initialize(const uint8_t *seed,
                                                   size_t seed_size)
{
    if (!seed || seed_size < 32U) return KERNEL_RANDOM_STATUS_UNAVAILABLE;
    kernel_random_mix(seed, seed_size);
    return KERNEL_RANDOM_STATUS_OK;
}

int kernel_random_wait_ready(int nonblock)
{
    uintptr_t irq = arch_interrupt_save();
    while (!kernel_random_ready()) {
        enum kernel_wait_wake_reason reason;
        if (nonblock) { arch_interrupt_restore(irq); return -KERNEL_EAGAIN; }
        if (KERNEL_WAIT_RECHECK(kernel_random_wait_queue(), 0, 1,
                                          &reason,
                (!kernel_random_ready())) != KERNEL_SCHEDULER_STATUS_OK) {
            arch_interrupt_restore(irq); return -KERNEL_EIO;
        }
        if (reason == KERNEL_WAIT_SIGNALLED) {
            arch_interrupt_restore(irq); return -KERNEL_EINTR;
        }
    }
    arch_interrupt_restore(irq);
    return 0;
}

enum kernel_random_status kernel_random_fill(void *buffer, size_t size)
{
    uint8_t key[32], block[64], nonce[12] = {0};
    uint8_t *p = buffer;
    uint32_t counter = 1U;
    if (!buffer && size) return KERNEL_RANDOM_STATUS_INVALID_ARGUMENT;
    if (!size) return KERNEL_RANDOM_STATUS_OK;
    {
        /* Each caller takes a distinct key; only ratcheting the shared key
         * needs exclusion against other CPUs and interrupt-time mixing. */
        KERNEL_IRQ_LOCK_SCOPE(guard, &key_lock);
        memcpy(key, random_state.key, sizeof(key));
        kernel_random_chacha20_block(key, nonce, 0U, block);
        memcpy(random_state.key, block, 32U);
    }
    size_t n = size > 32U ? 32U : size;
    memcpy(p, block + 32U, n);
    p += n; size -= n;
    while (size) {
        kernel_random_chacha20_block(key, nonce, counter++, block);
        if (!counter) {
            for (unsigned i = 0; i < sizeof(nonce); i++)
                if (++nonce[i]) break;
        }
        n = size > 64U ? 64U : size;
        memcpy(p, block, n); p += n; size -= n;
    }
    kernel_random_erase(key, sizeof(key));
    kernel_random_erase(block, sizeof(block));
    return KERNEL_RANDOM_STATUS_OK;
}
