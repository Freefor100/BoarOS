/**
 * @file
 * This is the IPv4 packet segmentation and reassembly implementation.
 *
 */

/*
 * Copyright (c) 2001-2004 Swedish Institute of Computer Science.
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without modification,
 * are permitted provided that the following conditions are met:
 *
 * 1. Redistributions of source code must retain the above copyright notice,
 *    this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright notice,
 *    this list of conditions and the following disclaimer in the documentation
 *    and/or other materials provided with the distribution.
 * 3. The name of the author may not be used to endorse or promote products
 *    derived from this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR IMPLIED
 * WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT
 * SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT
 * OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING
 * IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY
 * OF SUCH DAMAGE.
 *
 * This file is part of the lwIP TCP/IP stack.
 *
 * Author: Jani Monoses <jani@iv.ro>
 *         Simon Goldschmidt
 * original reassembly code by Adam Dunkels <adam@sics.se>
 *
 */

#include "lwip/opt.h"

#if LWIP_IPV4

#include "lwip/ip4_frag.h"
#include "lwip/def.h"
#include "lwip/inet_chksum.h"
#include "lwip/netif.h"
#include "lwip/stats.h"
#include "lwip/icmp.h"

#include <string.h>

#if IP_REASSEMBLY
/**
 * The IP reassembly code currently has the following limitations:
 * - IP header options are not supported
 * - overlapping fragments destroy the whole datagram; fully covered ranges
 *   are ignored
 *
 * @todo: work with IP header options
 */

/** Set to 0 to prevent freeing the oldest datagram when the reassembly buffer is
 * full (IP_REASS_MAX_PBUFS pbufs are enqueued). The code gets a little smaller.
 * Datagrams will be freed by timeout only. Especially useful when MEMP_NUM_REASSDATA
 * is set to 1, so one datagram can be reassembled at a time, only. */
#ifndef IP_REASS_FREE_OLDEST
#define IP_REASS_FREE_OLDEST 1
#endif /* IP_REASS_FREE_OLDEST */

#define IP_REASS_FLAG_LASTFRAG 0x01

#ifndef IP_REASS_MAX_POOL_PBUFS
#define IP_REASS_MAX_POOL_PBUFS IP_REASS_MAX_PBUFS
#endif

/** This is a helper struct which holds the starting
 * offset and the ending offset of this fragment to
 * easily chain the fragments.
 * It has the same packing requirements as the IP header, since it replaces
 * the IP header in memory in incoming fragments (after copying it) to keep
 * track of the various fragments. (-> If the IP header doesn't need packing,
 * this struct doesn't need packing, too.)
 */
#ifdef PACK_STRUCT_USE_INCLUDES
#  include "arch/bpstruct.h"
#endif
PACK_STRUCT_BEGIN
struct ip_reass_helper {
  PACK_STRUCT_FIELD(struct pbuf *next_pbuf);
  PACK_STRUCT_FIELD(u16_t start);
  PACK_STRUCT_FIELD(u16_t end);
} PACK_STRUCT_STRUCT;
PACK_STRUCT_END
#ifdef PACK_STRUCT_USE_INCLUDES
#  include "arch/epstruct.h"
#endif

#define IP_REASS_KEY_MATCH(ipr, iphdrB, inp) \
  ((ipr)->netif == (inp) && \
   ip4_addr_eq(&(ipr)->iphdr.src, &(iphdrB)->src) && \
   ip4_addr_eq(&(ipr)->iphdr.dest, &(iphdrB)->dest) && \
   IPH_ID(&(ipr)->iphdr) == IPH_ID(iphdrB) && \
   IPH_PROTO(&(ipr)->iphdr) == IPH_PROTO(iphdrB))

/* global variables */
static struct ip_reassdata *reassdatagrams;
static u16_t ip_reass_pbufcount, ip_reass_pool_count;

/* function prototypes */
static void ip_reass_dequeue_datagram(struct ip_reassdata *ipr, struct ip_reassdata *prev);
static void ip_reass_free_complete_datagram(struct ip_reassdata *ipr, struct ip_reassdata *prev, int send_icmp);

/**
 * Reassembly timer base function
 * for both NO_SYS == 0 and 1 (!).
 *
 * Should be called every 1000 msec (defined by IP_TMR_INTERVAL).
 */
void
ip_reass_tmr(void)
{
  struct ip_reassdata *r, *prev = NULL;

  r = reassdatagrams;
  while (r != NULL) {
    /* Decrement the timer. Once it reaches 0,
     * clean up the incomplete fragment assembly */
    if (r->timer > 0) {
      r->timer--;
      LWIP_DEBUGF(IP_REASS_DEBUG, ("ip_reass_tmr: timer dec %"U16_F"\n", (u16_t)r->timer));
      prev = r;
      r = r->next;
    } else {
      /* reassembly timed out */
      struct ip_reassdata *tmp;
      LWIP_DEBUGF(IP_REASS_DEBUG, ("ip_reass_tmr: timer timed out\n"));
      tmp = r;
      /* get the next pointer before freeing */
      r = r->next;
      /* free the helper struct and all enqueued pbufs */
      ip_reass_free_complete_datagram(tmp, prev, 1);
    }
  }
}

void
ip4_reass_cleanup_netif(struct netif *inp)
{
  struct ip_reassdata *r = reassdatagrams, *prev = NULL;

  while (r != NULL) {
    struct ip_reassdata *next = r->next;
    if (r->netif == inp) {
      /* RX页仍由片段持有；在netif退场前逐一释放重组持有的引用。 */
      ip_reass_free_complete_datagram(r, prev, 0);
    } else {
      prev = r;
    }
    r = next;
  }
}

/**
 * Free a datagram (struct ip_reassdata) and all its pbufs.
 * Updates the total count of enqueued pbufs (ip_reass_pbufcount),
 * SNMP counters and optionally sends an ICMP time exceeded packet.
 *
 * @param ipr datagram to free
 * @param prev the previous datagram in the linked list
 * @param send_icmp whether to report age/resource eviction with ICMP
 */
static void
ip_reass_free_complete_datagram(struct ip_reassdata *ipr, struct ip_reassdata *prev, int send_icmp)
{
  struct pbuf *p;
  struct ip_reass_helper *iprh;

  LWIP_ASSERT("prev != ipr", prev != ipr);
  if (prev != NULL) {
    LWIP_ASSERT("prev->next == ipr", prev->next == ipr);
  }

  MIB2_STATS_INC(mib2.ipreasmfails);
#if LWIP_ICMP
  if (send_icmp && ipr->p != NULL) {
    iprh = (struct ip_reass_helper *)ipr->p->payload;
    if (iprh->start == 0) {
      /* The first fragment was received, send ICMP time exceeded. */
      /* First, de-queue the first pbuf from r->p. */
      p = ipr->p;
      ipr->p = iprh->next_pbuf;
      /* Then, copy the original header into it. */
      SMEMCPY(p->payload, &ipr->iphdr, IP_HLEN);
      icmp_time_exceeded(p, ICMP_TE_FRAG);
      pbuf_free(p);
    }
  }
#else
  LWIP_UNUSED_ARG(send_icmp);
#endif /* LWIP_ICMP */

  /* First, free all received pbufs.  The individual pbufs need to be released
     separately as they have not yet been chained */
  p = ipr->p;
  while (p != NULL) {
    struct pbuf *pcur;
    iprh = (struct ip_reass_helper *)p->payload;
    pcur = p;
    /* get the next pointer before freeing */
    p = iprh->next_pbuf;
    pbuf_free(pcur);
  }
  /* Then, unchain the struct ip_reassdata from the list and free it. */
  ip_reass_dequeue_datagram(ipr, prev);
}

#if IP_REASS_FREE_OLDEST
/* Evict an older incomplete datagram without touching the one being extended. */
static int
ip_reass_remove_oldest_datagram(struct ip_hdr *fraghdr, struct netif *inp, int need_pool)
{
  struct ip_reassdata *oldest = NULL, *oldest_prev = NULL, *prev = NULL;
  struct ip_reassdata *r;
  for (r = reassdatagrams; r != NULL; prev = r, r = r->next) {
    if ((!need_pool || r->pool_pbufs) && !IP_REASS_KEY_MATCH(r, fraghdr, inp) &&
        (oldest == NULL || r->timer <= oldest->timer)) {
      oldest = r;
      oldest_prev = prev;
    }
  }
  if (oldest == NULL) {
    return 0;
  }
  ip_reass_free_complete_datagram(oldest, oldest_prev, 1);
  return 1;
}
#endif /* IP_REASS_FREE_OLDEST */

/**
 * Enqueues a new fragment into the fragment queue
 * @param fraghdr points to the new fragments IP hdr
 * @return A pointer to the queue location into which the fragment was enqueued
 */
static struct ip_reassdata *
ip_reass_enqueue_new_datagram(struct ip_hdr *fraghdr, struct netif *inp)
{
  struct ip_reassdata *ipr;

  /* No matching previous fragment found, allocate a new reassdata struct */
  ipr = (struct ip_reassdata *)memp_malloc(MEMP_REASSDATA);
  if (ipr == NULL) {
#if IP_REASS_FREE_OLDEST
    if (ip_reass_remove_oldest_datagram(fraghdr, inp, 0)) {
      ipr = (struct ip_reassdata *)memp_malloc(MEMP_REASSDATA);
    }
    if (ipr == NULL)
#endif /* IP_REASS_FREE_OLDEST */
    {
      IPFRAG_STATS_INC(ip_frag.memerr);
      LWIP_DEBUGF(IP_REASS_DEBUG, ("Failed to alloc reassdata struct\n"));
      return NULL;
    }
  }
  memset(ipr, 0, sizeof(struct ip_reassdata));
  ipr->netif = inp;
  ipr->timer = IP_REASS_MAXAGE;

  /* enqueue the new structure to the front of the list */
  ipr->next = reassdatagrams;
  reassdatagrams = ipr;
  /* copy the ip header for later tests and input */
  /* @todo: no ip options supported? */
  SMEMCPY(&(ipr->iphdr), fraghdr, IP_HLEN);
  return ipr;
}

/**
 * Dequeues a datagram from the datagram queue. Doesn't deallocate the pbufs.
 * @param ipr points to the queue entry to dequeue
 */
static void
ip_reass_dequeue_datagram(struct ip_reassdata *ipr, struct ip_reassdata *prev)
{
  /* dequeue the reass struct  */
  if (reassdatagrams == ipr) {
    /* it was the first in the list */
    reassdatagrams = ipr->next;
  } else {
    /* it wasn't the first, so it must have a valid 'prev' */
    LWIP_ASSERT("sanity check linked list", prev != NULL);
    prev->next = ipr->next;
  }

  ip_reass_pbufcount -= ipr->pbufs;
  ip_reass_pool_count -= ipr->pool_pbufs;
  /* now we can free the ip_reassdata struct */
  memp_free(MEMP_REASSDATA, ipr);
}

/* Append in-order arrivals directly. For a late fragment the sorted list
 * still provides neighboring extents and detects duplicates and overlaps. */
static int
ip_reass_position(struct ip_reassdata *ipr, u16_t offset, u16_t end,
                  struct pbuf **previous, struct pbuf **next)
{
  u16_t covered = offset;
  int overlapping = 0;
  struct pbuf *q;

  if (offset >= ipr->datagram_len) {
    *previous = ipr->tail;
    return 1;
  }
  for (q = ipr->p; q != NULL;) {
    struct ip_reass_helper *queued = (struct ip_reass_helper *)q->payload;
    if (queued->end <= offset) {
      *previous = q;
    } else if (queued->start >= end) {
      *next = q;
      break;
    } else {
      overlapping = 1;
      if (queued->start <= covered) {
        covered = queued->end;
        if (covered >= end) {
          return 0;
        }
      }
    }
    q = queued->next_pbuf;
  }
  return overlapping ? -1 : 1;
}

/* Join the fragment chains in order. Each buffer's remaining length is
 * adjusted once using the final extent of the datagram. */
static struct pbuf *
ip_reass_join(struct ip_reassdata *ipr, struct netif *inp)
{
  struct pbuf *head = ipr->p, *fragment = head, *tail = NULL;
  LWIP_UNUSED_ARG(inp);
  while (fragment != NULL) {
    struct ip_reass_helper *range = (struct ip_reass_helper *)fragment->payload;
    struct pbuf *next = range->next_pbuf;
    u16_t remaining = (u16_t)(ipr->datagram_len - range->end);
    struct pbuf *part;

    if (tail != NULL) {
      pbuf_remove_header(fragment, IP_HLEN);
      tail->next = fragment;
    }
    for (part = fragment; part != NULL; part = part->next) {
      part->tot_len = (u16_t)(part->tot_len + remaining);
      tail = part;
    }
    fragment = next;
  }

  struct ip_hdr *header = (struct ip_hdr *)head->payload;
  SMEMCPY(header, &ipr->iphdr, IP_HLEN);
  IPH_LEN_SET(header, lwip_htons(head->tot_len));
  IPH_OFFSET_SET(header, 0);
  IPH_CHKSUM_SET(header, 0);
#if CHECKSUM_GEN_IP
  IF__NETIF_CHECKSUM_ENABLED(inp, NETIF_CHECKSUM_GEN_IP) {
    IPH_CHKSUM_SET(header, inet_chksum(header, IP_HLEN));
  }
#endif
  return head;
}

struct pbuf *
ip4_reass(struct pbuf *p, struct netif *inp)
{
  struct ip_hdr *fraghdr = (struct ip_hdr *)p->payload;
  struct ip_reassdata *ipr;
  struct pbuf *previous = NULL, *next = NULL, *part;
  u16_t count = 0, pool_count = 0;
  u16_t length = lwip_ntohs(IPH_LEN(fraghdr));
  u16_t offset = IPH_OFFSET_BYTES(fraghdr);
  int is_last = (IPH_OFFSET(fraghdr) & PP_NTOHS(IP_MF)) == 0;
  struct ip_reass_helper *fragment;

  IPFRAG_STATS_INC(ip_frag.recv);
  MIB2_STATS_INC(mib2.ipreasmreqds);
  if (IPH_HL_BYTES(fraghdr) != IP_HLEN || length <= IP_HLEN || length != p->tot_len) {
    goto drop;
  }
  length -= IP_HLEN;
  if ((u32_t)offset + length > UINT16_MAX - IP_HLEN || (!is_last && (length & 7))) {
    goto drop;
  }
  u16_t end = (u16_t)(offset + length);

  for (ipr = reassdatagrams; ipr != NULL; ipr = ipr->next) {
    if (IP_REASS_KEY_MATCH(ipr, fraghdr, inp)) {
      IPFRAG_STATS_INC(ip_frag.cachehit);
      break;
    }
  }

  if (ipr != NULL) {
    if (((ipr->flags & IP_REASS_FLAG_LASTFRAG) &&
         (end > ipr->datagram_len || (is_last && end != ipr->datagram_len))) ||
        (is_last && end < ipr->datagram_len)) {
      goto discard_datagram;
    }
    int position = ip_reass_position(ipr, offset, end, &previous, &next);
    if (position < 0) {
      goto discard_datagram;
    }
    if (position == 0) {
      /* An already covered final fragment still defines the final extent. */
      if (is_last) {
        ipr->datagram_len = end;
        ipr->flags |= IP_REASS_FLAG_LASTFRAG;
      }
      goto drop;
    }
  }

  for (part = p; part != NULL; part = part->next) {
    count++;
    pool_count += pbuf_match_allocsrc(part, PBUF_POOL);
  }
  /* Heap-backed fragments can grow without consuming the whole RX pool. */
  if (count + (ipr ? ipr->pbufs : 0) > IP_REASS_MAX_PBUFS ||
      pool_count + (ipr ? ipr->pool_pbufs : 0) > IP_REASS_MAX_POOL_PBUFS) {
    goto no_space;
  }
  while (ip_reass_pbufcount + count > IP_REASS_MAX_PBUFS ||
         ip_reass_pool_count + pool_count > IP_REASS_MAX_POOL_PBUFS) {
#if IP_REASS_FREE_OLDEST
    if (ip_reass_remove_oldest_datagram(fraghdr, inp,
        ip_reass_pool_count + pool_count > IP_REASS_MAX_POOL_PBUFS)) {
      continue;
    }
#endif
    goto no_space;
  }

  if (ipr == NULL) {
    ipr = ip_reass_enqueue_new_datagram(fraghdr, inp);
    if (ipr == NULL) {
      goto drop;
    }
  } else if (offset == 0) {
    SMEMCPY(&ipr->iphdr, fraghdr, IP_HLEN);
  }

  fragment = (struct ip_reass_helper *)p->payload;
  fragment->start = offset;
  fragment->end = end;
  fragment->next_pbuf = next;
  if (previous != NULL) {
    ((struct ip_reass_helper *)previous->payload)->next_pbuf = p;
  } else {
    ipr->p = p;
  }
  if (next == NULL) {
    ipr->tail = p;
  }
  ipr->pbufs += count;
  ipr->pool_pbufs += pool_count;
  ipr->received += length;
  ip_reass_pbufcount += count;
  ip_reass_pool_count += pool_count;
  if (end > ipr->datagram_len) {
    ipr->datagram_len = end;
  }
  if (is_last) {
    ipr->flags |= IP_REASS_FLAG_LASTFRAG;
  }

  /* Admitted ranges are disjoint and confined to the final extent. */
  if ((ipr->flags & IP_REASS_FLAG_LASTFRAG) && ipr->received == ipr->datagram_len) {
    struct ip_reassdata *prev = NULL, *entry;
    p = ip_reass_join(ipr, inp);
    for (entry = reassdatagrams; entry != ipr; entry = entry->next) {
      prev = entry;
    }
    ip_reass_dequeue_datagram(ipr, prev);
    MIB2_STATS_INC(mib2.ipreasmoks);
    return p;
  }
  return NULL;

discard_datagram:
  {
    struct ip_reassdata *prev = NULL, *entry;
    for (entry = reassdatagrams; entry != ipr; entry = entry->next) {
      prev = entry;
    }
    ip_reass_free_complete_datagram(ipr, prev, 0);
    goto drop;
  }

no_space:
  IPFRAG_STATS_INC(ip_frag.memerr);
drop:
  IPFRAG_STATS_INC(ip_frag.drop);
  pbuf_free(p);
  return NULL;
}
#endif /* IP_REASSEMBLY */

#if IP_FRAG
#if !LWIP_NETIF_TX_SINGLE_PBUF
/** Allocate a new struct pbuf_custom_ref */
static struct pbuf_custom_ref *
ip_frag_alloc_pbuf_custom_ref(void)
{
  return (struct pbuf_custom_ref *)memp_malloc(MEMP_FRAG_PBUF);
}

/** Free a struct pbuf_custom_ref */
static void
ip_frag_free_pbuf_custom_ref(struct pbuf_custom_ref *p)
{
  LWIP_ASSERT("p != NULL", p != NULL);
  memp_free(MEMP_FRAG_PBUF, p);
}

/** Free-callback function to free a 'struct pbuf_custom_ref', called by
 * pbuf_free. */
static void
ipfrag_free_pbuf_custom(struct pbuf *p)
{
  struct pbuf_custom_ref *pcr = (struct pbuf_custom_ref *)p;
  LWIP_ASSERT("pcr != NULL", pcr != NULL);
  LWIP_ASSERT("pcr == p", (void *)pcr == (void *)p);
  if (pcr->original != NULL) {
    pbuf_free(pcr->original);
  }
  ip_frag_free_pbuf_custom_ref(pcr);
}
#endif /* !LWIP_NETIF_TX_SINGLE_PBUF */

/**
 * Fragment an IP datagram if too large for the netif.
 *
 * Chop the datagram in MTU sized chunks and send them in order
 * by pointing PBUF_REFs into p.
 *
 * @param p ip packet to send
 * @param netif the netif on which to send
 * @param dest destination ip address to which to send
 *
 * @return ERR_OK if sent successfully, err_t otherwise
 */
err_t
ip4_frag(struct pbuf *p, struct netif *netif, const ip4_addr_t *dest)
{
  return boaros_ip4_frag(p, netif, dest, netif->mtu, 0);
}

err_t
boaros_ip4_frag(struct pbuf *p, struct netif *netif, const ip4_addr_t *dest, u16_t mtu, int loopback)
{
  struct pbuf *rambuf;
#if !LWIP_NETIF_TX_SINGLE_PBUF
  struct pbuf *newpbuf;
  u16_t newpbuflen = 0;
  u16_t left_to_copy;
#endif
  struct ip_hdr *original_iphdr;
  struct ip_hdr *iphdr;
  const u16_t nfb = (u16_t)((mtu - IP_HLEN) / 8);
  u16_t left, fragsize;
  u16_t ofo;
  int last;
  u16_t poff = IP_HLEN;
  u16_t tmp;
  int mf_set;

  original_iphdr = (struct ip_hdr *)p->payload;
  iphdr = original_iphdr;
  if (IPH_HL_BYTES(iphdr) != IP_HLEN) {
    /* ip4_frag() does not support IP options */
    return ERR_VAL;
  }
  LWIP_ERROR("ip4_frag(): pbuf too short", p->len >= IP_HLEN, return ERR_VAL);

  /* Save original offset */
  tmp = lwip_ntohs(IPH_OFFSET(iphdr));
  ofo = tmp & IP_OFFMASK;
  /* already fragmented? if so, the last fragment we create must have MF, too */
  mf_set = tmp & IP_MF;

  left = (u16_t)(p->tot_len - IP_HLEN);

  while (left) {
    /* Fill this fragment */
    last = left <= mtu - IP_HLEN;
    fragsize = last ? left : (u16_t)(nfb * 8);

#if LWIP_NETIF_TX_SINGLE_PBUF
    rambuf = pbuf_alloc(PBUF_IP, fragsize, PBUF_RAM);
    if (rambuf == NULL) {
      goto memerr;
    }
    LWIP_ASSERT("this needs a pbuf in one piece!",
                (rambuf->len == rambuf->tot_len) && (rambuf->next == NULL));
    poff += pbuf_copy_partial(p, rambuf->payload, fragsize, poff);
    /* make room for the IP header */
    if (pbuf_add_header(rambuf, IP_HLEN)) {
      pbuf_free(rambuf);
      goto memerr;
    }
    /* fill in the IP header */
    SMEMCPY(rambuf->payload, original_iphdr, IP_HLEN);
    iphdr = (struct ip_hdr *)rambuf->payload;
#else /* LWIP_NETIF_TX_SINGLE_PBUF */
    /* When not using a static buffer, create a chain of pbufs.
     * The first will be a PBUF_RAM holding the link and IP header.
     * The rest will be PBUF_REFs mirroring the pbuf chain to be fragged,
     * but limited to the size of an mtu.
     */
    rambuf = pbuf_alloc(PBUF_LINK, IP_HLEN, PBUF_RAM);
    if (rambuf == NULL) {
      goto memerr;
    }
    LWIP_ASSERT("this needs a pbuf in one piece!",
                (rambuf->len >= (IP_HLEN)));
    SMEMCPY(rambuf->payload, original_iphdr, IP_HLEN);
    iphdr = (struct ip_hdr *)rambuf->payload;

    left_to_copy = fragsize;
    while (left_to_copy) {
      struct pbuf_custom_ref *pcr;
      u16_t plen = (u16_t)(p->len - poff);
      LWIP_ASSERT("p->len >= poff", p->len >= poff);
      newpbuflen = LWIP_MIN(left_to_copy, plen);
      /* Is this pbuf already empty? */
      if (!newpbuflen) {
        poff = 0;
        p = p->next;
        continue;
      }
      pcr = ip_frag_alloc_pbuf_custom_ref();
      if (pcr == NULL) {
        pbuf_free(rambuf);
        goto memerr;
      }
      /* Mirror this pbuf, although we might not need all of it. */
      newpbuf = pbuf_alloced_custom(PBUF_RAW, newpbuflen, PBUF_REF, &pcr->pc,
                                    (u8_t *)p->payload + poff, newpbuflen);
      if (newpbuf == NULL) {
        ip_frag_free_pbuf_custom_ref(pcr);
        pbuf_free(rambuf);
        goto memerr;
      }
      pbuf_ref(p);
      pcr->original = p;
      pcr->pc.custom_free_function = ipfrag_free_pbuf_custom;

      /* Add it to end of rambuf's chain, but using pbuf_cat, not pbuf_chain
       * so that it is removed when pbuf_dechain is later called on rambuf.
       */
      pbuf_cat(rambuf, newpbuf);
      left_to_copy = (u16_t)(left_to_copy - newpbuflen);
      if (left_to_copy) {
        poff = 0;
        p = p->next;
      }
    }
    poff = (u16_t)(poff + newpbuflen);
#endif /* LWIP_NETIF_TX_SINGLE_PBUF */

    rambuf->flags |= p->flags & PBUF_FLAG_BOAROS_DONTROUTE;

    /* Correct header */
    /* Set new offset and MF flag */
    tmp = (IP_OFFMASK & (ofo));
    if (!last || mf_set) {
      /* the last fragment has MF set if the input frame had it */
      tmp = tmp | IP_MF;
    }
    IPH_OFFSET_SET(iphdr, lwip_htons(tmp));
    IPH_LEN_SET(iphdr, lwip_htons((u16_t)(fragsize + IP_HLEN)));
    IPH_CHKSUM_SET(iphdr, 0);
#if CHECKSUM_GEN_IP
    IF__NETIF_CHECKSUM_ENABLED(netif, NETIF_CHECKSUM_GEN_IP) {
      IPH_CHKSUM_SET(iphdr, inet_chksum(iphdr, IP_HLEN));
    }
#endif /* CHECKSUM_GEN_IP */

    /* No need for separate header pbuf - we allowed room for it in rambuf
     * when allocated.
     */
    err_t error;
#if ENABLE_LOOPBACK
    if (loopback) error = netif_loop_output(netif, rambuf);
    else
#else
    LWIP_UNUSED_ARG(loopback);
#endif
    error = netif->output(netif, rambuf, dest);
    IPFRAG_STATS_INC(ip_frag.xmit);

    /* Unfortunately we can't reuse rambuf - the hardware may still be
     * using the buffer. Instead we free it (and the ensuing chain) and
     * recreate it next time round the loop. If we're lucky the hardware
     * will have already sent the packet, the free will really free, and
     * there will be zero memory penalty.
     */

    pbuf_free(rambuf);
    if (error != ERR_OK) {
      MIB2_STATS_INC(mib2.ipfragfails);
      return error;
    }
    left = (u16_t)(left - fragsize);
    ofo = (u16_t)(ofo + nfb);
  }
  MIB2_STATS_INC(mib2.ipfragoks);
  return ERR_OK;
memerr:
  MIB2_STATS_INC(mib2.ipfragfails);
  return ERR_MEM;
}
#endif /* IP_FRAG */

#endif /* LWIP_IPV4 */
