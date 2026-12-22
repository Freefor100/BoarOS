#ifndef BOAROS_NET_LINK_CONTROL_H
#define BOAROS_NET_LINK_CONTROL_H

#include <stdbool.h>
#include <stdint.h>

struct kernel_net_namespace;
struct kernel_heap;

/* Name selects an existing link when index is zero. new_name applies at
 * creation and on rename, including after a namespace move. */
struct kernel_link_update {
    uint32_t index, requested_index, mtu, flags, change, lower_index, macvlan_mode;
    char name[16], new_name[16];
    uint8_t mac[6];
    bool has_mac;
    struct kernel_net_namespace *target;
};

struct kernel_ipv4_address_update {
    uint32_t index, address, broadcast;
    uint8_t prefix, scope, flags;
    bool has_broadcast;
    char label[16];
};

/* Addresses retain their network byte representation. */
struct kernel_ipv4_route_update {
    uint32_t destination, gateway, index, source, metric;
    uint8_t prefix, scope, protocol;
};

#define KERNEL_IPV4_ALIAS_MAX 128U
#define KERNEL_IPV4_ROUTE_MAX 128U

int kernel_macvlan_create(struct kernel_net_namespace *, const struct kernel_link_update *);
int kernel_veth_create(struct kernel_net_namespace *,
    const struct kernel_link_update *local, const struct kernel_link_update *peer);
int kernel_net_link_change(struct kernel_net_namespace *, const struct kernel_link_update *);
int kernel_net_link_delete(struct kernel_net_namespace *, const struct kernel_link_update *);
int kernel_net_ipv4_address_change(struct kernel_net_namespace *,
    const struct kernel_ipv4_address_update *, unsigned nl_flags, int add);
int kernel_net_ipv4_route_change(struct kernel_net_namespace *,
    const struct kernel_ipv4_route_update *, unsigned nl_flags, int add,struct kernel_heap *);

#endif
