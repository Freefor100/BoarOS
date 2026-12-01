#ifndef BOAROS_KERNEL_NET_NAMESPACE_H
#define BOAROS_KERNEL_NET_NAMESPACE_H

#include <kernel/namespace.h>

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

#endif
