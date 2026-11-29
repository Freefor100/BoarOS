#include <kernel/block.h>
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

struct batch_disk {
    unsigned char bytes[64];
    unsigned writes, reads, batches;
    unsigned fail_at;
    enum kernel_block_status result;
    uint64_t order[32];
};

static enum kernel_block_status write_bytes(void *context, uint64_t offset,
                                           const void *buffer, size_t size)
{
    struct batch_disk *disk = context;
    disk->order[disk->writes++] = offset;
    if (disk->writes == disk->fail_at) return disk->result;
    memcpy(disk->bytes + offset, buffer, size);
    return KERNEL_BLOCK_STATUS_OK;
}

static enum kernel_block_status write_batch(void *context,
    const struct kernel_block_span *spans, size_t count)
{
    struct batch_disk *disk = context;
    disk->batches++;
    if (disk->result != KERNEL_BLOCK_STATUS_OK) return disk->result;
    for (size_t i = 0; i < count; i++) {
        if (!spans[i].size) continue;
        memcpy(disk->bytes + spans[i].offset, spans[i].buffer, spans[i].size);
    }
    return KERNEL_BLOCK_STATUS_OK;
}

static void test_write_batch(void)
{
    struct batch_disk disk = {0};
    struct kernel_block_device device = {
        .context = &disk, .write = write_bytes,
        .capacity_bytes = sizeof(disk.bytes), .logical_block_size = 512,
    };
    const char values[] = "abcdefgh";
    struct kernel_block_span spans[33] = {
        {16, values, 3}, {0, values + 3, 2}, {32, values + 5, 3},
    };
    assert(kernel_block_write_batch(0, spans, 3) == KERNEL_BLOCK_STATUS_INVALID);
    device.logical_block_size = 0;
    assert(kernel_block_write_batch(&device, spans, 3) == KERNEL_BLOCK_STATUS_INVALID);
    device.logical_block_size = 512;
    assert(kernel_block_write_batch(&device, 0, 1) == KERNEL_BLOCK_STATUS_INVALID);
    assert(kernel_block_write_batch(&device, spans, 33) == KERNEL_BLOCK_STATUS_INVALID);
    assert(kernel_block_write_batch(&device, 0, 0) == KERNEL_BLOCK_STATUS_OK);
    spans[3] = (struct kernel_block_span){64, 0, 0};
    assert(kernel_block_write_batch(&device, spans + 3, 1) == KERNEL_BLOCK_STATUS_OK);
    spans[3].offset = 65;
    assert(kernel_block_write_batch(&device, spans, 4) == KERNEL_BLOCK_STATUS_OUT_OF_RANGE);
    spans[3] = (struct kernel_block_span){63, values, 2};
    assert(kernel_block_write_batch(&device, spans, 4) == KERNEL_BLOCK_STATUS_OUT_OF_RANGE);
    spans[3] = (struct kernel_block_span){UINT64_MAX, values, 2};
    assert(kernel_block_write_batch(&device, spans, 4) == KERNEL_BLOCK_STATUS_OUT_OF_RANGE);
    spans[3] = (struct kernel_block_span){48, 0, 1};
    assert(kernel_block_write_batch(&device, spans, 4) == KERNEL_BLOCK_STATUS_INVALID);
    spans[3] = (struct kernel_block_span){18, values, 2};
    assert(kernel_block_write_batch(&device, spans, 4) == KERNEL_BLOCK_STATUS_INVALID);
    spans[3] = (struct kernel_block_span){15, values, 20};
    assert(kernel_block_write_batch(&device, spans, 4) == KERNEL_BLOCK_STATUS_INVALID);
    unsigned char empty[64] = {0};
    assert(!memcmp(disk.bytes, empty, sizeof(empty)) && !disk.writes && !disk.batches);
    assert(kernel_block_write_batch(&device, spans, 3) == KERNEL_BLOCK_STATUS_OK);
    assert(!memcmp(disk.bytes, "de", 2) && !memcmp(disk.bytes + 16, "abc", 3) &&
           !memcmp(disk.bytes + 32, "fgh", 3));
    assert(disk.writes == 3 && disk.order[0] == 16 && disk.order[1] == 0 && disk.order[2] == 32);
    const enum kernel_block_status failures[] = {
        KERNEL_BLOCK_STATUS_IO, KERNEL_BLOCK_STATUS_TIMEOUT,
        KERNEL_BLOCK_STATUS_UNSUPPORTED, KERNEL_BLOCK_STATUS_NO_MEMORY,
        KERNEL_BLOCK_STATUS_STATE,
    };
    for (size_t i = 0; i < sizeof(failures) / sizeof(failures[0]); i++) {
        disk = (struct batch_disk){.fail_at = 2, .result = failures[i]};
        assert(kernel_block_write_batch(&device, spans, 3) == failures[i]);
        assert(disk.writes == 2 && !memcmp(disk.bytes + 16, "abc", 3) &&
               !memcmp(disk.bytes + 32, empty, 3));
    }
    disk = (struct batch_disk){0};
    device.write_batch = write_batch;
    unsigned char before_bytes[64];
    memcpy(before_bytes, disk.bytes, sizeof(before_bytes));
    spans[3] = (struct kernel_block_span){18, values, 2};
    assert(kernel_block_write_batch(&device, spans, 4) == KERNEL_BLOCK_STATUS_INVALID);
    spans[3] = (struct kernel_block_span){63, values, 2};
    assert(kernel_block_write_batch(&device, spans, 4) == KERNEL_BLOCK_STATUS_OUT_OF_RANGE);
    spans[3] = (struct kernel_block_span){48, (void *)UINTPTR_MAX, 2};
    assert(kernel_block_write_batch(&device, spans, 4) == KERNEL_BLOCK_STATUS_INVALID);
    assert(!disk.batches && !memcmp(before_bytes, disk.bytes, sizeof(before_bytes)));
    spans[3] = (struct kernel_block_span){19, values + 3, 1};
    assert(kernel_block_write_batch(&device, spans, 4) == KERNEL_BLOCK_STATUS_OK);
    assert(disk.batches == 1 && !disk.writes && !memcmp(disk.bytes + 16, "abcd", 4));
    for (size_t i = 0; i < sizeof(failures) / sizeof(failures[0]); i++) {
        disk.result = failures[i];
        assert(kernel_block_write_batch(&device, spans, 4) == failures[i]);
    }
    spans[0] = (struct kernel_block_span){0, 0, 0};
    unsigned before = disk.batches;
    assert(kernel_block_write_batch(&device, spans, 1) == KERNEL_BLOCK_STATUS_OK);
    assert(disk.batches == before);
    disk = (struct batch_disk){0};
    for (size_t i = 0; i < 8; i++) spans[i] = (struct kernel_block_span){i * 8, values + i, 1};
    device.write = 0;
    assert(kernel_block_write_batch(&device, spans, 8) == KERNEL_BLOCK_STATUS_OK);
    for (size_t i = 0; i < 8; i++) assert(disk.bytes[i * 8] == (unsigned char)values[i]);
    for (size_t i = 0; i < 32; i++) spans[i] = (struct kernel_block_span){i * 2, values + i % 8, 1};
    assert(kernel_block_write_batch(&device, spans, 32) == KERNEL_BLOCK_STATUS_OK);
    for (size_t i = 0; i < 32; i++) assert(disk.bytes[i * 2] == (unsigned char)values[i % 8]);
    device.write = 0; device.write_batch = 0;
    assert(kernel_block_write_batch(&device, spans, 1) == KERNEL_BLOCK_STATUS_UNSUPPORTED);
}

static enum kernel_block_status read_bytes(void *context, uint64_t offset, void *buffer, size_t size)
{
    struct batch_disk *disk = context;
    disk->order[disk->reads++] = offset;
    if (disk->reads == disk->fail_at) return disk->result;
    memcpy(buffer, disk->bytes + offset, size); return KERNEL_BLOCK_STATUS_OK;
}
static enum kernel_block_status accept_read_ranges(void *context, struct block_read_span *spans,
    size_t count, const struct block_read_completion *completion)
{
    (void)completion;struct batch_disk *disk=context;disk->batches++;
    for(size_t i=0;i<count;i++){spans[i].status=KERNEL_BLOCK_STATUS_OK;spans[i].completed=spans[i].size;}
    return KERNEL_BLOCK_STATUS_OK;
}
static void test_read_batch(void)
{
    struct batch_disk disk = {0};
    for (unsigned i = 0; i < 64; i++) disk.bytes[i] = (unsigned char)(i + 1);
    struct kernel_block_device device = {.context = &disk, .read = read_bytes,
        .logical_block_size = 512, .capacity_bytes = 64};
    unsigned char output[24]; memset(output, 0xa5, sizeof(output));
    struct block_read_span spans[3] = {
        {.offset = 16, .buffer = output, .size = 8},
        {.offset = 0, .buffer = output + 8, .size = 8},
        {.offset = 16, .buffer = output + 16, .size = 8}};
    assert(kernel_block_read_batch(&device, 0, 0, NULL) == KERNEL_BLOCK_STATUS_OK);
    assert(kernel_block_read_batch(&device, 0, 1, NULL) == KERNEL_BLOCK_STATUS_INVALID);
    assert(kernel_block_read_batch(&device, spans, 33, NULL) == KERNEL_BLOCK_STATUS_INVALID);
    spans[2].offset = 60;
    assert(kernel_block_read_batch(&device, spans, 3, NULL) == KERNEL_BLOCK_STATUS_OUT_OF_RANGE && !disk.reads);
    spans[2].offset = 16; spans[2].buffer = output + 7;
    assert(kernel_block_read_batch(&device, spans, 3, NULL) == KERNEL_BLOCK_STATUS_INVALID && !disk.reads);
    spans[2].buffer = (void *)UINTPTR_MAX;
    assert(kernel_block_read_batch(&device, spans, 3, NULL) == KERNEL_BLOCK_STATUS_INVALID && !disk.reads);
    spans[2].buffer = &spans[0];
    assert(kernel_block_read_batch(&device, spans, 3, NULL) == KERNEL_BLOCK_STATUS_INVALID && !disk.reads);
    spans[2].buffer = output + 16;
    assert(kernel_block_read_batch(&device, spans, 3, NULL) == KERNEL_BLOCK_STATUS_OK && disk.reads == 3);
    for (unsigned i = 0; i < 3; i++)
        assert(spans[i].status == KERNEL_BLOCK_STATUS_OK && spans[i].completed == 8 &&
            !memcmp(spans[i].buffer, disk.bytes + spans[i].offset, 8));
    disk.reads = 0; disk.fail_at = 2; disk.result = KERNEL_BLOCK_STATUS_IO;
    memset(output, 0xa5, sizeof(output));
    assert(kernel_block_read_batch(&device, spans, 3, NULL) == KERNEL_BLOCK_STATUS_IO && disk.reads == 3);
    assert(spans[0].completed == 8 && spans[0].status == KERNEL_BLOCK_STATUS_OK &&
        spans[1].completed == 0 && spans[1].status == KERNEL_BLOCK_STATUS_IO &&
        spans[2].completed == 8 && spans[2].status == KERNEL_BLOCK_STATUS_OK && output[8] == 0xa5);
    spans[0] = (struct block_read_span){.offset = 64};
    disk.reads = 0;
    assert(kernel_block_read_batch(&device, spans, 1, NULL) == KERNEL_BLOCK_STATUS_OK && !disk.reads &&
        spans[0].status == KERNEL_BLOCK_STATUS_OK && !spans[0].completed);
    unsigned char scatter[40];
    const unsigned destinations[][4] = {{0,1,2,3},{3,2,1,0},{0,3,1,2},{3,0,2,1}};
    struct block_read_span scattered[5];
    disk.fail_at = 0;
    for (unsigned order = 0; order < 4; order++) {
        memset(scatter, 0xa5, sizeof(scatter)); disk.reads = 0;
        for (unsigned i = 0; i < 4; i++)
            scattered[i] = (struct block_read_span){.offset = i * 8,
                .buffer = scatter + destinations[order][i] * 8, .size = 8};
        scattered[4] = (struct block_read_span){.buffer = scatter};
        assert(kernel_block_read_batch(&device, scattered, 5, NULL) == KERNEL_BLOCK_STATUS_OK && disk.reads == 4);
        for (unsigned i = 0; i < 4; i++)
            assert(scattered[i].completed == 8 && !memcmp(scattered[i].buffer, disk.bytes + i * 8, 8));
        /* A target inside the envelope may occupy a gap or overlap an earlier
         * target. Neither ascending nor descending order may hide overlap. */
        for (unsigned i = 0; i < 4; i++) {
            scattered[4] = (struct block_read_span){.buffer = (char *)scattered[i].buffer + 7, .size = 2};
            disk.reads = 0;
            assert(kernel_block_read_batch(&device, scattered, 5, NULL) == KERNEL_BLOCK_STATUS_INVALID && !disk.reads);
        }
    }
    /* Preflight permits an inclusive end at UINTPTR_MAX; the backend only
     * observes these ranges, so no host address is dereferenced here. */
    device.read_batch=accept_read_ranges;disk.batches=0;
    scattered[0]=(struct block_read_span){.buffer=(void *)(UINTPTR_MAX-7),.size=8};
    scattered[1]=(struct block_read_span){.buffer=scatter,.size=8};
    assert(kernel_block_read_batch(&device,scattered,2,NULL)==KERNEL_BLOCK_STATUS_OK && disk.batches==1);
    scattered[2]=(struct block_read_span){.buffer=(void *)UINTPTR_MAX,.size=1};
    assert(kernel_block_read_batch(&device,scattered,3,NULL)==KERNEL_BLOCK_STATUS_INVALID && disk.batches==1);
    puts("block read batch: complete preflight, disjoint destinations and per-span fallback status passed");
}

static enum kernel_block_status completion;
static unsigned calls;

static enum kernel_block_status flush(void *context)
{
    assert(context == &calls);
    calls++;
    return completion;
}

static pthread_mutex_t flush_test_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t flush_test_changed = PTHREAD_COND_INITIALIZER;
static struct kernel_rwlock *observed_phase;
static bool returned, waited;
static uint64_t covered_epoch;

void block_model_lock_waiting(struct kernel_rwlock *lock)
{
    if (lock != observed_phase) return;
    pthread_mutex_lock(&flush_test_lock);
    waited = true;
    pthread_cond_signal(&flush_test_changed);
    pthread_mutex_unlock(&flush_test_lock);
}

static void *sync_covered_epoch(void *partition)
{
    assert(kernel_block_flush_through(partition, covered_epoch) == KERNEL_BLOCK_STATUS_OK);
    pthread_mutex_lock(&flush_test_lock);
    returned = true;
    pthread_cond_signal(&flush_test_changed);
    pthread_mutex_unlock(&flush_test_lock);
    return NULL;
}

static void test_covered_epoch(struct kernel_block_device *partition, uint64_t first)
{
    observed_phase = &partition->parent->phase_barrier;
    covered_epoch = first;
    struct kernel_lock_guard phase = {0};
    kernel_rwlock_write(observed_phase, &phase);
    pthread_t reader;
    assert(!pthread_create(&reader, NULL, sync_covered_epoch, partition));
    pthread_mutex_lock(&flush_test_lock);
    while (!waited && !returned) pthread_cond_wait(&flush_test_changed, &flush_test_lock);
    assert(returned && !waited);
    pthread_mutex_unlock(&flush_test_lock);
    kernel_lock_release(&phase);
    assert(!pthread_join(reader, NULL));
    observed_phase = NULL;
}

int main(void)
{
    struct kernel_block_device device = {0};
    assert(kernel_block_flush(0) == KERNEL_BLOCK_STATUS_INVALID);
    assert(kernel_block_flush(&device) == KERNEL_BLOCK_STATUS_INVALID);
    device.logical_block_size = 512;
    assert(kernel_block_flush(&device) == KERNEL_BLOCK_STATUS_UNSUPPORTED);
    device.cache_mode = KERNEL_BLOCK_CACHE_WRITETHROUGH;
    assert(kernel_block_flush(&device) == KERNEL_BLOCK_STATUS_OK);
    device.cache_mode = KERNEL_BLOCK_CACHE_WRITEBACK;
    assert(kernel_block_flush(&device) == KERNEL_BLOCK_STATUS_UNSUPPORTED);
    device.flush = flush;
    device.context = &calls;
    const enum kernel_block_status results[] = {
        KERNEL_BLOCK_STATUS_OK, KERNEL_BLOCK_STATUS_IO,
        KERNEL_BLOCK_STATUS_TIMEOUT, KERNEL_BLOCK_STATUS_UNSUPPORTED,
        KERNEL_BLOCK_STATUS_STATE,
    };
    for (unsigned i = 0; i < sizeof(results) / sizeof(results[0]); i++) {
        completion = results[i];
        assert(kernel_block_flush(&device) == completion);
        assert(calls == i + 1);
    }
    struct kernel_block_device partition = {.parent=&device,.logical_block_size=512};
    kernel_block_note_writeback(&partition);
    uint64_t first = kernel_block_writeback_epoch(&device);
    assert(first != 0 && first == kernel_block_writeback_epoch(&partition));
    unsigned before = calls;
    completion = KERNEL_BLOCK_STATUS_IO;
    assert(kernel_block_flush_through(&device, first) == completion);
    assert(kernel_block_flush_through(&partition, first) == completion);
    assert(calls == before + 2);
    completion = KERNEL_BLOCK_STATUS_OK;
    assert(kernel_block_flush_through(&partition, first) == completion);
    assert(kernel_block_flush_through(&device, first) == completion);
    assert(calls == before + 3);
    test_covered_epoch(&partition, first);
    assert(calls == before + 3);
    kernel_block_note_writeback(&device);
    uint64_t second = kernel_block_writeback_epoch(&partition);
    assert(second > first);
    assert(kernel_block_flush(&device) == completion);
    assert(kernel_block_flush_through(&partition, second) == completion);
    assert(calls == before + 4);
    puts("block flush capability and error tests passed");
    test_write_batch();
    test_read_batch();
    puts("block batch preflight, ordered fallback and callback error tests passed");
}
