/* These lwIP fixtures have only the initial namespace and no static routes. */
#include "lwip/ip.h"

struct netif *boaros_netns_ip_route(uint64_t tag,const ip_addr_t *src,const ip_addr_t *dst)
{ if(tag)__builtin_trap();return ip_route(src,dst); }

struct netif *boaros_netns_ip4_route(uint64_t tag,const ip4_addr_t *dst)
{ if(tag)__builtin_trap();return ip4_route(dst); }

int boaros_netns_next_hop(struct netif *n,const ip4_addr_t *dst,ip4_addr_t *hop)
{ (void)n;(void)dst;(void)hop;return 0; }
