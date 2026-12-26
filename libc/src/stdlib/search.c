/* POSIX search trees. Keep the key first: callers access nodes as key pointers. */
#include <search.h>
#include <stdlib.h>

typedef struct node {
    const void *key;
    struct node *child[2];
    int height;
} node;
typedef int (*compare_fn)(const void *, const void *);

static int height(node *n) {
    return n ? n->height : 0;
}

static void update(node *n) {
    int left = height(n->child[0]), right = height(n->child[1]);
    n->height = 1 + (left > right ? left : right);
}

static node *promote(node *root, int side) {
    node *top = root->child[side];
    root->child[side] = top->child[!side];
    top->child[!side] = root;
    update(root);
    update(top);
    return top;
}

static node *balance(node *root) {
    update(root);
    int diff = height(root->child[1]) - height(root->child[0]);
    if (diff >= -1 && diff <= 1) return root;
    int side = diff > 0;
    node *heavy = root->child[side];
    if (height(heavy->child[!side]) > height(heavy->child[side]))
        root->child[side] = promote(heavy, !side);
    return promote(root, side);
}

void *tfind(const void *key, void *const *root, compare_fn cmp) {
    node *n = root ? *root : NULL;
    while (n) {
        int order = cmp(key, n->key);
        if (!order) return n;
        n = n->child[order > 0];
    }
    return NULL;
}

static node *insert(node *n, const void *key, compare_fn cmp, node **found) {
    if (!n) {
        n = malloc(sizeof(*n));
        if (n) *n = (node){.key = key, .height = 1};
        return *found = n;
    }
    int order = cmp(key, n->key);
    if (!order) return *found = n;
    int side = order > 0;
    n->child[side] = insert(n->child[side], key, cmp, found);
    return balance(n);
}

void *tsearch(const void *key, void **root, compare_fn cmp) {
    if (!root) return NULL;
    node *found;
    *root = insert(*root, key, cmp, &found);
    return found;
}

static node *detach_min(node *n, node **minimum) {
    if (!n->child[0]) {
        *minimum = n;
        return n->child[1];
    }
    n->child[0] = detach_min(n->child[0], minimum);
    return balance(n);
}

static node *erase(node *n, void *parent, const void *key, compare_fn cmp, void **result) {
    if (!n) return NULL;
    int order = cmp(key, n->key);
    if (order) {
        int side = order > 0;
        n->child[side] = erase(n->child[side], n, key, cmp, result);
        return balance(n);
    }
    *result = parent;
    node *next = n->child[0];
    if (n->child[1]) {
        node *right = detach_min(n->child[1], &next);
        next->child[0] = n->child[0];
        next->child[1] = right;
        next = balance(next);
    }
    free(n);
    return next;
}

void *tdelete(const void *key, void **root, compare_fn cmp) {
    if (!root || !*root) return NULL;
    void *result = NULL;
    /* Successful root deletion has no parent; return a non-null token. */
    *root = erase(*root, root, key, cmp, &result);
    return result;
}

static void walk(const node *n, void (*visit)(const void *, VISIT, int), int depth) {
    if (!n) return;
    if (!n->child[0] && !n->child[1]) {
        visit(n, leaf, depth);
        return;
    }
    visit(n, preorder, depth);
    walk(n->child[0], visit, depth + 1);
    visit(n, postorder, depth);
    walk(n->child[1], visit, depth + 1);
    visit(n, endorder, depth);
}

void twalk(const void *root, void (*visit)(const void *, VISIT, int)) {
    if (visit) walk(root, visit, 0);
}
