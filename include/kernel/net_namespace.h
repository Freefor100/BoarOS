#ifndef BOAROS_KERNEL_NET_NAMESPACE_H
#define BOAROS_KERNEL_NET_NAMESPACE_H

#include <kernel/namespace.h>
#include <stddef.h>

struct kernel_heap;
struct kernel_net_namespace;
struct kernel_task;

/* The generic namespace is the first member of a network namespace. */
static inline struct kernel_namespace *kernel_netns_base(struct kernel_net_namespace *ns)
{ return (struct kernel_namespace *)ns; }

struct kernel_net_namespace *kernel_netns_initial(void);
struct kernel_net_namespace *kernel_netns_get(struct kernel_net_namespace *);
void kernel_netns_put(struct kernel_net_namespace *);
uint64_t kernel_netns_id(const struct kernel_net_namespace *);
int kernel_netns_create(struct kernel_heap *, struct kernel_net_namespace **);

/* Current is borrowed. Descriptor and process lookup transfer a reference. */
struct kernel_net_namespace *kernel_netns_current(void);
int kernel_netns_from_fd(struct kernel_task *, int fd, struct kernel_net_namespace **);
int kernel_netns_from_pid(int32_t pid, struct kernel_net_namespace **);

enum kernel_igmp_control {
    KERNEL_IGMP_MEMBERSHIPS,
    KERNEL_IGMP_SOURCE_LIMIT,
    KERNEL_IGMP_VERSION
};
#define KERNEL_NET_INTERFACE_KEY_LIMIT (UINT32_C(1) << 26)
unsigned kernel_netns_igmp_limit(const struct kernel_net_namespace *, enum kernel_igmp_control);
unsigned kernel_netns_interface_find_key(const char *, size_t);
unsigned kernel_netns_interface_next_key(unsigned key, char name[16]);
int kernel_netns_interface_metadata(unsigned key, unsigned *mtu, uint8_t mac[6]);
enum kernel_ipv4_redirect_control {
    KERNEL_IPV4_ACCEPT_REDIRECTS,
    KERNEL_IPV4_SECURE_REDIRECTS,
    KERNEL_IPV4_SHARED_MEDIA,
    KERNEL_IPV4_REDIRECT_CONTROL_COUNT,
};
#define KERNEL_IPV4_CONF_DEFAULT UINT32_MAX
int kernel_netns_ipv4_redirect_control(enum kernel_ipv4_redirect_control, unsigned key,
                                       int write, unsigned *value);
int kernel_netns_ipv4_tag_control(unsigned key, int write, int32_t *value);
int kernel_netns_igmp_control(enum kernel_igmp_control, unsigned key, int write, unsigned *value);
unsigned kernel_socket_buffer_max(int sending);
int kernel_set_socket_buffer_max(int sending,unsigned value);

#endif
