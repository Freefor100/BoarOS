#include <kernel/namespace.h>
#include <kernel/credentials.h>
#include <kernel/errno.h>
#include <kernel/heap.h>
#include <kernel/sync.h>
#include <string.h>

#define USERNS_UNMAPPED UINT32_MAX
#define USERNS_MAP_EXTENTS 340U

struct userns_extent { uint32_t inside, outside, count; };
struct userns_map {
    unsigned count;
    struct userns_extent extents[];
};
struct user_namespace {
    struct kernel_namespace base;
    struct userns_map *maps[2];
    uint32_t owner, group;
    unsigned depth, setgroups_allowed, parent_setfcap;
    struct kernel_fan_limits fan;
};

static struct user_namespace initial = {
    .base = {.references = 1, .type = KERNEL_NS_USER, .id = 4026531837U},
    .setgroups_allowed = 1,
    .fan = {128, 8192},
};
/* Map allocations are complete and immutable when published. The lock orders
 * writes of gid_map against the irreversible setgroups policy transition. */
static struct kernel_raw_lock map_lock = {
    .rank = KERNEL_RAW_RANK_OBJECT, .initialized = KERNEL_RAW_INITIALIZED,
};

struct kernel_namespace *kernel_userns_initial(void) { return &initial.base; }
struct kernel_fan_limits *kernel_userns_fan_limits(struct kernel_namespace *ns)
{ return ns ? &((struct user_namespace *)ns)->fan : &initial.fan; }

static const struct kernel_namespace *userns(const struct kernel_namespace *ns)
{ return ns ? ns : &initial.base; }

static const struct user_namespace *user_object(const struct kernel_namespace *ns)
{ return (const struct user_namespace *)userns(ns); }

int kernel_userns_can_see(const struct kernel_namespace *ancestor, const struct kernel_namespace *ns)
{
    for (ns = userns(ns); ns; ns = ns->user_owner)
        if (ns == userns(ancestor)) return 1;
    return 0;
}

int kernel_userns_capable(const struct kernel_credentials *cred,
    const struct kernel_namespace *target, unsigned cap)
{
    if (cap>KERNEL_CAP_LAST_CAP)return 0;
    const struct kernel_namespace *own = userns(cred->user_namespace);
    for (target = userns(target); target; target = target->user_owner) {
        if (target == own)
            return !!(cred->effective & (UINT64_C(1) << cap));
        if (target->user_owner == own && user_object(target)->owner == cred->euid)
            return 1;
    }
    return 0;
}

uint32_t kernel_userns_owner_uid(const struct kernel_namespace *ns)
{ return user_object(ns)->owner; }

static uint32_t map_id(const struct kernel_namespace *ns, int group, uint32_t id,
    uint32_t length, int to_global)
{
    if (id == USERNS_UNMAPPED || !length || length > USERNS_UNMAPPED - id)
        return USERNS_UNMAPPED;
    if (userns(ns) == &initial.base) return id;
    const struct userns_map *map = __atomic_load_n(&user_object(ns)->maps[group], __ATOMIC_ACQUIRE);
    if (map) for (unsigned i = 0; i < map->count; ++i) {
        const struct userns_extent *entry = &map->extents[i];
        uint32_t begin = to_global ? entry->inside : entry->outside;
        if (id >= begin && length <= entry->count && id - begin <= entry->count - length)
            return (to_global ? entry->outside : entry->inside) + (id - begin);
    }
    return USERNS_UNMAPPED;
}

uint32_t kernel_userns_id_down(const struct kernel_namespace *ns, int group,
    uint32_t first, uint32_t count)
{ return map_id(ns, group, first, count, 1); }

uint32_t kernel_userns_id_up(const struct kernel_namespace *ns, int group, uint32_t id)
{ return map_id(ns, group, id, 1, 0); }

int kernel_userns_allows_setgroups(const struct kernel_namespace *ns)
{
    const struct user_namespace *owner = user_object(ns);
    return owner == &initial || (__atomic_load_n(&owner->maps[1], __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&owner->setgroups_allowed, __ATOMIC_ACQUIRE));
}

void kernel_userns_enter(struct kernel_credentials *cred, struct kernel_namespace *ns)
{
    struct kernel_namespace *old = cred->user_namespace;
    cred->user_namespace = ns == &initial.base ? NULL : kernel_namespace_get(ns);
    cred->securebits = 0;
    cred->permitted = cred->effective = cred->bounding = KERNEL_CAP_VALID_MASK;
    cred->inheritable = cred->ambient = 0;
    kernel_namespace_put(old);
}

static void destroy_userns(struct kernel_namespace *base)
{
    struct user_namespace *ns = (struct user_namespace *)base;
    for (unsigned i = 0; i < 2; ++i)
        if (ns->maps[i]) kernel_heap_release(base->heap, ns->maps[i]);
    kernel_heap_release(base->heap, ns);
}

int kernel_userns_create(struct kernel_credentials *cred)
{
    struct kernel_namespace *parent = cred->user_namespace ?: &initial.base;
    const struct user_namespace *ancestor = user_object(parent);
    if (ancestor->depth > KERNEL_USERNS_MAX_DEPTH) return -KERNEL_ENOSPC;
    if (kernel_userns_id_up(parent, 0, cred->euid) == USERNS_UNMAPPED ||
        kernel_userns_id_up(parent, 1, cred->egid) == USERNS_UNMAPPED) return -KERNEL_EPERM;
    struct user_namespace *ns = NULL;
    if (kernel_heap_allocate_zeroed(cred->heap, 1, sizeof(*ns), (void **)&ns))
        return -KERNEL_ENOMEM;
    kernel_namespace_init(&ns->base, KERNEL_NS_USER, cred->heap, destroy_userns);
    ns->base.user_owner = kernel_namespace_get(parent);
    ns->owner = cred->euid;
    ns->group = cred->egid;
    ns->depth = ancestor->depth + 1;
    ns->fan = (struct kernel_fan_limits){INT32_MAX, INT32_MAX};
    ns->setgroups_allowed = __atomic_load_n(&ancestor->setgroups_allowed, __ATOMIC_ACQUIRE);
    ns->parent_setfcap = kernel_userns_capable(cred, parent, KERNEL_CAP_SETFCAP);
    kernel_userns_enter(cred, &ns->base);
    kernel_namespace_put(&ns->base);
    return 0;
}

static int map_space(char c)
{ return c == ' ' || c == '\t' || c == '\r' || c == '\v' || c == '\f'; }

static int map_number(const char **p, const char *end, uint32_t *value)
{
    while (*p < end && map_space(**p)) ++*p;
    if (*p == end || **p < '0' || **p > '9') return -KERNEL_EINVAL;
    uint32_t n = 0;
    do {
        unsigned digit = (unsigned)(*(*p)++ - '0');
        if (n > (UINT32_MAX - digit) / 10U) return -KERNEL_EINVAL;
        n = n * 10U + digit;
    } while (*p < end && **p >= '0' && **p <= '9');
    *value = n;
    return 0;
}

static int ranges_overlap(uint32_t a, uint32_t an, uint32_t b, uint32_t bn)
{ return a < b + bn && b < a + an; }

static int parse_map(struct userns_map *map, const char *p, const char *end)
{
    while (p < end) {
        if (map->count == USERNS_MAP_EXTENTS) return -KERNEL_EINVAL;
        struct userns_extent *e = &map->extents[map->count];
        if (map_number(&p, end, &e->inside) || p == end || !map_space(*p) ||
            map_number(&p, end, &e->outside) || p == end || !map_space(*p) ||
            map_number(&p, end, &e->count)) return -KERNEL_EINVAL;
        while (p < end && map_space(*p)) ++p;
        if (p < end && *p++ != '\n') return -KERNEL_EINVAL;
        if (!e->count || e->count > UINT32_MAX - e->inside || e->count > UINT32_MAX - e->outside)
            return -KERNEL_EINVAL;
        for (unsigned i = 0; i < map->count; ++i) {
            const struct userns_extent *other = &map->extents[i];
            if (ranges_overlap(e->inside, e->count, other->inside, other->count) ||
                ranges_overlap(e->outside, e->count, other->outside, other->count))
                return -KERNEL_EINVAL;
        }
        ++map->count;
    }
    return map->count ? 0 : -KERNEL_EINVAL;
}

static int write_map(struct user_namespace *ns, int group, const struct kernel_credentials *opener,
    const char *text, size_t size)
{
    struct kernel_namespace *parent = ns->base.user_owner;
    const struct kernel_namespace *opened_in = userns(opener->user_namespace);
    if (!parent || (opened_in != parent && opened_in != &ns->base) ||
        !kernel_userns_capable(opener, &ns->base, KERNEL_CAP_SYS_ADMIN)) return -KERNEL_EPERM;
    if (__atomic_load_n(&ns->maps[group],__ATOMIC_ACQUIRE)) return -KERNEL_EPERM;
    struct userns_map *map = NULL;
    if (kernel_heap_allocate_zeroed(ns->base.heap, 1,
        sizeof(*map) + USERNS_MAP_EXTENTS * sizeof(map->extents[0]), (void **)&map)) return -KERNEL_ENOMEM;
    int error = parse_map(map, text, text + size);
    if (error) goto Finish;
    unsigned capability = group ? KERNEL_CAP_SETGID : KERNEL_CAP_SETUID;
    int parent_privileged = kernel_userns_capable(opener, parent, capability) &&
        kernel_userns_capable(kernel_credentials_current(), parent, capability);
    for (unsigned i = 0; i < map->count; ++i) {
        struct userns_extent *e = &map->extents[i];
        if (!group && !e->outside && !(opened_in == &ns->base ? ns->parent_setfcap!=0 :
                kernel_userns_capable(opener, parent, KERNEL_CAP_SETFCAP))) {
            error = -KERNEL_EPERM;
            goto Finish;
        }
        e->outside = kernel_userns_id_down(parent, group, e->outside, e->count);
        if (e->outside == USERNS_UNMAPPED) { error = -KERNEL_EPERM; goto Finish; }
    }
    if (map->count>5) for (unsigned i=1;i<map->count;++i) {
        struct userns_extent row=map->extents[i];
        unsigned j=i;
        while(j && map->extents[j-1].inside>row.inside) {
            map->extents[j]=map->extents[j-1];
            --j;
        }
        map->extents[j]=row;
    }
    {
        KERNEL_RAW_SCOPE(guard, &map_lock);
        int own_single = map->count == 1 && map->extents[0].count == 1 && ns->owner == opener->euid &&
            (group ? map->extents[0].outside == opener->egid && !ns->setgroups_allowed :
                     map->extents[0].outside == opener->euid);
        if (ns->maps[group] || !(own_single || parent_privileged)) error = -KERNEL_EPERM;
        else { __atomic_store_n(&ns->maps[group], map, __ATOMIC_RELEASE); map = NULL; }
    }
Finish:
    if (map) kernel_heap_release(ns->base.heap, map);
    return error;
}

static int write_setgroups(struct user_namespace *ns, const struct kernel_credentials *opener,
    const char *text, size_t size)
{
    if (!kernel_userns_capable(opener, &ns->base, KERNEL_CAP_SYS_ADMIN)) return -KERNEL_EPERM;
    if (size>=8) return -KERNEL_EINVAL;
    while (size && (map_space(text[size - 1]) || text[size - 1] == '\n')) --size;
    int allow = size == 5 && !memcmp(text, "allow", 5);
    if (!allow && (size != 4 || memcmp(text, "deny", 4))) return -KERNEL_EINVAL;
    KERNEL_RAW_SCOPE(guard, &map_lock);
    if (allow) return ns->setgroups_allowed ? 0 : -KERNEL_EPERM;
    if (ns->maps[1] || ns == &initial) return -KERNEL_EPERM;
    __atomic_store_n(&ns->setgroups_allowed, 0, __ATOMIC_RELEASE);
    return 0;
}

static void number_column(char *buffer, uint32_t value)
{
    memset(buffer, ' ', 10);
    unsigned n = 10;
    do { buffer[--n] = '0' + value % 10U; value /= 10U; } while (value);
}

static size_t read_at(char *output, size_t size, uint64_t position, const char *text, size_t length)
{
    if (position >= length) return 0;
    size_t n = length - (size_t)position;
    if (n > size) n = size;
    memcpy(output, text + position, n);
    return n;
}

int kernel_userns_control(struct kernel_namespace *base, enum kernel_userns_control kind, int write,
    const struct kernel_credentials *opener, uint64_t *offset, char *buffer, size_t size, size_t *count)
{
    struct user_namespace *ns = (struct user_namespace *)base;
    *count = 0;
    if (write) {
        if (*offset || !size || size >= BOAROS_PAGE_SIZE) return -KERNEL_EINVAL;
        int result = kind == KERNEL_USERNS_SETGROUPS ? write_setgroups(ns, opener, buffer, size) :
            write_map(ns, kind == KERNEL_USERNS_GID_MAP, opener, buffer, size);
        if (result) return result;
        *count = size;
    } else if (kind == KERNEL_USERNS_SETGROUPS) {
        int allowed = __atomic_load_n(&ns->setgroups_allowed, __ATOMIC_ACQUIRE);
        *count = read_at(buffer, size, *offset, allowed ? "allow\n" : "deny\n", allowed ? 6U : 5U);
    } else {
        int group = kind == KERNEL_USERNS_GID_MAP;
        const struct userns_map *map = __atomic_load_n(&ns->maps[group], __ATOMIC_ACQUIRE);
        const struct kernel_namespace *viewer = userns(opener->user_namespace);
        if (viewer == base) viewer = base->user_owner;
        unsigned rows = ns == &initial ? 1U : map ? map->count : 0U;
        for (uint64_t row = *offset / 33U; row < rows && *count < size; ++row) {
            struct userns_extent e = map ? map->extents[row] : (struct userns_extent){0, 0, UINT32_MAX};
            uint32_t outside = kernel_userns_id_up(viewer, group, e.outside);
            char line[33];
            number_column(line, e.inside); line[10] = ' ';
            number_column(line + 11, outside); line[21] = ' ';
            number_column(line + 22, e.count); line[32] = '\n';
            *count += read_at(buffer + *count, size - *count, *offset % 33U && !*count ?
                *offset % 33U : 0, line, sizeof(line));
        }
    }
    *offset += *count;
    return 0;
}
