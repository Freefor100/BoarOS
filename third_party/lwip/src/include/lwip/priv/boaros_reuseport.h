#ifndef BOAROS_LWIP_REUSEPORT_H
#define BOAROS_LWIP_REUSEPORT_H

#include "lwip/ip.h"

static inline int
boaros_reuseport_share(const struct ip_pcb *a, const struct ip_pcb *b)
{
  return ip_get_option(a, SOF_REUSEPORT) && ip_get_option(b, SOF_REUSEPORT) &&
         a->boaros_reuseport_uid == b->boaros_reuseport_uid;
}

static inline int
boaros_reuseport_tcp_bind(const struct ip_pcb *a, const struct ip_pcb *b, int timewait)
{
  return ip_get_option(a, SOF_REUSEPORT) && ip_get_option(b, SOF_REUSEPORT) &&
         (timewait || a->boaros_reuseport_uid == b->boaros_reuseport_uid);
}

static inline int
boaros_reuseport_same_key(const struct ip_pcb *a, const struct ip_pcb *b)
{
  return a->boaros_reuseport_uid == b->boaros_reuseport_uid &&
         a->boaros_netns == b->boaros_netns &&
         a->boaros_reuseport_v6 == b->boaros_reuseport_v6 &&
         a->netif_idx == b->netif_idx && ip_addr_eq(&a->local_ip, &b->local_ip);
}

/* TCP and UDP allocate their own IDs under the existing protocol owner.
 * Members retain the ID until unbind or close, even if the option changes. */
static inline void
boaros_reuseport_attach(struct ip_pcb *pcb, struct ip_pcb *peer)
{
  static uint64_t next_group_id;
  if (!peer) {
    pcb->boaros_reuseport_group_id = ++next_group_id;
  } else {
    if (!peer->boaros_reuseport_group_id) {
      peer->boaros_reuseport_group_id = ++next_group_id;
    }
    pcb->boaros_reuseport_group_id = peer->boaros_reuseport_group_id;
  }
}

static inline int
boaros_reuseport_group(const struct ip_pcb *a, const struct ip_pcb *b)
{
  return a->boaros_reuseport_group_id == b->boaros_reuseport_group_id &&
         boaros_reuseport_same_key(a, b);
}

/* Exact local addresses, explicit devices and native IPv4 sockets take
 * precedence over their respective wildcard or dual-stack matches. */
static inline unsigned
boaros_reuseport_specificity(const struct ip_pcb *pcb)
{
  return (!ip_addr_isany(&pcb->local_ip) ? 4U : 0U) +
         (pcb->netif_idx ? 2U : 0U) + !pcb->boaros_reuseport_v6;
}

static inline u32_t
boaros_reuseport_mix(u32_t value)
{
  value ^= value >> 16;
  value *= 0x7feb352dU;
  value ^= value >> 15;
  value *= 0x846ca68bU;
  return value ^ (value >> 16);
}

static inline u32_t
boaros_reuseport_hash_address(u32_t hash, const ip_addr_t *address)
{
#if LWIP_IPV6
  if (IP_IS_V6(address)) {
    for (unsigned i = 0; i < 4; i++) {
      hash = boaros_reuseport_mix(hash ^ ip_2_ip6(address)->addr[i]);
    }
    return hash;
  }
#endif
#if LWIP_IPV4
  return boaros_reuseport_mix(hash ^ ip4_addr_get_u32(ip_2_ip4(address)));
#else
  return hash;
#endif
}

static inline u32_t
boaros_reuseport_flow(const ip_addr_t *src, u16_t sport, const ip_addr_t *dst, u16_t dport)
{
  return boaros_reuseport_hash_address(
      boaros_reuseport_hash_address(((u32_t)sport << 16) | dport, src), dst);
}

/* Highest-random-weight selection is independent of list order. Removing a
 * member transfers only its flows and never requires touching other PCBs. */
static inline int
boaros_reuseport_prefer(u32_t flow, const void *candidate, const void *current)
{
  mem_ptr_t a = (mem_ptr_t)candidate, b = (mem_ptr_t)current;
  u32_t a_weight = boaros_reuseport_mix(flow ^ (u32_t)(a >> 3));
  u32_t b_weight = boaros_reuseport_mix(flow ^ (u32_t)(b >> 3));
  return a_weight > b_weight || (a_weight == b_weight && a > b);
}

#endif
