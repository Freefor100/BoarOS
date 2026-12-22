#ifndef BOAROS_NET_NAMESPACE_INTERNAL_H
#define BOAROS_NET_NAMESPACE_INTERNAL_H
#include <stddef.h>
#include <kernel/net_namespace.h>
#include "link_control.h"
#include "lwip/netif.h"

struct kernel_lock_guard;
/* Protect the interface list and identity fields without entering the CPU0
 * protocol service. Before initialization there are no published interfaces. */
int kernel_socket_lock_interface_metadata(struct kernel_lock_guard *);

static inline uint64_t kernel_netns_tag(const struct kernel_net_namespace *ns)
{ return ns && ns!=kernel_netns_initial() ? kernel_netns_id(ns) : 0; }

struct netif *kernel_netns_interface(uint64_t tag, unsigned index);
const char *kernel_netns_interface_name(const struct netif *);
unsigned kernel_netns_interface_index(const struct netif *);
void kernel_netns_free_aliases(struct netif *);
unsigned kernel_netns_macvlan_mode(const struct netif *);
unsigned kernel_netns_interface_peer(const struct netif *);
unsigned kernel_netns_interface_ipv4_scope(const struct netif *);
unsigned kernel_netns_interface_ipv4_broadcast(const struct netif *);
#define KERNEL_IPV4_REDIRECT_MAX 32U
struct kernel_ipv4_redirect_snapshot { uint32_t destination, gateway, index; };
size_t kernel_netns_redirects_locked(const struct kernel_net_namespace *,
    struct kernel_ipv4_redirect_snapshot *);
size_t kernel_netns_routes_locked(const struct kernel_net_namespace *,
    struct kernel_ipv4_route_update *);
int kernel_veth_pending(void);
void kernel_veth_purge(void);
void kernel_socket_veth_ready(void);
unsigned kernel_veth_poll(unsigned);
void kernel_veth_assist(const struct netif *);
static inline int kernel_veth_is_interface(const struct netif *n)
{ return n->boaros_virtual!=NULL; }
void kernel_socket_set_netif_up(struct netif *,int);
void kernel_veth_carrier_changed(struct netif *);
int kernel_veth_raw_frame(struct netif *, const void *, uint16_t);
#endif
