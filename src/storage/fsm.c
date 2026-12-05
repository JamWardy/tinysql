#include "fsm.h"

// Node i's children are 2i + 1 and 2i + 2. The last 32 bytes are unused, so no
// leaf has a child: the deepest leaf's parent, (NODES - 2) / 2, is before the
// first leaf.
#define NODES (PAGE_SIZE - 32)
#define NON_LEAVES (PAGE_SIZE / 2 - 1)
#define LEAVES (NODES - NON_LEAVES)
#define DEPTH 3
#define STEP (PAGE_SIZE / 256)

_Static_assert((NODES - 2) / 2 < NON_LEAVES, "a leaf would have a child");
_Static_assert((unsigned long long)LEAVES * LEAVES * LEAVES >= 4294967296ULL,
               "three levels must cover every page");

// Rounds down, so a page has at least the room it's said to.
static unsigned char room_to_category(size_t avail) {
    size_t category = avail / STEP;
    return (unsigned char)(category > 255 ? 255 : category);
}

// Rounds up, so a page found has room.
static unsigned char need_to_category(size_t need) {
    size_t category = (need + STEP - 1) / STEP;
    return (unsigned char)(category > 255 ? 255 : category);
}

// Where the page at level (0 at the bottom) and position in that level is in
// the fork: one more than the pages before it, depth-first, which are its own
// subtree's first descendants and every earlier subtree at each level.
static uint32_t physical_page(int level, uint64_t position) {
    uint64_t leaf = position;
    uint64_t pages = 0;

    for (int l = 0; l < level; l++) {
        leaf *= LEAVES;
    }
    for (int l = 0; l < DEPTH; l++) {
        pages += leaf + 1;
        leaf /= LEAVES;
    }
    return (uint32_t)(pages - (uint64_t)level - 1);
}

static RelFork fsm_fork(Oid table) {
    return (RelFork){ table, FORK_FSM };
}

// Pins the FSM page, adding pages of zeros up to it if extend is set. Without
// extend, *exists is 0 for a page past the end, which knows of no room.
static int read_fsm_page(BufferPool *pool, Oid table, uint32_t page,
                         int extend, BufferId *out, int *exists,
                         Error *error) {
    uint32_t count;

    if (!pool_page_count(pool, fsm_fork(table), &count, error)) {
        return 0;
    }
    if (page >= count && !extend) {
        *exists = 0;
        return 1;
    }
    while (count <= page) {
        BufferId added;
        uint32_t number;

        if (!pool_extend(pool, fsm_fork(table), &added, &number, error)) {
            return 0;
        }
        pool_release(pool, added);
        count = number + 1;
    }

    *exists = 1;
    return pool_read(pool, fsm_fork(table), page, out, error);
}

// Sets a leaf and fixes the nodes above it. Returns the page's new root.
static unsigned char set_leaf(unsigned char *nodes, size_t slot,
                              unsigned char value) {
    size_t node = NON_LEAVES + slot;

    nodes[node] = value;
    while (node > 0) {
        node = (node - 1) / 2;

        size_t left = 2 * node + 1;
        size_t right = left + 1;
        unsigned char most = nodes[left];

        if (right < NODES && nodes[right] > most) {
            most = nodes[right];
        }
        if (nodes[node] == most) {
            break;
        }
        nodes[node] = most;
    }
    return nodes[0];
}

// Sets the leaf for position at level, and each root that changes in the
// levels above.
static int set_value(BufferPool *pool, Oid table, int level,
                     uint64_t position, unsigned char value, Error *error) {
    for (; level < DEPTH; level++) {
        uint64_t parent = position / LEAVES;
        size_t slot = (size_t)(position % LEAVES);
        BufferId buffer;
        int exists;

        if (!read_fsm_page(pool, table, physical_page(level, parent), 1,
                           &buffer, &exists, error)) {
            return 0;
        }

        unsigned char *nodes = pool_page(pool, buffer);
        unsigned char before = nodes[0];

        if (nodes[NON_LEAVES + slot] != value) {
            value = set_leaf(nodes, slot, value);
            pool_mark_dirty(pool, buffer);
        } else {
            value = before;
        }
        pool_release(pool, buffer);

        if (value == before) {
            return 1;
        }
        position = parent;
    }
    return 1;
}

int fsm_record(BufferPool *pool, Oid table, uint32_t page, size_t avail,
               Error *error) {
    return set_value(pool, table, 0, page, room_to_category(avail), error);
}

// The first leaf with at least category, which the root says there is.
static size_t find_leaf(const unsigned char *nodes, unsigned char category) {
    size_t node = 0;

    while (node < NON_LEAVES) {
        size_t left = 2 * node + 1;

        node = nodes[left] >= category ? left : left + 1;
    }
    return node - NON_LEAVES;
}

int fsm_search(BufferPool *pool, Oid table, size_t need, int *found,
               uint32_t *page, Error *error) {
    unsigned char category = need_to_category(need);
    uint64_t position = 0;

    *found = 0;
    for (int level = DEPTH - 1; level >= 0; level--) {
        BufferId buffer;
        int exists;

        if (!read_fsm_page(pool, table, physical_page(level, position), 0,
                           &buffer, &exists, error)) {
            return 0;
        }
        if (!exists) {
            return 1;
        }

        const unsigned char *nodes = pool_page(pool, buffer);
        unsigned char root = nodes[0];
        size_t slot = root >= category ? find_leaf(nodes, category) : 0;

        pool_release(pool, buffer);

        if (root < category) {
            // Only a page below disagreeing with its leaf above gets here
            // past the top: put the leaf right, so the next search skips it.
            if (level < DEPTH - 1 &&
                !set_value(pool, table, level + 1, position, root, error)) {
                return 0;
            }
            return 1;
        }
        position = position * LEAVES + slot;
    }

    *found = 1;
    *page = (uint32_t)position;
    return 1;
}
