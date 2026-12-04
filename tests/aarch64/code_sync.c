#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <unistd.h>

#define CHECK(condition) do { \
    if (!(condition)) { dprintf(2, "AArch64 CODE-SYNC FAIL line=%d\n", __LINE__); exit(1); } \
} while (0)

static atomic_uint stage;
static int (*code)(void);

static void pin(int cpu)
{
    cpu_set_t mask;
    CPU_ZERO(&mask);
    CPU_SET(cpu, &mask);
    CHECK(!sched_setaffinity(0, sizeof(mask), &mask));
    CHECK(sched_getcpu() == cpu);
}

static void *peer(void *argument)
{
    (void)argument;
    pin(1);
    CHECK(code() == 19);
    atomic_store_explicit(&stage, 1, memory_order_release);
    while (atomic_load_explicit(&stage, memory_order_acquire) != 2) {}
    CHECK(code() == 73);
    return NULL;
}

int main(void)
{
    pin(0);
    uint32_t *page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(page != MAP_FAILED);
    page[0] = 0x52800000 | (19U << 5); /* mov w0, #19 */
    page[1] = 0xd65f03c0;             /* ret */
    CHECK(!mprotect(page, 4096, PROT_READ | PROT_EXEC));
    code = (void *)page;
    pthread_t thread;
    CHECK(!pthread_create(&thread, NULL, peer, NULL));
    while (atomic_load_explicit(&stage, memory_order_acquire) != 1) {}
    CHECK(!mprotect(page, 4096, PROT_READ | PROT_WRITE));
    page[0] = 0x52800000 | (73U << 5); /* mov w0, #73 */
    CHECK(!mprotect(page, 4096, PROT_READ | PROT_EXEC));
    atomic_store_explicit(&stage, 2, memory_order_release);
    CHECK(!pthread_join(thread, NULL) && !munmap(page, 4096));
    puts("AArch64 CODE-SYNC PASS");
    CHECK(!fflush(stdout));
    (void)reboot(RB_POWER_OFF);
    return 0;
}
