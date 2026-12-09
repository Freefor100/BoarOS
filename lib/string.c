#include <stddef.h>
#include <stdint.h>

typedef uintptr_t memory_word __attribute__((__may_alias__));

/* 普通 RAM 的前向逻辑在两个 ABI 入口内联，避免 memmove 再付一次调用和零长检查。
 * RV/LA 的 memcpy/memmove 分别小于 1/2 KiB，入口对齐使循环不跨代码页；
 * 填充位于入口之前，不参与复制。首尾不借读相邻对象。 */
static inline __attribute__((always_inline)) void *copy_forward(
    void *destination, const void *source, size_t size)
{
    unsigned char *output = destination;
    const unsigned char *input = source;
    if (size == 0U) return destination;
    const size_t width = sizeof(memory_word);
    while (size != 0U && ((uintptr_t)output & (width - 1U)) != 0U) {
        *output++ = *input++;
        size--;
    }
    if (size == 0U) return destination;
    if (((uintptr_t)input & (width - 1U)) == 0U) {
        memory_word *words_out = (memory_word *)(void *)output;
        const memory_word *words_in = (const memory_word *)(const void *)input;
#if defined(__aarch64__)
        if (size >= 4096U && !(((uintptr_t)words_in | (uintptr_t)words_out) & 15U)) {
            size_t groups = size / 64U;
            size %= 64U;
            /* Load the complete group first, including when forward
             * memmove places the destination below an overlapping source. */
            __asm__ volatile(
                "1: ldp x8, x9, [%[in]]\n"
                "ldp x10, x11, [%[in], #16]\n"
                "ldp x12, x13, [%[in], #32]\n"
                "ldp x14, x15, [%[in], #48]\n"
                "stp x8, x9, [%[out]]\n"
                "stp x10, x11, [%[out], #16]\n"
                "stp x12, x13, [%[out], #32]\n"
                "stp x14, x15, [%[out], #48]\n"
                "add %[in], %[in], #64\n"
                "add %[out], %[out], #64\n"
                "subs %[groups], %[groups], #1\n"
                "b.ne 1b"
                : [in] "+&r"(words_in), [out] "+&r"(words_out), [groups] "+&r"(groups)
                :
                : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "cc", "memory");
        }
#endif
#if defined(__loongarch__)
        /* Alternate source and destination only once per eight words. Two
         * of those groups share loop control on bulk copies. */
        if (size >= 4096U) {
            while (size >= 16U * width) {
#pragma GCC unroll 2
                for (unsigned i = 0; i < 16; i += 8) {
                    memory_word a=words_in[i], b=words_in[i+1];
                    memory_word c=words_in[i+2], d=words_in[i+3];
                    memory_word e=words_in[i+4], f=words_in[i+5];
                    memory_word g=words_in[i+6], h=words_in[i+7];
                    __asm__ volatile("" : "+r"(a), "+r"(b), "+r"(c), "+r"(d),
                        "+r"(e), "+r"(f), "+r"(g), "+r"(h) : : "memory");
                    words_out[i]=a; words_out[i+1]=b;
                    words_out[i+2]=c; words_out[i+3]=d;
                    words_out[i+4]=e; words_out[i+5]=f;
                    words_out[i+6]=g; words_out[i+7]=h;
                }
                words_out += 16;
                words_in += 16;
                size -= 16U * width;
            }
        }
#endif
        while (size >= 4U * width) {
            memory_word a=words_in[0], b=words_in[1];
            memory_word c=words_in[2], d=words_in[3];
            /* 先读完本批，再写目标，避免源/目标映射争用同一地址转换槽。
             * 前向重叠只覆盖已读输入；屏障防止编译器重新交错读写。 */
            __asm__ volatile("" : "+r"(a), "+r"(b), "+r"(c), "+r"(d) : : "memory");
            words_out[0]=a; words_out[1]=b;
            words_out[2]=c; words_out[3]=d;
            words_out += 4;
            words_in += 4;
            size -= 4U * width;
        }
        while (size >= width) {
            *words_out++ = *words_in++;
            size -= width;
        }
        output = (unsigned char *)words_out;
        input = (const unsigned char *)words_in;
    } else if (size >= 2U * width) {
        size_t shift = (uintptr_t)input & (width - 1U);
        size_t prefix = width - shift;
        memory_word low = 0;
        /* RV/LA均为小端。只读区间内的对齐源字，合成对齐目标字；
         * 首尾不用向对象外取字，memmove前向重叠也保留已预读的边界。 */
        for (size_t i=0;i<prefix;i++) low |= (memory_word)input[i] << (8U*i);
        const memory_word *words_in=(const void *)(input+prefix);
        memory_word *words_out=(void *)output;
        while (size >= width+prefix) {
            memory_word high=*words_in++;
            *words_out++=low | (high << (8U*prefix));
            low=high >> (8U*shift);
            input+=width; size-=width;
        }
        output=(void *)words_out;
    }
    while (size != 0U) {
        *output++ = *input++;
        size--;
    }
    return destination;
}

int memcmp(const void *left, const void *right, size_t size)
{
    const unsigned char *left_bytes = left;
    const unsigned char *right_bytes = right;
    const size_t width = sizeof(memory_word);
    /* Metadata comparisons usually cover equal aligned records or blocks.
     * Compare complete words in bounds; resolve a differing word bytewise so
     * ordering stays unsigned-byte ordering on either endianness. */
    while (size && ((uintptr_t)left_bytes & (width - 1U))) {
        if (*left_bytes != *right_bytes) return (int)*left_bytes - (int)*right_bytes;
        left_bytes++; right_bytes++; size--;
    }
    if (!((uintptr_t)right_bytes & (width - 1U))) {
        while (size >= width) {
            if (*(const memory_word *)(const void *)left_bytes !=
                *(const memory_word *)(const void *)right_bytes) break;
            left_bytes += width; right_bytes += width; size -= width;
        }
    }
    while (size--) {
        if (*left_bytes != *right_bytes) return (int)*left_bytes - (int)*right_bytes;
        left_bytes++; right_bytes++;
    }

    return 0;
}

#if !defined(__aarch64__)
#define MEMCPY_ALIGNMENT __attribute__((aligned(1024)))
#define MEMMOVE_ALIGNMENT __attribute__((aligned(2048)))
#else
#define MEMCPY_ALIGNMENT
#define MEMMOVE_ALIGNMENT
#endif

MEMCPY_ALIGNMENT void *memcpy(void *destination, const void *source, size_t size)
{
    return copy_forward(destination, source, size);
}

MEMMOVE_ALIGNMENT void *memmove(void *destination, const void *source, size_t size)
{
    unsigned char *output = destination;
    const unsigned char *input = source;

    if (size == 0U || output == input) return destination;
    if ((uintptr_t)output < (uintptr_t)input ||
        (uintptr_t)output - (uintptr_t)input >= size) {
        return copy_forward(output, input, size);
    } else {
        const size_t width = sizeof(memory_word);
        output += size;
        input += size;
        while (size != 0U && ((uintptr_t)output & (width - 1U)) != 0U) {
            *--output = *--input;
            size--;
        }
        if (size == 0U) return destination;
        if (((uintptr_t)input & (width - 1U)) == 0U) {
            memory_word *words_out = (memory_word *)(void *)output;
            const memory_word *words_in = (const memory_word *)(const void *)input;
            /* 高地址批次先读后写；短距离重叠也不会覆盖下一批源字。 */
            while (size >= 4U * width) {
                memory_word a=words_in[-1], b=words_in[-2];
                memory_word c=words_in[-3], d=words_in[-4];
                __asm__ volatile("" : "+r"(a), "+r"(b), "+r"(c), "+r"(d) : : "memory");
                words_out[-1]=a; words_out[-2]=b;
                words_out[-3]=c; words_out[-4]=d;
                words_out -= 4;
                words_in -= 4;
                size -= 4U * width;
            }
            while (size >= width) {
                *--words_out = *--words_in;
                size -= width;
            }
            output = (unsigned char *)words_out;
            input = (const unsigned char *)words_in;
        } else if (size >= 2U * width) {
            size_t suffix=(uintptr_t)input & (width-1U);
            memory_word high=0;
            for (size_t i=0;i<suffix;i++)
                high |= (memory_word)(input-suffix)[i] << (8U*(width-suffix+i));
            const memory_word *words_in=(const void *)(input-suffix);
            memory_word *words_out=(void *)output;
            while (size >= width+suffix) {
                memory_word low=*--words_in;
                *--words_out=high | (low >> (8U*suffix));
                high=low << (8U*(width-suffix));
                input-=width; size-=width;
            }
            output=(void *)words_out;
        }
        while (size != 0U) {
            *--output = *--input;
            size--;
        }
    }

    return destination;
}

void *memset(void *destination, int value, size_t size)
{
    unsigned char *bytes = destination;
    const size_t width = sizeof(memory_word);
    const unsigned char byte = (unsigned char)value;
    while (size != 0U && ((uintptr_t)bytes & (width - 1U)) != 0U) {
        *bytes++ = byte;
        size--;
    }
    if (size == 0U) return destination;
    memory_word pattern = (UINTPTR_MAX / UINT8_MAX) * byte;
    memory_word *words = (memory_word *)(void *)bytes;
#if defined(__loongarch__)
    if (size >= 1024U) {
        while (size >= 16U * width) {
#pragma GCC unroll 16
            for (unsigned i = 0; i < 16; i++) words[i] = pattern;
            words += 16;
            size -= 16U * width;
        }
    }
#endif
    while (size >= 4U * width) {
        words[0] = pattern;
        words[1] = pattern;
        words[2] = pattern;
        words[3] = pattern;
        words += 4;
        size -= 4U * width;
    }
    while (size >= width) {
        *words++ = pattern;
        size -= width;
    }
    bytes = (unsigned char *)words;
    while (size != 0U) {
        *bytes++ = byte;
        size--;
    }

    return destination;
}

int strcmp(const char *left, const char *right)
{
    while (*left != '\0' && *left == *right) {
        left++;
        right++;
    }

    return (int)(unsigned char)*left - (int)(unsigned char)*right;
}

char *strcpy(char *destination, const char *source)
{
    char *result = destination;

    do {
        *destination = *source;
        destination++;
    } while (*source++ != '\0');

    return result;
}

size_t strlen(const char *text)
{
    size_t length = 0U;

    while (text[length] != '\0') {
        length++;
    }

    return length;
}

int strncmp(const char *left, const char *right, size_t size)
{
    size_t index;

    for (index = 0U; index < size; index++) {
        unsigned char left_byte = (unsigned char)left[index];
        unsigned char right_byte = (unsigned char)right[index];

        if (left_byte != right_byte) {
            return (int)left_byte - (int)right_byte;
        }
        if (left_byte == '\0') {
            return 0;
        }
    }

    return 0;
}

char *strncpy(char *destination, const char *source, size_t size)
{
    char *result = destination;
    size_t index = 0U;

    while (index < size && source[index] != '\0') {
        destination[index] = source[index];
        index++;
    }
    while (index < size) {
        destination[index] = '\0';
        index++;
    }

    return result;
}
