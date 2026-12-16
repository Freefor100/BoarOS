/* The host block model also compiles translation units that include
 * kernel/block.h before any architecture header. */
#include <arch/context.h>
#include_next <kernel/page.h>
