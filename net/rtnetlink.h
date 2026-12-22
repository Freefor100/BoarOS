/* Wire parsing and encoding. Namespace changes use the control interface;
 * query output owns a bounded snapshot with no borrowed protocol objects. */
#ifndef BOAROS_RTNETLINK_H
#define BOAROS_RTNETLINK_H

#include <kernel/credentials.h>
#include <kernel/net_namespace.h>
#include "link_control.h"
#include "net_namespace_internal.h"

enum {
    ROUTE_NEWLINK=16, ROUTE_DELLINK, ROUTE_GETLINK, ROUTE_SETLINK,
    ROUTE_NEWADDR, ROUTE_DELADDR, ROUTE_GETADDR,
    ROUTE_NEWROUTE=24, ROUTE_DELROUTE, ROUTE_GETROUTE,
    ROUTE_F_REQUEST=1, ROUTE_F_ACK=4, ROUTE_F_DUMP=0x300, ROUTE_F_CREATE=0x400,
    ROUTE_IFLA_ADDRESS=1, ROUTE_IFLA_IFNAME=3, ROUTE_IFLA_MTU=4,
    ROUTE_IFLA_LINK=5, ROUTE_IFLA_LINKINFO=18, ROUTE_IFLA_NET_NS_PID=19,
    ROUTE_IFLA_NET_NS_FD=28, ROUTE_IFLA_NEW_IFINDEX=49,
    ROUTE_INFO_KIND=1, ROUTE_INFO_DATA=2, ROUTE_VETH_INFO_PEER=1
};

struct route_header { uint32_t length; uint16_t type, flags; uint32_t sequence, port; };
struct route_output { unsigned char *data; size_t used, capacity; uint32_t port; };
#define ROUTE_SNAPSHOT_MAX 16U
struct route_alias {
    uint32_t index, address, mask, broadcast;
    uint8_t scope, secondary;
};
struct route_workspace {
    struct route_alias aliases[KERNEL_IPV4_ALIAS_MAX];
    size_t alias_count;
    struct kernel_socket_interface interfaces[ROUTE_SNAPSHOT_MAX];
    struct kernel_ipv4_route_update routes[KERNEL_IPV4_ROUTE_MAX];
    struct kernel_ipv4_redirect_snapshot redirects[KERNEL_IPV4_REDIRECT_MAX];
    size_t count, route_count, redirect_count;
};
static int route_snapshot(struct kernel_net_namespace *,struct route_workspace *,int include_ipv4_routes);
static size_t route_align(size_t n) { return (n+3U)&~(size_t)3U; }
static void *route_append(struct route_output *out,size_t n)
{
    size_t aligned=route_align(n);
    if(aligned>out->capacity-out->used)return NULL;
    void *p=out->data+out->used;__builtin_memset(p,0,aligned);out->used+=aligned;return p;
}
static struct route_header *route_message(struct route_output *out,uint16_t type,
    uint16_t flags,uint32_t sequence,const void *payload,size_t size)
{
    struct route_header *h=route_append(out,sizeof(*h)+size);if(!h)return NULL;
    *h=(struct route_header){sizeof(*h)+(uint32_t)size,type,flags,sequence,out->port};
    if(size)__builtin_memcpy(h+1,payload,size);
    return h;
}
static int route_attribute(struct route_output *out,struct route_header *h,
    uint16_t type,const void *data,size_t size)
{
    uint16_t *a=route_append(out,size+4);if(!a)return -KERNEL_ENOBUFS;
    a[0]=(uint16_t)(size+4);a[1]=type;__builtin_memcpy(a+2,data,size);
    h->length=(uint32_t)(out->used-((unsigned char *)h-out->data));return 0;
}
static int route_error(struct route_output *out,const struct route_header *request,
    const void *data,size_t size,int error)
{
    size_t echo=error?size:0;
    struct route_header *h=route_message(out,2,0,request->sequence,NULL,0);
    if(!h)return -KERNEL_ENOBUFS;
    unsigned char *p=route_append(out,4+sizeof(*request)+echo);if(!p)return -KERNEL_ENOBUFS;
    __builtin_memcpy(p,&error,4);__builtin_memcpy(p+4,request,sizeof(*request));
    if(echo)__builtin_memcpy(p+4+sizeof(*request),data,echo);
    h->length=(uint32_t)(sizeof(*h)+4+sizeof(*request)+echo);return 0;
}

struct route_attributes { const unsigned char *next; size_t remaining; };
struct route_attr { const unsigned char *data; size_t size; uint16_t type; };
static int route_next_attr(struct route_attributes *attrs,struct route_attr *a)
{
    if(!attrs->remaining)return 0;
    uint16_t length,type;
    if(attrs->remaining<4)return -KERNEL_EINVAL;
    __builtin_memcpy(&length,attrs->next,2);
    __builtin_memcpy(&type,attrs->next+2,2);
    if(length<4 || length>attrs->remaining)return -KERNEL_EINVAL;
    size_t step=route_align(length);
    if(step>attrs->remaining) {
        if(length!=attrs->remaining)return -KERNEL_EINVAL;
        step=length;
    }
    *a=(struct route_attr){attrs->next+4,length-4,type&0x3fffU};
    attrs->remaining-=step;attrs->next+=step;
    return 1;
}

static int route_u32(const struct route_attr *a,uint32_t *value)
{
    if(a->size!=4)return -KERNEL_EINVAL;
    __builtin_memcpy(value,a->data,4);
    return 0;
}

static int route_ifname(const struct route_attr *a,char name[16])
{
    if(a->size<2 || a->size>16 || a->data[a->size-1] ||
       __builtin_strlen((const char *)a->data)!=a->size-1)return -KERNEL_EINVAL;
    __builtin_memcpy(name,a->data,a->size);
    return 0;
}

struct route_link_input {
    struct kernel_link_update update;
    struct route_attr info;
    uint32_t selector;
    uint16_t selector_type;
};

static int route_parse_link(const unsigned char *payload,size_t size,struct route_link_input *link)
{
    if(size<16)return -KERNEL_EINVAL;
    if(payload[0]!=0 && payload[0]!=2 && payload[0]!=10 && payload[0]!=17)return -KERNEL_EAFNOSUPPORT;
    struct kernel_link_update *u=&link->update;
    __builtin_memcpy(&u->index,payload+4,4);
    __builtin_memcpy(&u->flags,payload+8,4);
    __builtin_memcpy(&u->change,payload+12,4);
    if(u->index>INT32_MAX)return -KERNEL_EINVAL;
    /* Historical callers use a zero change mask with a nonzero flags word. */
    if(!u->change && u->flags)u->change=UINT32_MAX;
    struct route_attributes attrs={payload+16,size-16};
    struct route_attr a;
    int status;
    while((status=route_next_attr(&attrs,&a))>0) {
        switch(a.type) {
        case ROUTE_IFLA_IFNAME:
            if(route_ifname(&a,u->name))return -KERNEL_EINVAL;
            break;
        case ROUTE_IFLA_MTU:
            if(route_u32(&a,&u->mtu) || !u->mtu)return -KERNEL_EINVAL;
            break;
        case ROUTE_IFLA_ADDRESS:
            if(a.size!=sizeof(u->mac))return -KERNEL_EINVAL;
            __builtin_memcpy(u->mac,a.data,sizeof(u->mac));u->has_mac=true;
            break;
        case ROUTE_IFLA_LINK:
            if(route_u32(&a,&u->lower_index) || !u->lower_index)return -KERNEL_EINVAL;
            break;
        case ROUTE_IFLA_LINKINFO:
            link->info=a;
            break;
        case ROUTE_IFLA_NET_NS_FD:case ROUTE_IFLA_NET_NS_PID:
            if(link->selector_type && link->selector_type!=a.type)return -KERNEL_EINVAL;
            if(route_u32(&a,&link->selector))return -KERNEL_EINVAL;
            link->selector_type=a.type;
            break;
        case ROUTE_IFLA_NEW_IFINDEX:
            if(route_u32(&a,&u->requested_index) || !u->requested_index || u->requested_index>INT32_MAX)
                return -KERNEL_EINVAL;
            break;
        default:return -KERNEL_EOPNOTSUPP;
        }
    }
    return status;
}

static int route_parse_kind(const struct route_attr *info,struct route_link_input *peer,struct kernel_link_update *link)
{
    if(!info->data)return -KERNEL_EOPNOTSUPP;
    struct route_attributes attrs={info->data,info->size};
    struct route_attr a,data={0};
    int status,kind=0;
    while((status=route_next_attr(&attrs,&a))>0) {
        if(a.type==ROUTE_INFO_KIND) {
            /* Older iproute2 sends the kind without its terminating NUL. */
            if((a.size==7 || (a.size==8 && !a.data[7])) && !__builtin_memcmp(a.data,"macvlan",7)) {
                kind=2;
                continue;
            }
            if((a.size!=4 && a.size!=5) || __builtin_memcmp(a.data,"veth",4) ||
               (a.size==5 && a.data[4]))
                return -KERNEL_EOPNOTSUPP;
            kind=1;
        } else if(a.type==ROUTE_INFO_DATA)data=a;
        else return -KERNEL_EOPNOTSUPP;
    }
    if(status)return status;
    if(!kind)return -KERNEL_EINVAL;
    if(kind==2) {
        link->macvlan_mode=2; /* VEPA is the default. */
        attrs=(struct route_attributes){data.data,data.size};
        while((status=route_next_attr(&attrs,&a))>0) {
            if(a.type!=1)return -KERNEL_EOPNOTSUPP;
            if(route_u32(&a,&link->macvlan_mode))return -KERNEL_EINVAL;
            if(link->macvlan_mode!=2 && link->macvlan_mode!=4)return -KERNEL_EOPNOTSUPP;
        }
        return status;
    }
    if(link->lower_index)return -KERNEL_EOPNOTSUPP;
    if(!data.data)return 0;
    attrs=(struct route_attributes){data.data,data.size};
    while((status=route_next_attr(&attrs,&a))>0) {
        if(a.type!=ROUTE_VETH_INFO_PEER)return -KERNEL_EOPNOTSUPP;
        int error=route_parse_link(a.data,a.size,peer);
        if(error)return error;
        if(peer->info.data || peer->update.requested_index || peer->update.lower_index)return -KERNEL_EOPNOTSUPP;
        peer->update.requested_index=peer->update.index;
        peer->update.index=0;
    }
    return status;
}

static int route_link_target(struct route_link_input *link,struct kernel_task *caller)
{
    if(link->selector_type==ROUTE_IFLA_NET_NS_FD)
        return kernel_netns_from_fd(caller,(int32_t)link->selector,&link->update.target);
    if(link->selector_type==ROUTE_IFLA_NET_NS_PID)
        return kernel_netns_from_pid((int32_t)link->selector,&link->update.target);
    return 0;
}

static void route_link_new_name(struct kernel_link_update *u)
{
    __builtin_memcpy(u->new_name,u->name,sizeof(u->name));
    u->name[0]=0;
}

static int route_link_control(struct kernel_net_namespace *ns,struct kernel_task *caller,
    const struct route_header *h,const unsigned char *payload,size_t size)
{
    struct route_link_input link={0},peer={0};
    int error=route_parse_link(payload,size,&link);
    if(error)return error;
    struct kernel_link_update *u=&link.update;
    if(h->type==ROUTE_DELLINK) {
        if(!u->index && !u->name[0])return -KERNEL_EINVAL;
        if(link.info.data && (route_parse_kind(&link.info,&peer,u) || !u->macvlan_mode))
            return -KERNEL_EOPNOTSUPP;
        if(u->mtu || u->has_mac || link.selector_type || u->requested_index)
            return -KERNEL_EOPNOTSUPP;
        return kernel_net_link_delete(ns,u);
    }
    int create=h->type==ROUTE_NEWLINK && (h->flags&ROUTE_F_CREATE);
    if(create) {
        if(u->requested_index && u->index && u->requested_index!=u->index)return -KERNEL_EINVAL;
        if(!u->requested_index)u->requested_index=u->index;
        u->index=0;
        error=route_parse_kind(&link.info,&peer,u);
        if(error)return error;
        route_link_new_name(u);
        route_link_new_name(&peer.update);
    } else {
        if(!u->index && !u->name[0])
            return h->type==ROUTE_NEWLINK ? -KERNEL_ENODEV : -KERNEL_EINVAL;
        if(link.info.data || u->lower_index || (u->requested_index && !link.selector_type))return -KERNEL_EOPNOTSUPP;
        if(u->index && u->name[0])route_link_new_name(u);
    }
    error=route_link_target(&link,caller);
    if(!error && create)error=route_link_target(&peer,caller);
    if(!error && create && u->macvlan_mode)error=kernel_macvlan_create(ns,u);
    else if(!error)error=create?kernel_veth_create(ns,u,&peer.update):kernel_net_link_change(ns,u);
    if(peer.update.target)kernel_netns_put(peer.update.target);
    if(u->target)kernel_netns_put(u->target);
    return error;
}

static int route_address_control(struct kernel_net_namespace *ns,
    const struct route_header *h,const unsigned char *payload,size_t size)
{
    if(size<8)return -KERNEL_EINVAL;
    if(payload[0]!=2)return -KERNEL_EAFNOSUPPORT;
    uint32_t address=0,local=0,flags=payload[2];
    struct kernel_ipv4_address_update u={.prefix=payload[1],.scope=payload[3]};
    __builtin_memcpy(&u.index,payload+4,4);
    if(u.prefix>32 || !u.index || u.index>INT32_MAX)return -KERNEL_EINVAL;
    struct route_attributes attrs={payload+8,size-8};
    struct route_attr a;
    int status;
    while((status=route_next_attr(&attrs,&a))>0) {
        switch(a.type) {
        case 1:status=route_u32(&a,&address);break; /* IFA_ADDRESS */
        case 2:status=route_u32(&a,&local);break; /* IFA_LOCAL */
        case 3:status=route_ifname(&a,u.label);break; /* IFA_LABEL */
        case 4:status=route_u32(&a,&u.broadcast);u.has_broadcast=true;break; /* IFA_BROADCAST */
        case 8:status=route_u32(&a,&flags);break; /* IFA_FLAGS */
        default:return -KERNEL_EOPNOTSUPP;
        }
        if(status)return status;
    }
    if(status)return status;
    if(local && address && local!=address)return -KERNEL_EOPNOTSUPP; /* point-to-point address pairs */
    u.address=local?local:address;
    if(!u.address)return -KERNEL_EINVAL;
    if(flags&~128U)return -KERNEL_EOPNOTSUPP;
    u.flags=flags;
    return kernel_net_ipv4_address_change(ns,&u,h->flags,h->type==ROUTE_NEWADDR);
}

static int route_route_control(struct kernel_net_namespace *ns,struct kernel_heap *heap,
    const struct route_header *h,const unsigned char *payload,size_t size)
{
    if(size<12)return -KERNEL_EINVAL;
    if(payload[0]!=2)return -KERNEL_EAFNOSUPPORT;
    uint32_t table=payload[4],flags;
    __builtin_memcpy(&flags,payload+8,4);
    int add=h->type==ROUTE_NEWROUTE;
    if(payload[1]>32)return -KERNEL_EINVAL;
    if(payload[2] || payload[3] || flags || (payload[7]!=1 && (add || payload[7])))
        return -KERNEL_EOPNOTSUPP;
    struct kernel_ipv4_route_update u={.prefix=payload[1],.scope=payload[6],.protocol=payload[5]};
    struct route_attributes attrs={payload+12,size-12};
    struct route_attr a;
    int status;
    while((status=route_next_attr(&attrs,&a))>0) {
        switch(a.type) {
        case 1:status=route_u32(&a,&u.destination);break; /* RTA_DST */
        case 4:status=route_u32(&a,&u.index);break; /* RTA_OIF */
        case 5:status=route_u32(&a,&u.gateway);break; /* RTA_GATEWAY */
        case 6:status=route_u32(&a,&u.metric);break; /* RTA_PRIORITY */
        case 7:status=route_u32(&a,&u.source);break; /* RTA_PREFSRC */
        case 15:status=route_u32(&a,&table);break; /* RTA_TABLE */
        default:return -KERNEL_EOPNOTSUPP;
        }
        if(status)return status;
    }
    if(status)return status;
    if(table && table!=254)return -KERNEL_EOPNOTSUPP;
    if(u.index>INT32_MAX || (add && !u.index && !u.gateway))return -KERNEL_EINVAL;
    return kernel_net_ipv4_route_change(ns,&u,h->flags,add,heap);
}

static int route_control(struct kernel_net_namespace *ns,struct kernel_task *caller,struct kernel_heap *heap,int opener_admin,
    const struct route_header *h,const unsigned char *payload,size_t size)
{
    if(!opener_admin || !kernel_credentials_capable(kernel_credentials_current(),KERNEL_CAP_NET_ADMIN))
        return -KERNEL_EPERM;
    if(h->type<=ROUTE_SETLINK)return route_link_control(ns,caller,h,payload,size);
    if(h->type<=ROUTE_DELADDR)return route_address_control(ns,h,payload,size);
    return route_route_control(ns,heap,h,payload,size);
}
static int route_link(struct route_output *out,const struct route_header *request,
    const struct kernel_socket_interface *s,int dump)
{
    struct { uint8_t family,pad; uint16_t type; int32_t index; uint32_t flags,change; } info=
        {0,0,s->hardware_type,(int32_t)s->index,s->flags|(s->link_up?0x10000U:0),0};
    struct route_header *h=route_message(out,16,dump?2:0,request->sequence,&info,sizeof(info));
    if(!h)return -KERNEL_ENOBUFS;
    size_t name=0;while(name<sizeof(s->name) && s->name[name])name++;
    if(name==sizeof(s->name))return -KERNEL_EINVAL;
    uint8_t state=(s->flags&8)?0:((s->flags&0x40)?6:2);
    uint8_t broadcast[6];__builtin_memset(broadcast,s->hardware_type==772?0:255,6);
    if(route_attribute(out,h,3,s->name,name+1) || route_attribute(out,h,4,&s->mtu,4) ||
       route_attribute(out,h,1,s->mac,6) || route_attribute(out,h,2,broadcast,6) ||
       route_attribute(out,h,16,&state,1) || route_attribute(out,h,13,(uint32_t[]){0},4) ||
       route_attribute(out,h,6,"noqueue",8))return -KERNEL_ENOBUFS;
    if(s->peer_index) {
        const struct { uint16_t length,type; char name[8]; } veth={9,ROUTE_INFO_KIND,"veth"};
        if(route_attribute(out,h,ROUTE_IFLA_LINK,&s->peer_index,4))return -KERNEL_ENOBUFS;
        if(s->macvlan_mode) {
            const struct {uint16_t len,type;char kind[8];uint16_t nested,data,attr,mode;uint32_t value;}
                info={12,ROUTE_INFO_KIND,"macvlan",12,ROUTE_INFO_DATA,8,1,s->macvlan_mode};
            if(route_attribute(out,h,ROUTE_IFLA_LINKINFO,&info,sizeof(info)))return -KERNEL_ENOBUFS;
        } else if(route_attribute(out,h,ROUTE_IFLA_LINKINFO,&veth,sizeof(veth)))return -KERNEL_ENOBUFS;
    }
    return 0;
}
static unsigned route_prefix(uint32_t mask)
{
    const uint8_t *p=(const uint8_t *)&mask;unsigned bits=0;
    for(unsigned i=0;i<4;i++)for(unsigned b=128;b;b>>=1) {if(!(p[i]&b))return bits;bits++;}
    return bits;
}
static int route_address(struct route_output *out,const struct route_header *request,
    const struct kernel_socket_interface *s,unsigned family,int slot)
{
    if(family==10 && (slot<0?!s->ipv6_present:!s->ipv6_addresses[slot].present))return 0;
    if(family==2 && !s->address)return 0;
    uint8_t address[16]={0};size_t size=family==10?16:4;
    if(family==10)__builtin_memcpy(address,slot<0?s->ipv6_address:s->ipv6_addresses[slot].address,16);else __builtin_memcpy(address,&s->address,4);
    struct { uint8_t family,prefix,flags,scope; uint32_t index; } info=
        {family,family==10?(slot<0?(s->hardware_type==772?128:64):s->ipv6_addresses[slot].prefix):route_prefix(s->netmask),
         family==10?(slot<0?s->ipv6_flags:s->ipv6_addresses[slot].flags):128|(slot==1),
         s->hardware_type==772?254:family==10?(slot<0?253:0):s->ipv4_scope,s->index};
    struct route_header *h=route_message(out,20,2,request->sequence,&info,sizeof(info));
    if(!h)return -KERNEL_ENOBUFS;
    if(route_attribute(out,h,1,address,size) || route_attribute(out,h,2,address,size))return -KERNEL_ENOBUFS;
    if(family==10 && slot>=0) {
        const struct kernel_socket_ipv6_address *a=&s->ipv6_addresses[slot];
        uint32_t cacheinfo[4]={a->preferred,a->valid,a->created,a->updated};
        if(route_attribute(out,h,6,cacheinfo,sizeof(cacheinfo)))return -KERNEL_ENOBUFS;
    }
    if(family==2) {
        size_t n=0;while(n<15 && s->name[n])n++;
        if(route_attribute(out,h,3,s->name,n+1))return -KERNEL_ENOBUFS;
        if(s->hardware_type!=772) { uint32_t broadcast=s->ipv4_broadcast;
            if(route_attribute(out,h,4,&broadcast,4))return -KERNEL_ENOBUFS; }
    }
    return 0;
}
static int route_entry(struct route_output *out,const struct route_header *request,
    const struct kernel_socket_interface *s,unsigned kind)
{
    /* Existing IPv4 direct-subnet selection and one configured default gateway. */
    if(!s->address)return 0;
    if(kind==1 && !s->default_route)return 0;
    unsigned local=kind==2 || (kind==0 && s->hardware_type==772);
    if(!local && !(s->flags&1))return 0;
    if(kind==2 && s->hardware_type==772)return 0;
    uint32_t table=local?255:254;
    struct { uint8_t family,dst,src,tos,table,protocol,scope,type; uint32_t flags; } info=
        {2,kind==1?0:kind==2?32:route_prefix(s->netmask),0,0,table,2,local?254:kind==1?0:253,local?2:1,0};
    uint32_t destination=kind==2?s->address:s->address&s->netmask;
    struct route_header *h=route_message(out,24,2,request->sequence,&info,sizeof(info));
    if(!h)return -KERNEL_ENOBUFS;
    if(route_attribute(out,h,15,&table,4) || route_attribute(out,h,4,&s->index,4))return -KERNEL_ENOBUFS;
    if(kind==1) {if(route_attribute(out,h,5,&s->gateway,4))return -KERNEL_ENOBUFS;}
    else if(route_attribute(out,h,1,&destination,4) || route_attribute(out,h,7,&s->address,4))return -KERNEL_ENOBUFS;
    return 0;
}
static int route_explicit_ipv4(struct route_output *out,const struct route_header *request,
    const struct kernel_ipv4_route_update *r)
{
    const uint8_t info[12]={2,r->prefix,0,0,254,r->protocol,r->scope,1};
    struct route_header *h=route_message(out,24,2,request->sequence,info,sizeof(info));
    if(!h)return -KERNEL_ENOBUFS;
    if(route_attribute(out,h,15,(uint32_t[]){254},4) || route_attribute(out,h,4,&r->index,4) ||
       (r->prefix && route_attribute(out,h,1,&r->destination,4)) ||
       (r->gateway && route_attribute(out,h,5,&r->gateway,4)) ||
       (r->source && route_attribute(out,h,7,&r->source,4)) ||
       (r->metric && route_attribute(out,h,6,&r->metric,4)))return -KERNEL_ENOBUFS;
    return 0;
}
static int route_ipv6(struct route_output *out,const struct route_header *request,
    const struct kernel_socket_interface *s)
{
    if(!s->ipv6_present || (s->ipv6_flags&(64|8)))return 0;
    uint8_t info[12]={10,128,0,0,255,2,0,2};
    uint8_t destination[16];__builtin_memcpy(destination,s->ipv6_address,16);
    struct route_header *h=route_message(out,24,2,request->sequence,info,sizeof(info));
    if(!h)return -KERNEL_ENOBUFS;
    if(route_attribute(out,h,15,(uint32_t[]){255},4) ||
        route_attribute(out,h,1,destination,16) || route_attribute(out,h,4,&s->index,4))return -KERNEL_ENOBUFS;
    if(s->hardware_type==772 || !(s->flags&1))return 0;
    info[1]=64;info[4]=254;info[7]=1;
    __builtin_memset(destination+8,0,8);
    h=route_message(out,24,2,request->sequence,info,sizeof(info));
    if(!h)return -KERNEL_ENOBUFS;
    return route_attribute(out,h,15,(uint32_t[]){254},4) ||
        route_attribute(out,h,1,destination,16) || route_attribute(out,h,4,&s->index,4)?-KERNEL_ENOBUFS:0;
}
static int route_static_ipv6(struct route_output *out,const struct route_header *request,
    const struct kernel_socket_interface *s)
{
    for(unsigned i=0;i<4;i++) {
        if(!s->ipv6_addresses[i].present || (s->ipv6_addresses[i].flags&(64|8)))continue;
        for(unsigned local=0;local<2;local++) {
            if(!local && (!(s->flags&1) || !(s->ipv6_addresses[i].flags&128)))continue;
            if(!local && i && s->ipv6_addresses[0].flags && !(s->ipv6_addresses[0].flags&(64|8)) &&
               s->ipv6_addresses[0].prefix==s->ipv6_addresses[i].prefix) {
                unsigned bits=s->ipv6_addresses[i].prefix,bytes=bits/8,tail=bits%8;
                if(!__builtin_memcmp(s->ipv6_addresses[0].address,s->ipv6_addresses[i].address,bytes) &&
                   (!tail || !((s->ipv6_addresses[0].address[bytes]^s->ipv6_addresses[i].address[bytes])&(255U<<(8-tail)))))continue;
            }
            uint8_t prefix=local?128:s->ipv6_addresses[i].prefix;
            uint8_t info[12]={10,prefix,0,0,local?255:254,2,0,local?2:1};
            uint8_t destination[16];__builtin_memcpy(destination,s->ipv6_addresses[i].address,16);
            for(unsigned byte=0;byte<16;byte++) {
                unsigned bits=prefix>byte*8?prefix-byte*8:0;
                if(bits<8)destination[byte]&=bits?(uint8_t)(255U<<(8-bits)):0;
            }
            struct route_header *h=route_message(out,24,2,request->sequence,info,sizeof(info));
            if(!h || route_attribute(out,h,15,(uint32_t[]){local?255:254},4) ||
                route_attribute(out,h,1,destination,16) || route_attribute(out,h,4,&s->index,4) ||
                route_attribute(out,h,6,(uint32_t[]){local?0:256},4))return -KERNEL_ENOBUFS;
        }
    }
    uint8_t zero[16]={0};
    if(!__builtin_memcmp(s->ipv6_gateway,zero,16) || !(s->flags&1))return 0;
    uint8_t info[12]={10,0,0,0,254,3,0,1};
    struct route_header *h=route_message(out,24,2,request->sequence,info,sizeof(info));
    return !h || route_attribute(out,h,15,(uint32_t[]){254},4) ||
        route_attribute(out,h,5,s->ipv6_gateway,16) || route_attribute(out,h,4,&s->index,4) ||
        route_attribute(out,h,6,(uint32_t[]){1024},4)?-KERNEL_ENOBUFS:0;
}
/* RA on-link prefixes are independent of SLAAC addresses: an A-only PIO
 * creates an address/local route, never an implied connected /64. */
static int route_ra_ipv6(struct route_output *out,const struct route_header *request,
    const struct kernel_socket_interface *s)
{
    if(!(s->flags&1) || !s->link_up)return 0;
    for(unsigned kind=0;kind<2;kind++)for(unsigned i=0;i<(kind?3U:5U);i++) {
        if(kind?!s->ipv6_routers[i].present:!s->ipv6_prefixes[i].present)continue;
        uint8_t prefix=kind?0:s->ipv6_prefixes[i].prefix;
        uint8_t info[12]={10,prefix,0,0,254,9,0,1};
        const uint8_t *address=kind?s->ipv6_routers[i].address:s->ipv6_prefixes[i].address;
        uint32_t lifetime=kind?s->ipv6_routers[i].lifetime:s->ipv6_prefixes[i].lifetime;
        struct route_header *h=route_message(out,24,2,request->sequence,info,sizeof(info));
        if(!h || route_attribute(out,h,15,(uint32_t[]){254},4) ||
           route_attribute(out,h,kind?5:1,address,16) || route_attribute(out,h,4,&s->index,4) ||
           route_attribute(out,h,6,(uint32_t[]){kind?2048:256},4))return -KERNEL_ENOBUFS;
        /* Linux IPv6 dumps expose remaining USER_HZ (100) ticks through
         * RTA_CACHEINFO, clamped to signed INT_MAX; zero means no expiry. */
        uint32_t expires=lifetime==UINT32_MAX?0:
            lifetime>21474836U?2147483647U:lifetime*100U;
        uint32_t cacheinfo[8]={0,0,expires,0,0,0,0,0};
        if(route_attribute(out,h,12,cacheinfo,sizeof(cacheinfo)))return -KERNEL_ENOBUFS;
        if(kind && route_attribute(out,h,20,&s->ipv6_routers[i].preference,1))return -KERNEL_ENOBUFS;
    }
    return 0;
}
static int route_matches(uint32_t candidate,uint32_t destination,unsigned prefix)
{
    const uint8_t *a=(const uint8_t *)&candidate,*b=(const uint8_t *)&destination;
    unsigned bytes=prefix/8,tail=prefix%8;
    return !__builtin_memcmp(a,b,bytes) && (!tail || !((a[bytes]^b[bytes])&(255U<<(8-tail))));
}

static int route_lookup(struct route_output *out,const struct route_header *h,
    const unsigned char *p,size_t size,const struct route_workspace *workspace)
{
    const struct kernel_socket_interface *ifs=workspace->interfaces;
    size_t count=workspace->count;
    uint32_t dst=0,src=0,oif=0,flags=0;int error=0;
    if(p[0]!=2)return route_error(out,h,p,size,-KERNEL_EOPNOTSUPP);
    __builtin_memcpy(&flags,p+8,4);
    if((p[1] && p[1]!=32) || (p[2] && p[2]!=32))error=-KERNEL_EINVAL;
    /* Input routing, notification and FIB-match need state this kernel lacks. */
    else if(p[3] || p[4] || p[5] || p[6] || p[7] || (flags&~0x1000U))error=-KERNEL_EOPNOTSUPP;
    for(size_t at=12;!error && at<size;) {
        uint16_t length,type;
        if(size-at<4){error=-KERNEL_EINVAL;break;}
        __builtin_memcpy(&length,p+at,2);__builtin_memcpy(&type,p+at+2,2);
        if(length<4 || length>size-at){error=-KERNEL_EINVAL;break;}
        uint32_t value=0;
        if(type==1 || type==2 || type==3 || type==4 || type==16 || type==25) {
            if(length!=8){error=-KERNEL_EINVAL;break;}
            __builtin_memcpy(&value,p+at+4,4);
            if(type==1)dst=value;
            else if(type==2)src=value;
            else if(type==4)oif=value;
            else if(type!=25 && value)error=-KERNEL_EOPNOTSUPP;
            /* UID cannot affect selection: there are no per-user rules. */
        } else error=-KERNEL_EOPNOTSUPP;
        size_t step=route_align(length);
        if(step>size-at) {if(length!=size-at)error=-KERNEL_EINVAL;break;}
        at+=step;
    }
    if(error)return route_error(out,h,p,size,error);
    const uint8_t *source_bytes=(const uint8_t *)&src;
    if(src && (!source_bytes[0] || source_bytes[0]>=224))return route_error(out,h,p,size,-KERNEL_EINVAL);
    const struct kernel_socket_interface *selected=NULL,*fallback=NULL,*loop=NULL,*bound=NULL;
    int source_ok=!src;
    for(size_t i=0;i<count;i++) {
        const struct kernel_socket_interface *s=&ifs[i];
        if(s->index==oif)bound=s;
        if(!(s->flags&1) || !s->link_up || !s->address)continue;
        if(s->address==src || (s->hardware_type==772 && (src&s->netmask)==(s->address&s->netmask)))source_ok=1;
        if(s->hardware_type==772)loop=s;
    }
    for(size_t j=0;j<workspace->alias_count;j++)
        if(workspace->aliases[j].address==src)source_ok=1;
    if(oif && !bound)return route_error(out,h,p,size,-KERNEL_ENODEV);
    if(!source_ok)return route_error(out,h,p,size,-KERNEL_ENETUNREACH);
    if(bound && (!(bound->flags&1) || !bound->link_up || !bound->address))
        return route_error(out,h,p,size,-KERNEL_ENETUNREACH);
    if(!dst)dst=src?src:loop?loop->address:0;
    const uint8_t *bytes=(const uint8_t *)&dst;
    if(!dst || bytes[0]>=224)return route_error(out,h,p,size,-KERNEL_EOPNOTSUPP);
    int local=0,prefix=-1;
    uint32_t gateway=0;
    for(size_t i=0;i<count;i++) {
        const struct kernel_socket_interface *s=&ifs[i];
        if(!(s->flags&1) || !s->link_up || !s->address)continue;
        if(dst==s->address || (s->hardware_type==772 && (dst&s->netmask)==(s->address&s->netmask))) {
            selected=s;local=1;break;
        }
        if(oif && s!=bound)continue;
        if((dst&s->netmask)==(s->address&s->netmask)) {
            int bits=route_prefix(s->netmask);
            if(bits>prefix){selected=s;prefix=bits;}
        }
        if(s->default_route)fallback=s;
    }
    uint32_t alias_source=0;
    for(size_t j=0;!local && j<workspace->alias_count;j++) {
        const struct route_alias *a=&workspace->aliases[j];
        if(((dst^a->address)&a->mask) || (oif && oif!=a->index))continue;
        for(size_t i=0;i<count;i++) {
            const struct kernel_socket_interface *s=&ifs[i];
            if(s->index!=a->index || !(s->flags&1) || !s->link_up)continue;
            int bits=route_prefix(a->mask);
            if(dst==a->address || bits>prefix) {
                selected=s;alias_source=a->address;prefix=bits;local=dst==a->address;
            }
            break;
        }
    }
    const struct kernel_ipv4_route_update *routed=NULL;
    if(!local && bytes[0]!=127)for(size_t i=0;i<workspace->route_count;i++) {
        const struct kernel_ipv4_route_update *r=&workspace->routes[i];
        if(!route_matches(dst,r->destination,r->prefix) || (oif && oif!=r->index) ||
           (r->prefix<prefix) || (r->prefix==prefix && (!routed || r->metric>=routed->metric)))continue;
        for(size_t j=0;j<count;j++) {
            const struct kernel_socket_interface *s=&ifs[j];
            if(r->index!=s->index || !(s->flags&1) || !s->link_up || !s->address)continue;
            selected=s;prefix=r->prefix;gateway=r->gateway;routed=r;break;
        }
    }
    if(!selected && fallback && bytes[0]!=127){selected=fallback;gateway=selected->gateway;}
    /* A bound device still needs its configured gateway for off-link IPv4:
     * etharp_output cannot synthesize an on-link route as Linux can. */
    if(!selected && bound && bound->gateway && bytes[0]!=127){selected=bound;gateway=bound->gateway;}
    if(!selected)return route_error(out,h,p,size,-KERNEL_ENETUNREACH);
    if(!local && selected->hardware_type!=772 && dst==(selected->address|~selected->netmask))
        return route_error(out,h,p,size,-KERNEL_EOPNOTSUPP);
    if(!local && source_bytes[0]==127 && selected->hardware_type!=772)
        return route_error(out,h,p,size,-KERNEL_EINVAL);
    uint32_t index=local && loop?loop->index:selected->index;
    if (!local && gateway) {
        for (size_t i=0;i<workspace->redirect_count;i++) {
            const struct kernel_ipv4_redirect_snapshot *entry=&workspace->redirects[i];
            if (entry->index==index && entry->destination==dst) {
                gateway=entry->gateway;
                break;
            }
        }
    }
    uint32_t preferred=src?src:routed && routed->source?routed->source:
        alias_source && !routed?alias_source:selected->address;
    uint32_t table=(local && (flags&0x1000U))?255:254;
    unsigned char info[12]={2,32,src?32:0,0,table,0,0,local?2:1,0,2,0,local?128:0};
    struct route_header *reply=route_message(out,24,0,h->sequence,info,sizeof(info));
    if(!reply)return -KERNEL_ENOBUFS;
    if(route_attribute(out,reply,15,&table,4) || route_attribute(out,reply,1,&dst,4) ||
       route_attribute(out,reply,4,&index,4) ||
       (src?route_attribute(out,reply,2,&src,4):route_attribute(out,reply,7,&preferred,4)) ||
       (gateway && route_attribute(out,reply,5,&gateway,4)))return -KERNEL_ENOBUFS;
    return (h->flags&4)?route_error(out,h,p,size,0):0;
}
static int route_request(struct route_output *out,const struct route_header *h,
    const unsigned char *payload,size_t size,const struct route_workspace *workspace)
{
    if(!(h->flags&1))return 0;
    if(h->type<16)return (h->flags&4)?route_error(out,h,payload,size,0):0;
    int dump=(h->flags&0x300)==0x300,error=0;
    size_t minimum=h->type==18?16:h->type==22?8:h->type==26?12:0;
    /* Legacy dump callers (including iproute2) send only rtgenmsg. */
    if(h->type!=18 && h->type!=22 && h->type!=26)error=-KERNEL_EOPNOTSUPP;
    else if(size<(dump?1:minimum))error=-KERNEL_EINVAL;
    else if(payload[0]!=0 && payload[0]!=2 && payload[0]!=10 && !(h->type==18 && payload[0]==17))error=-KERNEL_EAFNOSUPPORT;
    else if(!dump && h->type==22)error=-KERNEL_EOPNOTSUPP;
    if(error)return route_error(out,h,payload,size,error);
    if(!dump && h->type==26)return route_lookup(out,h,payload,size,workspace);
    int32_t index=0;char name[16]={0};
    if(size>=minimum && minimum) {
        if(h->type==18)__builtin_memcpy(&index,payload+4,4);
        size_t offset=minimum;
        while(offset<size) {
            if(size-offset<4)return route_error(out,h,payload,size,-KERNEL_EINVAL);
            uint16_t length,type;__builtin_memcpy(&length,payload+offset,2);__builtin_memcpy(&type,payload+offset+2,2);
            if(length<4 || length>size-offset)return route_error(out,h,payload,size,-KERNEL_EINVAL);
            if(h->type==18 && type==3) {
                if(length<=4 || length>20 || payload[offset+length-1])return route_error(out,h,payload,size,-KERNEL_EINVAL);
                __builtin_memcpy(name,payload+offset+4,length-4);
            }
            offset+=route_align(length);
        }
    }
    if(!dump && index<=0 && !name[0])return route_error(out,h,payload,size,-KERNEL_EINVAL);
    int found=0;
    for(size_t i=0;i<workspace->count;i++) {
        const struct kernel_socket_interface *s=&workspace->interfaces[i];
        if(!dump && ((index>0 && s->index!=(uint32_t)index) || (name[0] && __builtin_strcmp(name,s->name))))continue;
        found=1;
        if(h->type==18)error=route_link(out,h,s,dump);
        else if(h->type==22) {
            if(payload[0]!=10)error=route_address(out,h,s,2,-1);
            if(!error && payload[0]!=2) {
                error=route_address(out,h,s,10,-1);
                for(unsigned slot=0;!error && slot<4;slot++)error=route_address(out,h,s,10,(int)slot);
            }
        } else {
            if(payload[0]!=10) {
                error=route_entry(out,h,s,0);if(!error)error=route_entry(out,h,s,1);
                if(!error)error=route_entry(out,h,s,2);
            }
            if(!error && payload[0]!=2) {
                error=route_ipv6(out,h,s);
                if(!error)error=route_static_ipv6(out,h,s);
                if(!error)error=route_ra_ipv6(out,h,s);
            }
        }
        if(error)return error;
        if(dump && h->type!=ROUTE_GETLINK && payload[0]!=10) {
            for(size_t j=0;j<workspace->alias_count;j++) {
                const struct route_alias *a=&workspace->aliases[j];
                if(a->index!=s->index)continue;
                struct kernel_socket_interface alias=*s;
                alias.address=a->address;alias.netmask=a->mask;
                alias.ipv4_broadcast=a->broadcast;alias.ipv4_scope=a->scope;
                if(h->type==ROUTE_GETADDR)error=route_address(out,h,&alias,2,a->secondary);
                else {
                    if(!a->secondary)error=route_entry(out,h,&alias,0);
                    if(!error)error=route_entry(out,h,&alias,2);
                }
                if(error)return error;
            }
        }
    }
    if(!dump && !found)return route_error(out,h,payload,size,-KERNEL_ENODEV);
    if(dump && h->type==ROUTE_GETROUTE && payload[0]!=10)
        for(size_t i=0;i<workspace->route_count;i++)
            if((error=route_explicit_ipv4(out,h,&workspace->routes[i])))return error;
    if(dump)return route_message(out,3,2,h->sequence,(int32_t[]){0},4)?0:-KERNEL_ENOBUFS;
    return (h->flags&4)?route_error(out,h,payload,size,0):0;
}
static bool route_is_control(uint16_t type)
{
    return type==ROUTE_NEWLINK || type==ROUTE_DELLINK || type==ROUTE_SETLINK ||
        type==ROUTE_NEWADDR || type==ROUTE_DELADDR || type==ROUTE_NEWROUTE || type==ROUTE_DELROUTE;
}

static int route_encode(struct route_output *out,const void *data,size_t size,
    struct kernel_net_namespace *ns,struct kernel_task *caller,struct kernel_heap *heap,int opener_admin,
    struct route_workspace *workspace)
{
    size_t offset=0;
    int snapshot=0;
    while(size-offset>=sizeof(struct route_header)) {
        struct route_header h;__builtin_memcpy(&h,(const unsigned char *)data+offset,sizeof(h));
        if(h.length<sizeof(h) || h.length>size-offset)break; /* Linux drops malformed tail. */
        const unsigned char *payload=(const unsigned char *)data+offset+sizeof(h);
        size_t length=h.length-sizeof(h);
        if(h.flags&ROUTE_F_REQUEST) {
            int error;
            if(route_is_control(h.type)) {
                error=route_control(ns,caller,heap,opener_admin,&h,payload,length);
                if(error || (h.flags&ROUTE_F_ACK))error=route_error(out,&h,payload,length,error);
                snapshot=0;
            } else {
                int required=h.type==ROUTE_GETLINK || h.type==ROUTE_GETADDR?1:
                    h.type==ROUTE_GETROUTE?2:0;
                if(required>snapshot) {
                    error=route_snapshot(ns,workspace,required==2);
                    if(error)return error;
                    snapshot=required;
                }
                error=route_request(out,&h,payload,length,workspace);
            }
            if(error)return error;
        }
        size_t step=route_align(h.length);if(step>size-offset)break;offset+=step;
    }
    return 0;
}
#endif
