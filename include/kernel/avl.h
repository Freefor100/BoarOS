#ifndef BOAROS_KERNEL_AVL_H
#define BOAROS_KERNEL_AVL_H
#include <stdint.h>
/* The owner supplies synchronization and storage lifetime. Equal keys
 * are ordered by node address, independently of the embedding object. */
struct kernel_avl_node {
    struct kernel_avl_node *left,*right;
    uint64_t key;
    int8_t height;
};
static inline int kernel_avl_height(const struct kernel_avl_node *task)
{
    return task ? task->height : 0;
}

typedef void (*kernel_avl_augment)(struct kernel_avl_node *);
typedef int (*kernel_avl_less)(const struct kernel_avl_node *, const struct kernel_avl_node *);

static inline void kernel_avl_update(struct kernel_avl_node *task, kernel_avl_augment augment)
{
    int left = kernel_avl_height(task->left);
    int right = kernel_avl_height(task->right);
    task->height = (int8_t)(1 + (left > right ? left : right));
    if (augment) augment(task);
}

static inline struct kernel_avl_node *kernel_avl_rotate_left(struct kernel_avl_node *root, kernel_avl_augment augment)
{
    struct kernel_avl_node *next = root->right;
    root->right = next->left;
    next->left = root;
    kernel_avl_update(root, augment);
    kernel_avl_update(next, augment);
    return next;
}

static inline struct kernel_avl_node *kernel_avl_rotate_right(struct kernel_avl_node *root, kernel_avl_augment augment)
{
    struct kernel_avl_node *next = root->left;
    root->left = next->right;
    next->right = root;
    kernel_avl_update(root, augment);
    kernel_avl_update(next, augment);
    return next;
}

static inline struct kernel_avl_node *kernel_avl_balance(struct kernel_avl_node *root, kernel_avl_augment augment)
{
    kernel_avl_update(root, augment);
    if (kernel_avl_height(root->left) -
            kernel_avl_height(root->right) > 1) {
        if (kernel_avl_height(root->left->left) <
            kernel_avl_height(root->left->right))
            root->left = kernel_avl_rotate_left(root->left, augment);
        return kernel_avl_rotate_right(root, augment);
    }
    if (kernel_avl_height(root->right) -
            kernel_avl_height(root->left) > 1) {
        if (kernel_avl_height(root->right->right) <
            kernel_avl_height(root->right->left))
            root->right = kernel_avl_rotate_right(root->right, augment);
        return kernel_avl_rotate_left(root, augment);
    }
    return root;
}

static inline int kernel_avl_before(const struct kernel_avl_node *a,const struct kernel_avl_node *b)
{ return a->key<b->key || (a->key==b->key && (uintptr_t)a<(uintptr_t)b); }

static inline struct kernel_avl_node *kernel_avl_insert_ordered(struct kernel_avl_node *root,
    struct kernel_avl_node *task, kernel_avl_less before, kernel_avl_augment augment)
{
    if (root == 0) return task;
    if (before(task, root))
        root->left = kernel_avl_insert_ordered(root->left, task, before, augment);
    else
        root->right = kernel_avl_insert_ordered(root->right, task, before, augment);
    return kernel_avl_balance(root, augment);
}

static inline struct kernel_avl_node *kernel_avl_extract_min(struct kernel_avl_node *root,
                                                struct kernel_avl_node **minimum, kernel_avl_augment augment)
{
    if (root->left == 0) {
        *minimum = root;
        return root->right;
    }
    root->left = kernel_avl_extract_min(root->left, minimum, augment);
    return kernel_avl_balance(root, augment);
}

static inline struct kernel_avl_node *kernel_avl_remove_ordered(struct kernel_avl_node *root,
    const struct kernel_avl_node *task, kernel_avl_less before, kernel_avl_augment augment)
{
    if (root == 0) __builtin_trap();
    if (root != task) {
        if (before(task, root))
            root->left = kernel_avl_remove_ordered(root->left, task, before, augment);
        else
            root->right = kernel_avl_remove_ordered(root->right, task, before, augment);
        return kernel_avl_balance(root, augment);
    }
    if (root->left == 0) return root->right;
    if (root->right == 0) return root->left;
    struct kernel_avl_node *next;
    struct kernel_avl_node *right = kernel_avl_extract_min(root->right, &next, augment);
    next->left = root->left;
    next->right = right;
    return kernel_avl_balance(next, augment);
}

static inline struct kernel_avl_node *kernel_avl_insert_node_augmented(struct kernel_avl_node *root,
    struct kernel_avl_node *node, kernel_avl_augment augment)
{ return kernel_avl_insert_ordered(root, node, kernel_avl_before, augment); }

static inline struct kernel_avl_node *kernel_avl_remove_node_augmented(struct kernel_avl_node *root,
    const struct kernel_avl_node *node, kernel_avl_augment augment)
{ return kernel_avl_remove_ordered(root, node, kernel_avl_before, augment); }

static inline struct kernel_avl_node *kernel_avl_insert_node(struct kernel_avl_node *root,
    struct kernel_avl_node *node)
{ return kernel_avl_insert_node_augmented(root,node,0); }

static inline struct kernel_avl_node *kernel_avl_remove_node(struct kernel_avl_node *root,
    const struct kernel_avl_node *node)
{ return kernel_avl_remove_node_augmented(root,node,0); }

static inline struct kernel_avl_node *kernel_avl_first(struct kernel_avl_node *root)
{ while(root&&root->left)root=root->left;return root; }
static inline struct kernel_avl_node *kernel_avl_last(struct kernel_avl_node *root)
{ while(root&&root->right)root=root->right;return root; }
static inline struct kernel_avl_node *kernel_avl_after(struct kernel_avl_node *root,uint64_t key)
{
    struct kernel_avl_node *next=0;
    while(root){if(root->key>key){next=root;root=root->left;}else root=root->right;}
    return next;
}
/* Successor of an actual node, including equal-key neighbours. */
static inline struct kernel_avl_node *kernel_avl_next(struct kernel_avl_node *root,
    const struct kernel_avl_node *node)
{
    struct kernel_avl_node *next=0;
    while(root) {
        if(kernel_avl_before(node,root)){next=root;root=root->left;}
        else root=root->right;
    }
    return next;
}
#endif
