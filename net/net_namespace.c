#include "net_namespace_internal.h"
#include <kernel/errno.h>
#include <kernel/credentials.h>
#include <kernel/heap.h>
#include <kernel/network.h>
#include <kernel/socket.h>
#include <kernel/task.h>
#include <kernel/task_state.h>
#include <string.h>
#include "boaros_lwip.h"
#include "lwip/def.h"
#include "lwip/etharp.h"
#include "lwip/ip.h"
#include "lwip/ip4_frag.h"
#include "lwip/nd6.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/sys.h"
#include "netif/ethernet.h"

#define VETH_INLINE_QUEUE 32U
#define VETH_BURST_QUEUE 256U
#define NETNS_INTERFACES 16U
#define IPV4_ROUTE_REPLACE 0x100U
#define IPV4_ROUTE_EXCLUSIVE 0x200U
#define IPV4_ROUTE_CREATE 0x400U
#define IPV4_ROUTE_CACHE_SIZE 8U
#define IPV4_REDIRECT_LIFETIME_MS 300000U
#define IPV4_REDIRECT_POLICY_DEFAULT ((1U << KERNEL_IPV4_REDIRECT_CONTROL_COUNT)-1U)

struct ipv4_redirect {
    struct netif *interface;
    ip4_addr_t destination, gateway;
    uint32_t expires;
};

struct ipv4_route_selection {
    struct netif *interface;
    const struct kernel_ipv4_route_update *route;
};

struct ipv4_route_cache_entry {
    struct ipv4_route_selection result;
    uint64_t generation;
    uint32_t destination;
};

struct kernel_net_namespace {
    struct kernel_namespace base;
    struct kernel_net_namespace *next;
    struct netif loop;
    struct kernel_ipv4_route_update inline_routes[16];
    struct kernel_ipv4_route_update *routes;
    struct kernel_heap *route_heap;
    struct ipv4_route_cache_entry route_cache[IPV4_ROUTE_CACHE_SIZE];
    unsigned route_count, alias_count;
    unsigned igmp_memberships, igmp_sources, igmp_version;
    int32_t tag_all, tag_default;
    uint8_t redirect_all, redirect_default;
};

struct veth_end {
    struct netif interface;
    struct kernel_heap *heap;
    struct veth_end *peer;
    struct veth_end *parent, *children, *sibling;
    uint8_t macvlan_mode;
    struct veth_end *ready_next, **ready_previous;
    struct pbuf *inline_frames[VETH_INLINE_QUEUE];
    struct pbuf **frames;
    uint16_t head, count, queue_mask;
    uint8_t mac[6];
    uint8_t address_scope;
    char name[16];
};

static struct kernel_net_namespace initial={
    .base={.references=1,.type=KERNEL_NS_NET,.id=KERNEL_NS_INITIAL_NET_ID},
    .routes=initial.inline_routes,
    .igmp_memberships=20,.igmp_sources=10,
    .redirect_all=IPV4_REDIRECT_POLICY_DEFAULT,.redirect_default=IPV4_REDIRECT_POLICY_DEFAULT
};
static struct kernel_net_namespace *net_namespaces;
static struct ipv4_redirect redirects[KERNEL_IPV4_REDIRECT_MAX];
static unsigned redirect_count;
static unsigned socket_buffer_max[2]={4U<<20,4U<<20};

unsigned kernel_socket_buffer_max(int sending)
{
    return __atomic_load_n(&socket_buffer_max[!!sending],__ATOMIC_RELAXED);
}

int kernel_set_socket_buffer_max(int sending,unsigned value)
{
    if (value<(sending?4608U:2304U) || value>INT32_MAX) return -KERNEL_EINVAL;
    __atomic_store_n(&socket_buffer_max[!!sending],value,__ATOMIC_RELAXED);
    return 0;
}
static struct veth_end *veth_ready;
static struct veth_end **veth_ready_tail=&veth_ready;

struct kernel_net_namespace *kernel_netns_initial(void) { return &initial; }
struct kernel_net_namespace *kernel_netns_get(struct kernel_net_namespace *ns)
{ return ns==&initial ? ns : (void *)kernel_namespace_get(kernel_netns_base(ns)); }
void kernel_netns_put(struct kernel_net_namespace *ns)
{ if (ns!=&initial)kernel_namespace_put(kernel_netns_base(ns)); }
uint64_t kernel_netns_id(const struct kernel_net_namespace *ns) { return ns->base.id; }

static struct kernel_net_namespace *find_netns(uint64_t tag)
{
    if(!tag)return &initial;
    for(struct kernel_net_namespace *ns=net_namespaces;ns;ns=ns->next)
        if(ns->base.id==tag)return ns;
    return NULL;
}
static struct veth_end *veth(const struct netif *interface)
{ return interface->boaros_virtual; }

const char *kernel_netns_interface_name(const struct netif *n)
{
    const struct veth_end *end=veth(n);
    if(end)return end->name;
    if(n->name[0]=='l' && n->name[1]=='o')return "lo";
    if(n->name[0]=='i' && n->name[1]=='z')return "eth1";
    return "eth0";
}
unsigned kernel_netns_interface_index(const struct netif *n)
{
    return n->boaros_netns && !n->hwaddr_len ? 1U : netif_get_index(n);
}
unsigned kernel_netns_macvlan_mode(const struct netif *n)
{ return veth(n) ? veth(n)->macvlan_mode : 0; }

unsigned kernel_netns_interface_peer(const struct netif *n)
{
    struct veth_end *end=veth(n);
    if(end && end->parent)return kernel_netns_interface_index(&end->parent->interface);
    return end && end->peer ? kernel_netns_interface_index(&end->peer->interface) : 0;
}
unsigned kernel_netns_interface_ipv4_scope(const struct netif *n)
{
    struct veth_end *end=veth(n);
    return end ? end->address_scope : !n->hwaddr_len ? 254U : 0U;
}
unsigned kernel_netns_interface_ipv4_broadcast(const struct netif *n)
{
    if(n->boaros_has_broadcast)return n->boaros_broadcast;
    return netif_ip4_addr(n)->addr | ~netif_ip4_netmask(n)->addr;
}
struct netif *kernel_netns_interface(uint64_t tag,unsigned index)
{
    if(!index || index>UINT8_MAX)return NULL;
    if(tag && index==1) {
        struct kernel_net_namespace *ns=find_netns(tag);
        return ns ? &ns->loop : NULL;
    }
    struct netif *n=netif_get_by_index(index);
    return n && n->boaros_netns==tag ? n : NULL;
}

static struct netif *find_interface(uint64_t tag,const char *name)
{
    for(struct netif *n=netif_list;n;n=n->next)
        if(n->boaros_netns==tag && !strcmp(name,kernel_netns_interface_name(n)))return n;
    return NULL;
}

/* The protocol mutex protects interface identities and their lifetime. */
static unsigned last_interface_key;
static unsigned interface_key(struct netif *n)
{
    if (!n->boaros_interface_key && last_interface_key+1 < KERNEL_NET_INTERFACE_KEY_LIMIT)
        n->boaros_interface_key=++last_interface_key;
    return n->boaros_interface_key;
}

unsigned kernel_netns_interface_find_key(const char *name,size_t length)
{
    if (length >= 16) return 0;
    char terminated[16];
    memcpy(terminated,name,length);
    terminated[length]=0;
    KERNEL_LOCK_SCOPE(guard);
    if (!kernel_socket_lock_interface_metadata(&guard)) return 0;
    struct netif *n=find_interface(kernel_netns_tag(kernel_netns_current()),terminated);
    return n ? interface_key(n) : 0;
}

unsigned kernel_netns_interface_next_key(unsigned after,char name[16])
{
    KERNEL_LOCK_SCOPE(guard);
    if (!kernel_socket_lock_interface_metadata(&guard)) return 0;
    uint64_t tag=kernel_netns_tag(kernel_netns_current());
    struct netif *next=NULL;
    unsigned key=0;
    for (struct netif *n=netif_list;n;n=n->next) {
        if (n->boaros_netns!=tag) continue;
        unsigned candidate=interface_key(n);
        if (candidate>after && (!next || candidate<key)) { next=n; key=candidate; }
    }
    if (next) {
        const char *entry=kernel_netns_interface_name(next);
        memcpy(name,entry,strlen(entry)+1);
    }
    return key;
}

static struct netif *interface_by_key(uint64_t tag,unsigned key)
{
    for (struct netif *n=netif_list;n;n=n->next)
        if (n->boaros_netns==tag && n->boaros_interface_key==key) return n;
    return NULL;
}

int kernel_netns_interface_metadata(unsigned key,unsigned *mtu,uint8_t mac[6])
{
    KERNEL_LOCK_SCOPE(guard);
    if (!kernel_socket_lock_interface_metadata(&guard)) return -KERNEL_ENOENT;
    struct netif *n=interface_by_key(kernel_netns_tag(kernel_netns_current()),key);
    if (n) {
        *mtu=n->mtu;
        memset(mac,0,6);
        if (n->hwaddr_len==6) memcpy(mac,n->hwaddr,6);
    }
    return n ? 0 : -KERNEL_ENOENT;
}

unsigned kernel_netns_igmp_limit(const struct kernel_net_namespace *ns,enum kernel_igmp_control control)
{
    if (!ns) ns=&initial;
    return control==KERNEL_IGMP_MEMBERSHIPS ? ns->igmp_memberships : ns->igmp_sources;
}

int kernel_netns_igmp_control(enum kernel_igmp_control control,unsigned key,int write,unsigned *value)
{
    if (write && !kernel_credentials_capable(kernel_credentials_current(),KERNEL_CAP_NET_ADMIN))
        return -KERNEL_EPERM;
    if (write && control==KERNEL_IGMP_VERSION && *value>2)
        return *value==3 ? -KERNEL_EOPNOTSUPP : -KERNEL_EINVAL;
    struct kernel_net_namespace *ns=kernel_netns_current();
    uint64_t tag=kernel_netns_tag(ns);
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    int result=0;
    if (key) {
        struct netif *n=interface_by_key(tag,key);
        if (!n) result=-KERNEL_ENOENT;
        else if (write) n->boaros_igmp_force=(uint8_t)*value;
        else *value=n->boaros_igmp_force;
    } else if (control==KERNEL_IGMP_VERSION) {
        if (write) {
            ns->igmp_version=*value;
            for (struct netif *n=netif_list;n;n=n->next)
                if(n->boaros_netns==tag)n->boaros_igmp_all=(uint8_t)*value;
        } else *value=ns->igmp_version;
    } else {
        unsigned *slot=control==KERNEL_IGMP_MEMBERSHIPS ? &ns->igmp_memberships : &ns->igmp_sources;
        if (write) *slot=*value;
        else *value=*slot;
    }
    kernel_socket_protocol_leave(&scope);
    return result;
}

static void redirect_remove(struct ipv4_redirect *entry)
{
    entry->interface->boaros_ipv4_redirects--;
    entry->interface=NULL;
    redirect_count--;
}

void boaros_ipv4_redirect_clear(struct netif *interface)
{
    if (!interface->boaros_ipv4_redirects) return;
    for (unsigned i=0;i<KERNEL_IPV4_REDIRECT_MAX;i++)
        if (redirects[i].interface==interface) redirect_remove(&redirects[i]);
    boaros_lwip_ipv4_path_changed();
}

static void redirect_clear_namespace(const struct kernel_net_namespace *ns)
{
    if (!redirect_count) return;
    uint64_t tag=kernel_netns_tag(ns);
    for (struct netif *n=netif_list;n;n=n->next)
        if (n->boaros_netns==tag) boaros_ipv4_redirect_clear(n);
}

void boaros_ipv4_redirect_expire(void)
{
    if (!redirect_count) return;
    uint32_t now=sys_now();
    unsigned previous=redirect_count;
    for (unsigned i=0;i<KERNEL_IPV4_REDIRECT_MAX;i++)
        if (redirects[i].interface && (int32_t)(now-redirects[i].expires)>=0)
            redirect_remove(&redirects[i]);
    if (previous!=redirect_count) boaros_lwip_ipv4_path_changed();
}

void boaros_ipv4_devconf_init(struct netif *interface)
{
    struct kernel_net_namespace *ns=find_netns(interface->boaros_netns);
    interface->boaros_ipv4_redirect_policy=ns ? ns->redirect_default : IPV4_REDIRECT_POLICY_DEFAULT;
    interface->boaros_ipv4_tag=ns ? ns->tag_default : 0;
    interface->boaros_ipv4_tag_set=0;
}

int kernel_netns_ipv4_tag_control(unsigned key,int write,int32_t *value)
{
    if (write && kernel_credentials_current()->euid!=0) return -KERNEL_EACCES;
    struct kernel_net_namespace *ns=kernel_netns_current();
    uint64_t tag=kernel_netns_tag(ns);
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    int error=0;
    if (key==KERNEL_IPV4_CONF_DEFAULT) {
        if (write) {
            ns->tag_default=*value;
            for (struct netif *n=netif_list;n;n=n->next)
                if (n->boaros_netns==tag && !n->boaros_ipv4_tag_set)
                    n->boaros_ipv4_tag=*value;
        } else *value=ns->tag_default;
    } else if (!key) {
        if (write) ns->tag_all=*value;
        else *value=ns->tag_all;
    } else {
        struct netif *n=interface_by_key(tag,key);
        if (!n) error=-KERNEL_ENOENT;
        else if (write) {
            n->boaros_ipv4_tag=*value;
            n->boaros_ipv4_tag_set=1;
        } else *value=n->boaros_ipv4_tag;
    }
    kernel_socket_protocol_leave(&scope);
    return error;
}

int kernel_netns_ipv4_redirect_control(enum kernel_ipv4_redirect_control control,
    unsigned key,int write,unsigned *value)
{
    if ((unsigned)control>=KERNEL_IPV4_REDIRECT_CONTROL_COUNT || (write && *value>1))
        return -KERNEL_EINVAL;
    if (write && !kernel_credentials_capable(kernel_credentials_current(),KERNEL_CAP_NET_ADMIN))
        return -KERNEL_EPERM;
    struct kernel_net_namespace *ns=kernel_netns_current();
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    struct netif *interface=NULL;
    uint8_t *policy=&ns->redirect_all;
    if (key==KERNEL_IPV4_CONF_DEFAULT) policy=&ns->redirect_default;
    else if (key) {
        interface=interface_by_key(kernel_netns_tag(ns),key);
        policy=interface ? &interface->boaros_ipv4_redirect_policy : NULL;
    }
    int result=0;
    if (!policy) result=-KERNEL_ENOENT;
    else {
        unsigned mask=1U<<control;
        if (!write) *value=!!(*policy&mask);
        else *policy=(uint8_t)((*policy&~mask)|(*value ? mask : 0));
    }
    kernel_socket_protocol_leave(&scope);
    return result;
}

static struct netif *select_interface(uint64_t tag,const struct kernel_link_update *a)
{ return a->index ? kernel_netns_interface(tag,a->index) : find_interface(tag,a->name); }

static unsigned interface_count(uint64_t tag,int global)
{
    unsigned count=0;
    for(struct netif *n=netif_list;n;n=n->next)
        if(global || n->boaros_netns==tag)count++;
    return count;
}

static void unqueue(struct veth_end *end)
{
    if(!end->ready_previous)return;
    *end->ready_previous=end->ready_next;
    if(end->ready_next)end->ready_next->ready_previous=end->ready_previous;
    else veth_ready_tail=end->ready_previous;
    end->ready_previous=NULL;
    end->ready_next=NULL;
}
static void queue_end(struct veth_end *end)
{
    if(end->ready_previous)return;
    end->ready_previous=veth_ready_tail;
    *veth_ready_tail=end;
    veth_ready_tail=&end->ready_next;
}
static void discard_ingress(struct veth_end *end)
{
    unqueue(end);
    while(end->count) {
        pbuf_free(end->frames[end->head]);
        end->head=(end->head+1)&end->queue_mask;
        end->count--;
    }
    if (end->frames!=end->inline_frames) {
        kernel_heap_release(end->heap,end->frames);
        end->frames=end->inline_frames;
        end->queue_mask=VETH_INLINE_QUEUE-1U;
    }
    end->head=0;
}
static void flush_loopback(struct netif *n)
{
    while(n->loop_first) {
        struct pbuf *first=n->loop_first,*last=first;
        while(last->tot_len!=last->len)last=last->next;
        n->loop_first=last->next;
        last->next=NULL;
        pbuf_free(first);
    }
    n->loop_last=NULL;
}
static void routes_publish(struct kernel_net_namespace *ns)
{
    redirect_clear_namespace(ns);
    uint64_t tag=kernel_netns_tag(ns);
    for(struct netif *n=netif_list;n;n=n->next)
        if(n->boaros_netns==tag)n->boaros_route_namespace=ns->route_count ? ns : NULL;
    boaros_lwip_ipv4_path_changed();
    if (!ns->route_count && ns->route_heap) {
        kernel_heap_release(ns->route_heap,ns->routes);
        ns->routes=ns->inline_routes;
        ns->route_heap=NULL;
    }
}
static void routes_remove_interface(struct netif *n)
{
    struct kernel_net_namespace *ns=find_netns(n->boaros_netns);
    unsigned index=kernel_netns_interface_index(n);
    if(!ns || !ns->route_count)return;
    unsigned original=ns->route_count;
    for(unsigned i=0;i<ns->route_count;) {
        if(ns->routes[i].index==index)ns->routes[i]=ns->routes[--ns->route_count];
        else i++;
    }
    if(original!=ns->route_count)routes_publish(ns);
}
void kernel_netns_free_aliases(struct netif *n)
{
    struct boaros_ip4_aliases *a=n->boaros_aliases;
    if (!a) return;
    find_netns(n->boaros_netns)->alias_count-=a->count;
    n->boaros_aliases=NULL;
    kernel_heap_release(a->heap,a);
}
static void detach_interface(struct netif *n)
{
    kernel_netns_free_aliases(n);
    n->boaros_has_broadcast=0;
    routes_remove_interface(n);
    flush_loopback(n);
    kernel_socket_packet_detach(n);
    ip4_reass_cleanup_netif(n);
    etharp_cleanup_netif(n);
    nd6_cleanup_netif(n);
    boaros_ipv4_pmtu_clear(n);
    netif_remove(n);
}
static void remove_pair(struct veth_end *end)
{
    if(end->parent) {
        struct veth_end **slot=&end->parent->children;
        while(*slot!=end)slot=&(*slot)->sibling;
        *slot=end->sibling;
        discard_ingress(end);
        detach_interface(&end->interface);
        kernel_heap_release(end->heap,end);
        return;
    }
    struct veth_end *peer=end->peer;
    while(end->children)remove_pair(end->children);
    while(peer->children)remove_pair(peer->children);
    end->peer=peer->peer=NULL;
    discard_ingress(end);discard_ingress(peer);
    detach_interface(&end->interface);detach_interface(&peer->interface);
    kernel_heap_release(peer->heap,peer);
    kernel_heap_release(end->heap,end);
}

void kernel_veth_purge(void)
{
    for(struct netif *n=netif_list;n;) {
        if(veth(n)) {
            remove_pair(veth(n));
            n=netif_list;
        } else { kernel_netns_free_aliases(n); n=n->next; }
    }
    initial.route_count=0;
    routes_publish(&initial);
}

static void destroy_namespace(struct kernel_namespace *base)
{
    struct kernel_net_namespace *ns=(void *)base;
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    for(;;) {
        struct netif *n;
        for(n=netif_list;n;n=n->next)
            if(n->boaros_netns==base->id && veth(n))break;
        if(!n)break;
        remove_pair(veth(n));
    }
    detach_interface(&ns->loop);
    struct kernel_net_namespace **link=&net_namespaces;
    while(*link!=ns)link=&(*link)->next;
    *link=ns->next;
    kernel_socket_protocol_leave(&scope);
    kernel_heap_release(base->heap,ns);
}

int kernel_netns_create(struct kernel_heap *heap,struct kernel_net_namespace **out)
{
    struct kernel_net_namespace *ns;
    if(kernel_heap_allocate_zeroed(heap,1,sizeof(*ns),(void **)&ns))return -KERNEL_ENOMEM;
    boaros_lwip_object_bind_heap(heap);
    kernel_socket_network_initialize();
    kernel_namespace_init(&ns->base,KERNEL_NS_NET,heap,destroy_namespace);
    ns->routes=ns->inline_routes;
    ns->loop.boaros_netns=ns->base.id;
    ns->igmp_memberships=20;
    ns->igmp_sources=10;
    ns->redirect_all=ns->redirect_default=IPV4_REDIRECT_POLICY_DEFAULT;
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    int added=interface_count(0,1)<UINT8_MAX && boaros_netif_add_loopback(&ns->loop);
    if(added) {
        ns->next=net_namespaces;
        net_namespaces=ns;
    }
    kernel_socket_protocol_leave(&scope);
    if(!added){kernel_heap_release(heap,ns);return -KERNEL_ENOSPC;}
    *out=ns;
    return 0;
}

static err_t veth_input(struct pbuf *packet,struct netif *n)
{
    if(pbuf_get_at(packet,12)==0x86 && pbuf_get_at(packet,13)==0xdd) {
        pbuf_free(packet);
        return ERR_OK;
    }
    return ethernet_input(packet,n);
}

/* Called under protocol ownership. Retain the larger ring until link
 * teardown so successive bursts can reuse it without allocating. */
static err_t reserve_wire_slot(struct netif *n,struct veth_end *peer)
{
    if(!netif_is_link_up(n) || !peer || !netif_is_up(&peer->interface))return ERR_IF;
    if (peer->count<=peer->queue_mask) return ERR_OK;
    if (peer->queue_mask==VETH_BURST_QUEUE-1U) return ERR_MEM;
    struct pbuf **frames;
    if (kernel_heap_allocate_nosleep(peer->heap,VETH_BURST_QUEUE*sizeof(*frames),(void **)&frames))
        return ERR_MEM;
    for (unsigned i=0;i<peer->count;i++)
        frames[i]=peer->frames[(peer->head+i)&peer->queue_mask];
    peer->frames=frames;
    peer->head=0;
    peer->queue_mask=VETH_BURST_QUEUE-1U;
    return ERR_OK;
}

static void enqueue_wire(struct veth_end *peer,struct pbuf *packet)
{
    int wake=!veth_ready;
    peer->frames[(peer->head+peer->count)&peer->queue_mask]=packet;
    peer->count++;
    queue_end(peer);
    if(wake)kernel_socket_veth_ready();
}
/* A unicast frame belongs to a single MAC. Group addresses need independent
 * packet headers because ethernet_input consumes each one. */
static struct veth_end *macvlan_forward(struct netif *n,struct veth_end *peer,
                                       const uint8_t *dst,struct pbuf *packet,int local)
{
    for(struct veth_end *c=peer->children;c;c=c->sibling) {
        if(local && (c==veth(n) || c->macvlan_mode!=4))continue;
        if(!(dst[0]&1)) {
            if(!memcmp(dst,c->mac,6))return c;
        } else if(netif_is_up(&c->interface) && reserve_wire_slot(n,c)==ERR_OK) {
            struct pbuf *clone=pbuf_clone(PBUF_RAW,PBUF_RAM,packet);
            if(clone)enqueue_wire(c,clone);
        }
    }
    return local ? NULL : peer;
}

static err_t veth_output(struct netif *n,struct pbuf *packet)
{
    struct veth_end *peer=veth(n)->peer;
    if(peer && (peer->children || veth(n)->macvlan_mode==4)) {
        uint8_t dst[6];
        if(pbuf_copy_partial(packet,dst,6,0)!=6)return ERR_ARG;
        struct veth_end *local=veth(n)->macvlan_mode==4 ?
            macvlan_forward(n,veth(n)->parent,dst,packet,1) : NULL;
        peer=local ? local : macvlan_forward(n,peer,dst,packet,0);
    }
    err_t error=reserve_wire_slot(n,peer);
    if(error)return error;
    struct pbuf *copy=pbuf_clone(PBUF_RAW,PBUF_RAM,packet);
    if(!copy)return ERR_MEM;
    enqueue_wire(peer,copy);
    kernel_socket_packet_ethernet(n,packet,NULL,packet->tot_len,1);
    return ERR_OK;
}
int kernel_veth_raw_frame(struct netif *n,const void *frame,uint16_t size)
{
    struct veth_end *peer=veth(n)->peer;
    err_t error=reserve_wire_slot(n,peer);
    if(error)return error==ERR_MEM ? -KERNEL_EAGAIN : -KERNEL_ENETDOWN;
    struct pbuf *p=pbuf_alloc(PBUF_RAW,size,PBUF_RAM);
    if(!p)return -KERNEL_ENOMEM;
    if(pbuf_take(p,frame,size)!=ERR_OK) {
        pbuf_free(p);
        return -KERNEL_ENETDOWN;
    }
    enqueue_wire(peer,p);
    return 0;
}
int kernel_veth_pending(void) { return veth_ready!=NULL; }
unsigned kernel_veth_poll(unsigned budget)
{
    unsigned count=0;
    while(veth_ready && count<budget) {
        struct veth_end *end=veth_ready;
        struct netif *n=&end->interface;
        struct pbuf *p=end->frames[end->head];
        end->head=(end->head+1)&end->queue_mask;
        unqueue(end);
        if(--end->count)queue_end(end);
        kernel_socket_packet_ethernet(n,p,NULL,p->tot_len,0);
        if(n->input(p,n)!=ERR_OK)pbuf_free(p);
        count++;
    }
    return count;
}
/* A single datagram can queue many fragments before the worker gets CPU
 * time. Assist only after output has unwound, never inside linkoutput. */
void kernel_veth_assist(const struct netif *n)
{
    const struct veth_end *peer=veth(n)->peer;
    if (peer && peer->count>=VETH_INLINE_QUEUE)
        kernel_veth_poll(VETH_INLINE_QUEUE);
}
static err_t veth_no_ipv6(struct netif *n,struct pbuf *p,const ip6_addr_t *destination)
{ (void)n;(void)p;(void)destination;return ERR_RTE; }

static err_t veth_init(struct netif *n)
{
    struct veth_end *end=n->state;
    n->boaros_virtual=end;
    n->name[0]='v';n->name[1]='e';
    n->mtu=1500;
    n->hwaddr_len=6;
    memcpy(n->hwaddr,end->mac,6);
    n->flags=NETIF_FLAG_ETHERNET|NETIF_FLAG_ETHARP|NETIF_FLAG_BROADCAST|NETIF_FLAG_IGMP;
    n->output=etharp_output;n->output_ip6=veth_no_ipv6;n->linkoutput=veth_output;
    n->ip6_autoconfig_enabled=0;
    return ERR_OK;
}
static int attach_veth(struct veth_end *end,uint64_t tag)
{
    struct netif *n=&end->interface;
    ip4_addr_t empty={0};
    n->boaros_netns=tag;
    struct kernel_net_namespace *ns=find_netns(tag);
    n->boaros_route_namespace=ns && ns->route_count ? ns : NULL;
    n->boaros_igmp_all=ns ? (uint8_t)ns->igmp_version : 0;
    n->boaros_interface_key=0;
    n->boaros_igmp_force=0;
    n->boaros_igmp_v1_timer=0;
    return netif_add(n,&empty,&empty,&empty,end,veth_init,veth_input)!=NULL;
}
void kernel_veth_carrier_changed(struct netif *interface)
{
    struct veth_end *end=veth(interface);
    if(!end || !end->peer)return;
    if(end->parent) {
        if(netif_is_link_up(&end->parent->interface) && netif_is_up(interface))
            netif_set_link_up(interface);
        else {
            discard_ingress(end);
            etharp_cleanup_netif(interface);
            ip4_reass_cleanup_netif(interface);
            netif_set_link_down(interface);
        }
        return;
    }
    struct netif *peer=&end->peer->interface;
    if(netif_is_up(interface) && netif_is_up(peer)) {
        netif_set_link_up(interface);netif_set_link_up(peer);
    } else {
        discard_ingress(end);discard_ingress(end->peer);
        etharp_cleanup_netif(interface);etharp_cleanup_netif(peer);
        ip4_reass_cleanup_netif(interface);ip4_reass_cleanup_netif(peer);
        netif_set_link_down(interface);netif_set_link_down(peer);
    }
    for(struct veth_end *c=end->children;c;c=c->sibling)kernel_veth_carrier_changed(&c->interface);
    for(struct veth_end *c=end->peer->children;c;c=c->sibling)kernel_veth_carrier_changed(&c->interface);
}
static int valid_attrs(const struct kernel_link_update *a)
{
    /* Whole-word ifi_change masks also include read-only flags. Only IFF_UP
     * currently changes interface state; reject requests to enable other flags. */
    if(a->requested_index || (a->flags&a->change&~1U))return -KERNEL_EOPNOTSUPP;
    if(a->mtu && (a->mtu<68 || a->mtu>UINT16_MAX-14))return -KERNEL_EINVAL;
    if(a->has_mac && ((a->mac[0]&1) ||
        !(a->mac[0]|a->mac[1]|a->mac[2]|a->mac[3]|a->mac[4]|a->mac[5])))return -KERNEL_EADDRNOTAVAIL;
    return 0;
}
static void generated_name(char name[16],unsigned ordinal)
{
    char digits[3];unsigned n=0;
    do {digits[n++]=(char)('0'+ordinal%10);ordinal/=10;}while(ordinal);
    memcpy(name,"veth",4);
    for(unsigned i=0;i<n;i++)name[4+i]=digits[n-1-i];
    name[4+n]=0;
}
static int choose_name(char out[16],uint64_t tag,const char *name,const char *reserved)
{
    if(name && *name) {
        if(find_interface(tag,name) || (reserved && !strcmp(name,reserved)))return -KERNEL_EEXIST;
        memcpy(out,name,strlen(name)+1);
    } else {
        for(unsigned i=0;i<=UINT8_MAX;i++) {
            generated_name(out,i);
            if(!find_interface(tag,out) && (!reserved || strcmp(out,reserved)))return 0;
        }
        return -KERNEL_ENOSPC;
    }
    return 0;
}
static int reserve_end(struct kernel_heap *heap,struct veth_end **out)
{
    if(kernel_heap_allocate_zeroed(heap,1,sizeof(**out),(void **)out))return -KERNEL_ENOMEM;
    (*out)->heap=heap;
    (*out)->frames=(*out)->inline_frames;
    (*out)->queue_mask=VETH_INLINE_QUEUE-1U;
    return 0;
}
static void update_end(struct veth_end *end,const struct kernel_link_update *a)
{
    struct netif *n=&end->interface;
    if(a->has_mac) {
        memcpy(end->mac,a->mac,6);
        memcpy(n->hwaddr,a->mac,6);
        etharp_cleanup_netif(n);
    }
    if(a->mtu)n->mtu=(uint16_t)a->mtu;
    if(a->change&1) {
        if(a->flags&1)netif_set_up(n);
        else netif_set_down(n);
        kernel_veth_carrier_changed(n);
    }
}

int kernel_macvlan_create(struct kernel_net_namespace *ns,const struct kernel_link_update *a)
{
    int error=valid_attrs(a);
    if(error)return error;
    if(!a->lower_index)return -KERNEL_EINVAL;
    if(a->target && a->target!=ns)return -KERNEL_EOPNOTSUPP;
    struct kernel_heap *heap=kernel_task_current()->files.heap;
    struct veth_end *end;
    error=reserve_end(heap,&end);
    if(error)return error;
    uint64_t tag=kernel_netns_tag(ns);
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    struct netif *lower=kernel_netns_interface(tag,a->lower_index);
    if(!lower)error=-KERNEL_ENODEV;
    else if(!veth(lower) || veth(lower)->parent)error=-KERNEL_EOPNOTSUPP;
    else if(a->mtu>lower->mtu)error=-KERNEL_EINVAL;
    else if(interface_count(tag,0)>=NETNS_INTERFACES)error=-KERNEL_ENOSPC;
    else error=choose_name(end->name,tag,a->new_name,NULL);
    if(!error && !attach_veth(end,tag))error=-KERNEL_ENOMEM;
    if(!error) {
        end->parent=veth(lower);
        end->peer=end->parent->peer;
        end->macvlan_mode=a->macvlan_mode;
        end->sibling=end->parent->children;
        end->parent->children=end;
        end->interface.mtu=lower->mtu;
        end->mac[0]=2;end->mac[1]=1;end->mac[5]=netif_get_index(&end->interface);
        memcpy(end->interface.hwaddr,end->mac,6);
        update_end(end,a);
    }
    kernel_socket_protocol_leave(&scope);
    if(error)kernel_heap_release(heap,end);
    return error;
}

int kernel_veth_create(struct kernel_net_namespace *ns,const struct kernel_link_update *a,
    const struct kernel_link_update *b)
{
    int error=valid_attrs(a);
    if(!error)error=valid_attrs(b);
    if(error)return error;
    struct kernel_heap *heap=kernel_task_current()->files.heap;
    struct veth_end *left,*right;
    error=reserve_end(heap,&left);
    if(error)return error;
    error=reserve_end(heap,&right);
    if(error){kernel_heap_release(heap,left);return error;}
    uint64_t ta=kernel_netns_tag(a->target?a->target:ns),tb=kernel_netns_tag(b->target?b->target:ns);
    struct kernel_socket_protocol_scope scope;
    kernel_socket_network_initialize();
    kernel_socket_protocol_enter(&scope);
    if(interface_count(0,1)>UINT8_MAX-2 ||
        interface_count(ta,0)>NETNS_INTERFACES-(ta==tb?2:1) ||
        (ta!=tb && interface_count(tb,0)==NETNS_INTERFACES))error=-KERNEL_ENOSPC;
    if(!error)error=choose_name(left->name,ta,a->new_name,
        ta==tb && b->new_name[0]?b->new_name:NULL);
    if(!error)error=choose_name(right->name,tb,b->new_name,ta==tb?left->name:NULL);
    if(!error && !attach_veth(left,ta))error=-KERNEL_ENOMEM;
    if(!error && !attach_veth(right,tb)) {
        detach_interface(&left->interface);
        error=-KERNEL_ENOMEM;
    }
    if(!error) {
        struct veth_end *ends[]={left,right};
        left->peer=right;right->peer=left;
        for(unsigned i=0;i<2;i++) {
            struct veth_end *end=ends[i];
            end->mac[0]=2;end->mac[5]=netif_get_index(&end->interface);
            memcpy(end->interface.hwaddr,end->mac,6);
        }
        update_end(left,a);update_end(right,b);
    }
    kernel_socket_protocol_leave(&scope);
    if(error){kernel_heap_release(heap,right);kernel_heap_release(heap,left);}
    return error;
}

int kernel_net_link_change(struct kernel_net_namespace *ns,const struct kernel_link_update *a)
{
    int error=valid_attrs(a);
    if(error)return error;
    uint64_t tag=kernel_netns_tag(ns),target=a->target?kernel_netns_tag(a->target):tag;
    struct kernel_socket_protocol_scope scope;
    kernel_socket_network_initialize();
    kernel_socket_protocol_enter(&scope);
    struct netif *n=select_interface(tag,a);
    if(!n)error=-KERNEL_ENODEV;
    else if(!veth(n)) {
        if(a->new_name[0] || target!=tag || a->has_mac ||
           (a->mtu && a->mtu!=n->mtu))error=-KERNEL_EOPNOTSUPP;
        else if(a->change&1)kernel_socket_set_netif_up(n,a->flags&1);
    } else {
        struct veth_end *end=veth(n);
        if(target!=tag && (end->parent || end->children))error=-KERNEL_EOPNOTSUPP;
        else if(end->parent && a->mtu>end->parent->interface.mtu)error=-KERNEL_EINVAL;
        else if(a->new_name[0] || target!=tag) {
            const char *name=a->new_name[0]?a->new_name:end->name;
            struct netif *conflict=find_interface(target,name);
            if(conflict && conflict!=n)error=-KERNEL_EEXIST;
            else if(target!=tag && interface_count(target,0)==NETNS_INTERFACES)error=-KERNEL_ENOSPC;
            else {
                if(target!=tag) {
                    uint16_t mtu=n->mtu;
                    discard_ingress(end);
                    detach_interface(n);
                    if(!attach_veth(end,target))__builtin_trap();
                    n->mtu=mtu;
                    end->address_scope=0;
                    kernel_veth_carrier_changed(n);
                }
                if(name!=end->name)memcpy(end->name,name,strlen(name)+1);
            }
        }
        if(!error)update_end(end,a);
    }
    kernel_socket_protocol_leave(&scope);
    return error;
}

int kernel_net_link_delete(struct kernel_net_namespace *ns,const struct kernel_link_update *a)
{
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    struct netif *n=select_interface(kernel_netns_tag(ns),a);
    int error=!n ? -KERNEL_ENODEV : !veth(n) ? -KERNEL_EOPNOTSUPP : 0;
    if(!error && a->macvlan_mode && !veth(n)->parent)error=-KERNEL_EINVAL;
    if(!error && a->lower_index && kernel_netns_interface_peer(n)!=a->lower_index)error=-KERNEL_EINVAL;
    if(!error)remove_pair(veth(n));
    kernel_socket_protocol_leave(&scope);
    return error;
}

static uint32_t network_mask(unsigned prefix)
{ return prefix ? lwip_htonl(UINT32_MAX<<(32-prefix)) : 0; }

static void index_alias(struct boaros_ip4_aliases *a,unsigned i)
{
    struct boaros_ip4_alias *e=&a->entries[i];
    unsigned bucket=boaros_ip4_bucket(ip_2_ip4(&e->ip)->addr);
    e->next=a->bucket[bucket];
    a->bucket[bucket]=i+1;
    bucket=boaros_ip4_bucket(e->broadcast);
    e->broadcast_next=a->broadcasts[bucket];
    a->broadcasts[bucket]=i+1;
}

static void reindex_aliases(struct boaros_ip4_aliases *a)
{
    memset(a->bucket,0,sizeof(a->bucket));
    memset(a->broadcasts,0,sizeof(a->broadcasts));
    for(unsigned i=0;i<a->count;i++)index_alias(a,i);
}

/* The interface owns the storage. Grow before publishing the new index;
 * readers borrow entries only under the socket protocol guard. */
static int add_alias(struct kernel_net_namespace *ns,struct netif *n,
                     const struct kernel_ipv4_address_update *u,uint32_t mask)
{
    if (ns->alias_count==KERNEL_IPV4_ALIAS_MAX) return -KERNEL_ENOSPC;
    struct boaros_ip4_aliases *a=n->boaros_aliases;
    if (!a || a->capacity==a->count) {
        struct kernel_heap *heap=kernel_task_current()->files.heap;
        unsigned capacity=a ? a->capacity*2 : 4;
        struct boaros_ip4_aliases *next;
        if (kernel_heap_allocate_nosleep(heap,sizeof(*a)+capacity*sizeof(*a->entries),(void **)&next))
            return -KERNEL_ENOMEM;
        if (a) {
            memcpy(next,a,sizeof(*a)+a->count*sizeof(*a->entries));
            kernel_heap_release(a->heap,a);
        } else memset(next,0,sizeof(*next));
        next->capacity=capacity;
        next->heap=heap;
        n->boaros_aliases=a=next;
    }
    struct boaros_ip4_alias *e=&a->entries[a->count];
    *e=(struct boaros_ip4_alias){.prefix=u->prefix,.scope=u->scope,.mask=mask,
        .broadcast=u->has_broadcast ? u->broadcast : u->address|~mask};
    ip_addr_set_ip4_u32(&e->ip,u->address);
    e->secondary=(mask==netif_ip4_netmask(n)->addr && !((u->address^netif_ip4_addr(n)->addr)&mask));
    for (unsigned i=0;i<a->count && !e->secondary;i++)
        if (a->entries[i].mask==mask && !((u->address^ip_2_ip4(&a->entries[i].ip)->addr)&mask))
            e->secondary=1;
    index_alias(a,a->count++);
    ns->alias_count++;
    return 0;
}

/* Remove the secondary addresses of a deleted subnet primary too. Keep
 * enumeration order; if the inline address disappears, move the first
 * surviving subnet primary into its slot. */
static void remove_address(struct kernel_net_namespace *ns,struct netif *n,
                           uint32_t address,uint32_t mask,int primary,int secondary)
{
    struct boaros_ip4_aliases *a=n->boaros_aliases;
    unsigned kept=0;
    ip4_addr_t replacement={0},netmask={0};
    if (primary) {
        n->boaros_has_broadcast=0;
        if (veth(n)) veth(n)->address_scope=0;
    }
    if (a) {
        for (unsigned i=0;i<a->count;i++) {
            struct boaros_ip4_alias e=a->entries[i];
            uint32_t ip=ip_2_ip4(&e.ip)->addr;
            if (ip==address || (!secondary && e.secondary && e.mask==mask && !((ip^address)&mask)))continue;
            if (primary && !replacement.addr) {
                replacement.addr=ip;netmask.addr=e.mask;
                n->boaros_has_broadcast=1;
                n->boaros_broadcast=e.broadcast;
                if (veth(n)) veth(n)->address_scope=e.scope;
                continue;
            }
            a->entries[kept++]=e;
        }
        if (!kept)kernel_netns_free_aliases(n);
        else {ns->alias_count-=a->count-kept;a->count=kept;reindex_aliases(a);}
    }
    if (primary)netif_set_addr(n,&replacement,&netmask,NULL);
}

int kernel_net_ipv4_address_change(struct kernel_net_namespace *ns,
    const struct kernel_ipv4_address_update *a,unsigned flags,int add)
{
    if(a->prefix>32 || !a->address || (lwip_ntohl(a->address)>>28)==14)return -KERNEL_EINVAL;
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    struct netif *n=kernel_netns_interface(kernel_netns_tag(ns),a->index);
    int error=0;
    if(!n)error=-KERNEL_ENODEV;
    else if(a->label[0] && strcmp(a->label,kernel_netns_interface_name(n)))error=-KERNEL_EOPNOTSUPP;
    else {
        uint32_t old=netif_ip4_addr(n)->addr,mask=network_mask(a->prefix);
        struct boaros_ip4_alias *e=boaros_ip4_alias_find(n,a->address);
        if(!add) {
            if ((old!=a->address && !e) || (e ? e->mask : netif_ip4_netmask(n)->addr)!=mask)
                error=-KERNEL_EADDRNOTAVAIL;
            else remove_address(ns,n,a->address,mask,!e,e && e->secondary);
        } else if ((e || old==a->address) &&
                   (!(flags&IPV4_ROUTE_REPLACE) || (flags&IPV4_ROUTE_EXCLUSIVE)))error=-KERNEL_EEXIST;
        else if (e) {
            if (e->mask!=mask)error=-KERNEL_EEXIST;
            else {
                e->broadcast=a->has_broadcast ? a->broadcast : a->address|~mask;
                e->scope=a->scope;
                reindex_aliases(n->boaros_aliases);
            }
        } else if (old && old!=a->address) error=add_alias(ns,n,a,mask);
        else {
            n->boaros_has_broadcast=a->has_broadcast;
            n->boaros_broadcast=a->broadcast;
            if (veth(n))veth(n)->address_scope=a->scope;
            ip4_addr_t ip={a->address},netmask={mask};
            netif_set_addr(n,&ip,&netmask,netif_ip4_gw(n));
        }
        if (!error) boaros_lwip_ipv4_path_changed();
    }
    kernel_socket_protocol_leave(&scope);
    return error;
}

static int usable_route(struct netif *n)
{
    return n && netif_is_up(n) && netif_is_link_up(n) && netif_ip4_addr(n)->addr;
}
static struct netif *route_interface(struct kernel_net_namespace *ns,unsigned index)
{
    uint64_t tag=kernel_netns_tag(ns);
    if(tag && index==1)return &ns->loop;
    struct netif *interface=netif_get_by_index((u8_t)index);
    return interface && interface->boaros_netns==tag ? interface : NULL;
}

static struct ipv4_route_selection route_select(struct kernel_net_namespace *ns,const ip4_addr_t *dest,int direct)
{
    uint64_t tag=kernel_netns_tag(ns);
    struct ipv4_route_selection chosen={0};
    unsigned longest=0;
    for(struct netif *n=netif_list;n;n=n->next) {
        if(n->boaros_netns!=tag || !usable_route(n))continue;
        if(n->hwaddr_len && ip4_addr_isloopback(dest))continue;
        if(boaros_ip4_owns(n,dest->addr))return (struct ipv4_route_selection){.interface=n};
        const struct boaros_ip4_alias *e=boaros_ip4_subnet(n,dest->addr);
        if(e && (!chosen.interface || e->prefix>longest)) {chosen.interface=n;longest=e->prefix;}
        uint32_t mask=netif_ip4_netmask(n)->addr;
        if(mask && ((dest->addr^netif_ip4_addr(n)->addr)&mask)==0) {
            unsigned prefix=n->boaros_ip4_prefix;
            if(!chosen.interface || prefix>longest) {chosen.interface=n;longest=prefix;}
        }
    }
    if(ip4_addr_isloopback(dest))return chosen;
    unsigned minimum=chosen.interface ? longest+1 : 0;
    for(unsigned i=0;i<ns->route_count;i++) {
        const struct kernel_ipv4_route_update *r=&ns->routes[i];
        if((direct && r->gateway) || r->prefix<minimum || (dest->addr&network_mask(r->prefix))!=r->destination ||
           (chosen.route && r->prefix==longest && r->metric>=chosen.route->metric))
            continue;
        struct netif *interface=route_interface(ns,r->index);
        if(!usable_route(interface))continue;
        chosen=(struct ipv4_route_selection){interface,r};
        minimum=longest=r->prefix;
    }
    if(!chosen.interface && !tag && !direct && usable_route(netif_default))chosen.interface=netif_default;
    return chosen;
}

/* IP selection and Ethernet next-hop lookup share one result. Interface
 * removal, link/address changes and route replacement invalidate it under
 * the existing protocol qualification before either pointer is used again. */
static struct ipv4_route_selection route_cached(struct kernel_net_namespace *ns,const ip4_addr_t *dest)
{
    uint32_t key=dest->addr;
    uint32_t hash=key^(key>>8)^(key>>16)^(key>>24);
    struct ipv4_route_cache_entry *entry=&ns->route_cache[hash&(IPV4_ROUTE_CACHE_SIZE-1)];
    uint64_t generation=boaros_lwip_ipv4_path_generation();
    if(entry->generation!=generation || entry->destination!=key) {
        entry->result=route_select(ns,dest,0);
        entry->destination=key;
        entry->generation=generation;
    }
    return entry->result;
}
struct netif *boaros_netns_ip4_route(uint64_t tag,const ip4_addr_t *dest)
{
    if(!tag && !initial.route_count && !initial.alias_count)return ip4_route(dest);
    struct kernel_net_namespace *ns=find_netns(tag);
    return ns ? route_cached(ns,dest).interface : NULL;
}
struct netif *boaros_netns_ip_route(uint64_t tag,const ip_addr_t *source,const ip_addr_t *dest)
{
    if(!IP_IS_V6(dest))return boaros_netns_ip4_route(tag,ip_2_ip4(dest));
    if(!tag)return ip6_route(ip_2_ip6(source),ip_2_ip6(dest));
    /* The virtual Ethernet control plane currently configures IPv4.
     * Keep the socket's IPv6 loopback local to its own namespace. */
    struct kernel_net_namespace *ns=find_netns(tag);
    return ns && netif_is_up(&ns->loop) && ip6_addr_isloopback(ip_2_ip6(dest)) ? &ns->loop : NULL;
}
struct netif *boaros_netns_ip4_onlink(uint64_t tag,const ip4_addr_t *destination)
{
    struct kernel_net_namespace *ns=find_netns(tag);
    return ns ? route_select(ns,destination,1).interface : NULL;
}

static const struct ipv4_redirect *redirect_find(const struct netif *interface,const ip4_addr_t *destination)
{
    if (!interface->boaros_ipv4_redirects) return NULL;
    uint32_t now=sys_now();
    for (unsigned i=0;i<KERNEL_IPV4_REDIRECT_MAX;i++) {
        const struct ipv4_redirect *entry=&redirects[i];
        if (entry->interface==interface && ip4_addr_eq(destination,&entry->destination) &&
            (int32_t)(entry->expires-now)>0) return entry;
    }
    return NULL;
}

int boaros_netns_next_hop(struct netif *n,const ip4_addr_t *dest,ip4_addr_t *next)
{
    const struct ipv4_redirect *entry=redirect_find(n,dest);
    if (entry) {
        *next=entry->gateway;
        return 1;
    }
    struct kernel_net_namespace *ns=n->boaros_route_namespace;
    if(!ns)return 0;
    struct ipv4_route_selection result=route_cached(ns,dest);
    if(result.interface!=n || !result.route)return 0;
    next->addr=result.route->gateway ? result.route->gateway : dest->addr;
    return 1;
}

static int redirect_unicast(struct netif *interface,const ip4_addr_t *address)
{
    return ip4_addr1(address)!=0 && !ip4_addr_isloopback(address) &&
        !ip4_addr_ismulticast(address) && !ip4_addr_isbroadcast(address,interface);
}

void boaros_ipv4_redirect_update(struct netif *interface,const ip4_addr_t *destination,
    const ip4_addr_t *sender,const ip4_addr_t *gateway)
{
    struct kernel_net_namespace *ns=find_netns(interface->boaros_netns);
    if (!ns || interface->output!=etharp_output || !usable_route(interface) ||
        !redirect_unicast(interface,destination) || !redirect_unicast(interface,gateway) ||
        !redirect_unicast(interface,sender) || ip4_addr_eq(gateway,sender)) return;
    unsigned policy=interface->boaros_ipv4_redirect_policy | ns->redirect_all;
    if (!(policy & (1U<<KERNEL_IPV4_ACCEPT_REDIRECTS))) return;

    struct ipv4_route_selection route=route_cached(ns,destination);
    if (route.interface!=interface) return;
    const struct ipv4_redirect *learned=redirect_find(interface,destination);
    ip4_addr_t previous;
    if (learned) previous=learned->gateway;
    else if (route.route) previous.addr=route.route->gateway;
    else if (ip4_addr_net_eq(destination,netif_ip4_addr(interface),netif_ip4_netmask(interface))) return;
    else previous=*netif_ip4_gw(interface);
    if (ip4_addr_isany(&previous) || !ip4_addr_eq(sender,&previous)) return;

    for (struct netif *n=netif_list;n;n=n->next)
        if (n->boaros_netns==interface->boaros_netns && boaros_ip4_owns(n,gateway->addr)) return;

    /* Shared-media hosts permit a unicast neighbor learned on this link.
     * On other links both routers must be on the receiving subnet. */
    if (!(policy & (1U<<KERNEL_IPV4_SHARED_MEDIA))) {
        const ip4_addr_t *local=netif_ip4_addr(interface), *mask=netif_ip4_netmask(interface);
        if (!ip4_addr_net_eq(gateway,local,mask) || !ip4_addr_net_eq(sender,local,mask)) return;
        if (policy & (1U<<KERNEL_IPV4_SECURE_REDIRECTS)) {
            int known=ip4_addr_eq(gateway,netif_ip4_gw(interface));
            unsigned index=kernel_netns_interface_index(interface);
            for (unsigned i=0;!known && i<ns->route_count;i++)
                known=ns->routes[i].index==index && ns->routes[i].gateway==gateway->addr;
            if (!known) return;
        }
    }

    struct eth_addr *hardware;
    const ip4_addr_t *neighbor;
    if (etharp_find_addr(interface,gateway,&hardware,&neighbor)<0) {
        (void)etharp_query(interface,gateway,NULL);
        return;
    }

    struct ipv4_redirect *slot=NULL;
    for (unsigned i=0;i<KERNEL_IPV4_REDIRECT_MAX;i++) {
        struct ipv4_redirect *entry=&redirects[i];
        if (entry->interface==interface && ip4_addr_eq(destination,&entry->destination)) {
            slot=entry;
            break;
        }
        if (!slot || (slot->interface && (!entry->interface ||
            (int32_t)(entry->expires-slot->expires)<0))) slot=entry;
    }
    if (!slot->interface) {
        redirect_count++;
        interface->boaros_ipv4_redirects++;
    } else if (slot->interface!=interface) {
        slot->interface->boaros_ipv4_redirects--;
        interface->boaros_ipv4_redirects++;
    }
    *slot=(struct ipv4_redirect){interface,*destination,*gateway,sys_now()+IPV4_REDIRECT_LIFETIME_MS};
    boaros_lwip_ipv4_path_changed();
}

size_t kernel_netns_redirects_locked(const struct kernel_net_namespace *ns,
    struct kernel_ipv4_redirect_snapshot *out)
{
    if (!redirect_count) return 0;
    uint32_t now=sys_now();
    uint64_t tag=kernel_netns_tag(ns);
    size_t count=0;
    for (unsigned i=0;i<KERNEL_IPV4_REDIRECT_MAX;i++) {
        const struct ipv4_redirect *entry=&redirects[i];
        if (!entry->interface || entry->interface->boaros_netns!=tag ||
            (int32_t)(entry->expires-now)<=0) continue;
        out[count++]=(struct kernel_ipv4_redirect_snapshot){entry->destination.addr,entry->gateway.addr,
            kernel_netns_interface_index(entry->interface)};
    }
    return count;
}

size_t kernel_netns_routes_locked(const struct kernel_net_namespace *ns,
    struct kernel_ipv4_route_update *out)
{
    memcpy(out,ns->routes,ns->route_count*sizeof(*out));
    return ns->route_count;
}

int kernel_net_ipv4_route_change(struct kernel_net_namespace *ns,
    const struct kernel_ipv4_route_update *a,unsigned flags,int add,struct kernel_heap *heap)
{
    if(a->prefix>32 || (a->destination & ~network_mask(a->prefix)))return -KERNEL_EINVAL;
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    uint64_t tag=kernel_netns_tag(ns);
    struct kernel_ipv4_route_update updated=*a;
    int error=0,found=-1;
    for(unsigned i=0;i<ns->route_count;i++) {
        struct kernel_ipv4_route_update *r=&ns->routes[i];
        if(r->destination==a->destination && r->prefix==a->prefix && r->metric==a->metric &&
           (add || ((!a->index || a->index==r->index) && (!a->gateway || a->gateway==r->gateway)))) {
            found=(int)i;
            break;
        }
    }
    if(!add) {
        if(found<0)error=-KERNEL_ESRCH;
        else ns->routes[found]=ns->routes[--ns->route_count];
    } else if(found>=0 && (!(flags&IPV4_ROUTE_REPLACE) || (flags&IPV4_ROUTE_EXCLUSIVE)))
        error=-KERNEL_EEXIST;
    else if(found<0 && (!(flags&IPV4_ROUTE_CREATE) || ns->route_count==KERNEL_IPV4_ROUTE_MAX))
        error=(flags&IPV4_ROUTE_CREATE)?-KERNEL_ENOSPC:-KERNEL_ENOENT;
    else {
        struct netif *n=kernel_netns_interface(tag,a->index);
        if(!n && a->gateway && !a->index) {
            ip4_addr_t hop={a->gateway};
            n=boaros_netns_ip4_route(tag,&hop);
        }
        if(!n)error=a->index ? -KERNEL_ENODEV : -KERNEL_ENETUNREACH;
        else if(a->source && !boaros_ip4_owns(n,a->source))
            error=-KERNEL_EADDRNOTAVAIL;
        else if(a->gateway &&
            ((a->gateway^netif_ip4_addr(n)->addr)&netif_ip4_netmask(n)->addr) && !boaros_ip4_subnet(n,a->gateway))
            error=-KERNEL_ENETUNREACH;
        else {
            updated.index=kernel_netns_interface_index(n);
            if (found<0 && ns->routes==ns->inline_routes &&
                ns->route_count==sizeof(ns->inline_routes)/sizeof(ns->inline_routes[0])) {
                struct kernel_ipv4_route_update *routes;
                if (kernel_heap_allocate_nosleep(heap,KERNEL_IPV4_ROUTE_MAX*sizeof(*routes),(void **)&routes)) {
                    kernel_socket_protocol_leave(&scope);
                    return -KERNEL_ENOMEM;
                }
                memcpy(routes,ns->inline_routes,sizeof(ns->inline_routes));
                ns->routes=routes;
                ns->route_heap=heap;
            }
            if(found<0)found=(int)ns->route_count++;
            ns->routes[found]=updated;
        }
    }
    if(!error)routes_publish(ns);
    kernel_socket_protocol_leave(&scope);
    return error;
}
