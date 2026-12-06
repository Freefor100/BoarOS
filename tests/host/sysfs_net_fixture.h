#include <kernel/errno.h>
#include <kernel/net_namespace.h>

/* The metadata fixtures run without a network stack or registered interfaces. */
unsigned kernel_netns_interface_find_key(const char *name, size_t length)
{
    (void)name;
    (void)length;
    return 0;
}

unsigned kernel_netns_interface_next_key(unsigned after, char name[16])
{
    (void)after;
    (void)name;
    return 0;
}

int kernel_netns_interface_metadata(unsigned key, unsigned *mtu, uint8_t mac[6])
{
    (void)key;
    (void)mtu;
    (void)mac;
    return -KERNEL_ENOENT;
}
