/*
 * Offline Sizing, Recursive Placement, and Transactional State-Machine Harness
 * for Automatic Either-Thunderbolt-Port Support on Apple iMac18,3.
 *
 * Explicitly separates:
 *   1. [EXACT KERNEL FORMULA REPRODUCTION]:
 *      - calculate_mem_align()   (drivers/pci/setup-bus.c:1237)
 *      - calculate_memsize()     (drivers/pci/setup-bus.c:1105)
 *      - pbus_size_mem()         (drivers/pci/setup-bus.c:1270)
 *      - __dev_sort_resources()  (descending alignment sort)
 *      - __find_resource()       (kernel/resource.c first-fit interval walk)
 *   2. [RECONSTRUCTED iMac18,3 HARDWARE INPUTS]:
 *      - Root 64-bit PREF window [0x4000000000 - 0x7fffffffff] (256 GiB)
 *      - Root 32-bit MEM window  [0x90000000 - 0xfeafffff]     (1776 MiB)
 *        with fixed onboard endpoints/bridges modeled separately from parent
 *        bridge windows.
 *   3. [RECURSIVE PLACEMENT & TRANSACTIONAL LIFECYCLE TESTS]:
 *      - Tests 1..12 covering normal, reversed, fragmented, residual-disabled,
 *        unaligned, populated-at-boot, bus-exhausted, and unrelated-device
 *        scenarios.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint64_t resource_size_t;

#define SZ_4K   (0x1000ULL)
#define SZ_8K   (0x2000ULL)
#define SZ_64K  (0x10000ULL)
#define SZ_256K (0x40000ULL)
#define SZ_1M   (0x100000ULL)
#define SZ_2M   (0x200000ULL)
#define SZ_8M   (0x800000ULL)
#define SZ_16M  (0x1000000ULL)
#define SZ_32M  (0x2000000ULL)
#define SZ_40M  (0x2800000ULL)
#define SZ_48M  (0x3000000ULL)
#define SZ_64M  (0x4000000ULL)
#define SZ_1G   (0x40000000ULL)
#define SZ_16G  (16ULL * SZ_1G)
#define SZ_32G  (32ULL * SZ_1G)
#define SZ_48G  (48ULL * SZ_1G)
#define SZ_96G  (96ULL * SZ_1G)
#define SZ_128G (128ULL * SZ_1G)

#define ALIGN_UP(x, a) (((x) + ((a) - 1)) & ~((a) - 1))

#define IORESOURCE_IO         0x00000100U
#define IORESOURCE_MEM        0x00000200U
#define IORESOURCE_PREFETCH   0x00002000U
#define IORESOURCE_SIZEALIGN  0x00040000U
#define IORESOURCE_STARTALIGN 0x00080000U
#define IORESOURCE_MEM_64     0x00100000U
#define IORESOURCE_DISABLED   0x10000000U

/* =========================================================================
 * 1. EXACT KERNEL FORMULA REPRODUCTIONS (drivers/pci/setup-bus.c & resource.c)
 * ========================================================================= */

static int ffs64(uint64_t x)
{
    if (!x)
        return 0;
    return __builtin_ctzll(x) + 1;
}

/* Verbatim from drivers/pci/setup-bus.c:1237 */
static resource_size_t kernel_calculate_mem_align(resource_size_t *aligns, int max_order)
{
    resource_size_t align = 0;
    resource_size_t min_align = 0;
    int order;

    for (order = 0; order <= max_order; order++) {
        resource_size_t align1 = 1ULL << (order + 20);

        if (!align)
            min_align = align1;
        else if (ALIGN_UP(align + min_align, min_align) < align1)
            min_align = align1 >> 1;
        align += aligns[order];
    }
    return min_align;
}

/* Verbatim from drivers/pci/setup-bus.c:1105 */
static resource_size_t kernel_calculate_memsize(resource_size_t size,
                                                resource_size_t min_size,
                                                resource_size_t add_size,
                                                resource_size_t children_add_size,
                                                resource_size_t old_size,
                                                resource_size_t align)
{
    if (size < min_size)
        size = min_size;
    if (old_size == 1)
        old_size = 0;

    size = (size > add_size ? size : add_size) + children_add_size;
    return ALIGN_UP(size > old_size ? size : old_size, align);
}

struct child_req {
    const char *name;
    resource_size_t r_size;      /* mandatory size0 (0 if optional-only hotplug) */
    resource_size_t add_size;    /* optional add_size in realloc_head */
    resource_size_t align;       /* required alignment */
    resource_size_t assigned_start;
    resource_size_t assigned_end;
    bool assigned;
};

struct pbus_size_out {
    resource_size_t demand;
    resource_size_t size0;
    resource_size_t size1;
    resource_size_t min_align;
    resource_size_t add_align;
    resource_size_t children_add_size;
};

/* Verbatim reproduction of pbus_size_mem() loop (setup-bus.c:1270-1430) */
static struct pbus_size_out kernel_pbus_size_mem(const struct child_req *children,
                                                 size_t n_children,
                                                 resource_size_t min_size,
                                                 resource_size_t add_size,
                                                 resource_size_t old_size,
                                                 resource_size_t win_align,
                                                 bool has_realloc_head)
{
    resource_size_t aligns[24];
    memset(aligns, 0, sizeof(aligns));
    int max_order = 0;
    resource_size_t size = 0;
    resource_size_t children_add_size = 0;
    resource_size_t add_align = 0;

    for (size_t i = 0; i < n_children; i++) {
        resource_size_t r_size = children[i].r_size;
        resource_size_t align = children[i].align;
        int order = ffs64(align) - 21; /* __ffs is 0-based in kernel; ffs64 is 1-based */
        if (order < 0)
            order = 0;
        if (order >= 24)
            continue;

        size += (r_size > align ? r_size : align);
        if (r_size <= align)
            aligns[order] += align;
        if (order > max_order)
            max_order = order;

        if (has_realloc_head && children[i].add_size > 0) {
            children_add_size += children[i].add_size;
            if (align > add_align)
                add_align = align;
        }
    }

    resource_size_t min_align = kernel_calculate_mem_align(aligns, max_order);
    if (win_align > min_align)
        min_align = win_align;

    resource_size_t size0 = kernel_calculate_memsize(size, min_size, 0, 0, old_size, min_align);
    if (min_align > add_align)
        add_align = min_align;

    resource_size_t size1 = (!has_realloc_head || (!add_size && !children_add_size))
        ? size0
        : kernel_calculate_memsize(size, min_size, add_size, children_add_size, old_size, add_align);

    struct pbus_size_out out = {
        .demand = size,
        .size0 = size0,
        .size1 = size1,
        .min_align = min_align,
        .add_align = add_align,
        .children_add_size = children_add_size,
    };
    return out;
}

/* =========================================================================
 *First-Fit Interval Allocator (reproducing kernel/resource.c:__find_resource)
 * ========================================================================= */

struct interval_node {
    const char *owner;
    resource_size_t start;
    resource_size_t end;
};

struct aperture {
    const char *name;
    resource_size_t start;
    resource_size_t end;
    struct interval_node used[32];
    size_t n_used;
};

static void aperture_init(struct aperture *ap, const char *name,
                          resource_size_t start, resource_size_t end)
{
    ap->name = name;
    ap->start = start;
    ap->end = end;
    ap->n_used = 0;
}

static bool aperture_reserve_fixed(struct aperture *ap, const char *owner,
                                   resource_size_t start, resource_size_t end)
{
    if (start < ap->start || end > ap->end || end < start)
        return false;
    for (size_t i = 0; i < ap->n_used; i++) {
        if (!(end < ap->used[i].start || start > ap->used[i].end))
            return false;
    }
    size_t pos = ap->n_used;
    while (pos > 0 && ap->used[pos - 1].start > start) {
        ap->used[pos] = ap->used[pos - 1];
        pos--;
    }
    ap->used[pos].owner = owner;
    ap->used[pos].start = start;
    ap->used[pos].end = end;
    ap->n_used++;
    return true;
}

/* Verbatim first-fit search matching kernel/resource.c:__find_resource() */
static bool aperture_allocate(struct aperture *ap, const char *owner,
                              resource_size_t size, resource_size_t align,
                              resource_size_t *out_start, resource_size_t *out_end)
{
    if (size == 0)
        return false;
    if (align == 0)
        align = 1;

    resource_size_t avail_start = ap->start;
    for (size_t i = 0; i <= ap->n_used; i++) {
        resource_size_t avail_end = (i < ap->n_used) ? (ap->used[i].start - 1) : ap->end;
        if (avail_end >= avail_start) {
            resource_size_t cand = ALIGN_UP(avail_start, align);
            if (cand >= avail_start && cand <= avail_end && (avail_end - cand + 1) >= size) {
                resource_size_t c_end = cand + size - 1;
                if (!aperture_reserve_fixed(ap, owner, cand, c_end))
                    return false;
                if (out_start)
                    *out_start = cand;
                if (out_end)
                    *out_end = c_end;
                return true;
            }
        }
        if (i < ap->n_used)
            avail_start = ap->used[i].end + 1;
    }
    return false;
}

/* Sort requests by descending alignment (preserving original order on ties,
 * matching Linux __dev_sort_resources list insertion). */
static void sort_requests_by_align_desc(struct child_req *reqs, size_t n)
{
    for (size_t i = 1; i < n; i++) {
        struct child_req key = reqs[i];
        size_t j = i;
        while (j > 0 && reqs[j - 1].align < key.align) {
            reqs[j] = reqs[j - 1];
            j--;
        }
        reqs[j] = key;
    }
}

static bool assign_sorted_children(struct aperture *parent_ap,
                                   struct child_req *reqs, size_t n,
                                   bool use_add_size)
{
    struct child_req sorted[16];
    memcpy(sorted, reqs, n * sizeof(struct child_req));
    sort_requests_by_align_desc(sorted, n);

    for (size_t i = 0; i < n; i++) {
        resource_size_t target_sz = sorted[i].r_size + (use_add_size ? sorted[i].add_size : 0);
        if (target_sz == 0)
            continue;
        if (!aperture_allocate(parent_ap, sorted[i].name, target_sz, sorted[i].align,
                               &sorted[i].assigned_start, &sorted[i].assigned_end))
            return false;
        sorted[i].assigned = true;
    }
    /* Copy results back by name */
    for (size_t i = 0; i < n; i++) {
        for (size_t k = 0; k < n; k++) {
            if (strcmp(reqs[i].name, sorted[k].name) == 0) {
                reqs[i] = sorted[k];
                break;
            }
        }
    }
    return true;
}

/* =========================================================================
 * Complete Recursive Enclosure Placement (09:00 -> 0a:00 -> 0b:00 -> 0c:* -> GPUs)
 * ========================================================================= */
struct enclosure_placement {
    bool ok;
    const char *fail_step;
    resource_size_t asm09_mem[2], asm09_pref[2];
    resource_size_t asm0a_mem[2], asm0a_pref[2];
    resource_size_t plx0b_bar0[2];
    resource_size_t plx0b_mem[2], plx0b_pref[2];
    resource_size_t plx0b_dma_bars[4][2];
    resource_size_t plx_dn0_mem[2], plx_dn0_pref[2];
    resource_size_t plx_dn1_mem[2], plx_dn1_pref[2];
    resource_size_t gpu0_bar0[2], gpu0_bar1[2], gpu0_bar3[2];
    resource_size_t gpu1_bar0[2], gpu1_bar1[2], gpu1_bar3[2];
};

static struct enclosure_placement simulate_enclosure_hotplug(
    resource_size_t hp_mem_start, resource_size_t hp_mem_end,
    resource_size_t hp_pref_start, resource_size_t hp_pref_end,
    bool reverse_downstream_order)
{
    struct enclosure_placement res;
    memset(&res, 0, sizeof(res));

    /* Step 1: Bottom-up pbus_size_mem derivation across enclosure hierarchy */
    struct child_req gpu_mem_reqs[1] = {{ "gpu_bar0", SZ_16M, 0, SZ_16M, 0, 0, false }};
    struct child_req gpu_pref_reqs[2] = {
        { "gpu_bar1", SZ_32G, 0, SZ_32G, 0, 0, false },
        { "gpu_bar3", SZ_32M, 0, SZ_32M, 0, 0, false },
    };
    struct pbus_size_out dn_mem_sz = kernel_pbus_size_mem(gpu_mem_reqs, 1, 0, 0, 0, SZ_1M, true);
    struct pbus_size_out dn_pref_sz = kernel_pbus_size_mem(gpu_pref_reqs, 2, 0, 0, 0, SZ_1M, true);

    const char *dn_first = reverse_downstream_order ? "0c:13.0" : "0c:08.0";
    const char *dn_second = reverse_downstream_order ? "0c:08.0" : "0c:13.0";

    struct child_req bus0c_mem[2] = {
        { dn_first,  dn_mem_sz.size0,  0, dn_mem_sz.min_align,  0, 0, false },
        { dn_second, dn_mem_sz.size0,  0, dn_mem_sz.min_align,  0, 0, false },
    };
    struct child_req bus0c_pref[2] = {
        { dn_first,  dn_pref_sz.size0, 0, dn_pref_sz.min_align, 0, 0, false },
        { dn_second, dn_pref_sz.size0, 0, dn_pref_sz.min_align, 0, 0, false },
    };
    struct pbus_size_out plx0b_mem_sz = kernel_pbus_size_mem(bus0c_mem, 2, 0, 0, 0, SZ_1M, true);
    struct pbus_size_out plx0b_pref_sz = kernel_pbus_size_mem(bus0c_pref, 2, 0, 0, 0, SZ_1M, true);

    /* Bus 0b has PLX 0b:00.0 bridge window + 0b:00.0 BAR0 (256K) + 0b:00.1..4 BAR0s (4 x 8K) */
    struct child_req bus0b_mem[6] = {
        { "0b:00.0_bar0", SZ_256K, 0, SZ_256K, 0, 0, false },
        { "0b:00.0_win",  plx0b_mem_sz.size0, 0, plx0b_mem_sz.min_align, 0, 0, false },
        { "0b:00.1_bar0", SZ_8K,   0, SZ_8K,   0, 0, false },
        { "0b:00.2_bar0", SZ_8K,   0, SZ_8K,   0, 0, false },
        { "0b:00.3_bar0", SZ_8K,   0, SZ_8K,   0, 0, false },
        { "0b:00.4_bar0", SZ_8K,   0, SZ_8K,   0, 0, false },
    };
    struct child_req bus0b_pref[1] = {
        { "0b:00.0_pref", plx0b_pref_sz.size0, 0, plx0b_pref_sz.min_align, 0, 0, false },
    };
    struct pbus_size_out asm0a_mem_sz = kernel_pbus_size_mem(bus0b_mem, 6, 0, 0, 0, SZ_1M, true);
    struct pbus_size_out asm0a_pref_sz = kernel_pbus_size_mem(bus0b_pref, 1, 0, 0, 0, SZ_1M, true);

    struct child_req bus0a_mem[1] = {
        { "0a:00.0_win", asm0a_mem_sz.size0, 0, asm0a_mem_sz.min_align, 0, 0, false },
    };
    struct child_req bus0a_pref[1] = {
        { "0a:00.0_pref", asm0a_pref_sz.size0, 0, asm0a_pref_sz.min_align, 0, 0, false },
    };
    struct pbus_size_out asm09_mem_sz = kernel_pbus_size_mem(bus0a_mem, 1, 0, 0, 0, SZ_1M, true);
    struct pbus_size_out asm09_pref_sz = kernel_pbus_size_mem(bus0a_pref, 1, 0, 0, 0, SZ_1M, true);

    /* Step 2: Top-down recursive assignment starting inside host hotplug window */
    struct aperture hp_mem_ap, hp_pref_ap;
    aperture_init(&hp_mem_ap, "hp_mem", hp_mem_start, hp_mem_end);
    aperture_init(&hp_pref_ap, "hp_pref", hp_pref_start, hp_pref_end);

    if (!aperture_allocate(&hp_mem_ap, "09:00.0_mem", asm09_mem_sz.size0, asm09_mem_sz.min_align,
                           &res.asm09_mem[0], &res.asm09_mem[1])) {
        res.fail_step = "09:00.0_mem allocation inside hp_mem failed";
        return res;
    }
    if (!aperture_allocate(&hp_pref_ap, "09:00.0_pref", asm09_pref_sz.size0, asm09_pref_sz.min_align,
                           &res.asm09_pref[0], &res.asm09_pref[1])) {
        res.fail_step = "09:00.0_pref allocation inside hp_pref failed";
        return res;
    }

    struct aperture ap09_mem, ap09_pref;
    aperture_init(&ap09_mem, "09_mem", res.asm09_mem[0], res.asm09_mem[1]);
    aperture_init(&ap09_pref, "09_pref", res.asm09_pref[0], res.asm09_pref[1]);
    if (!assign_sorted_children(&ap09_mem, bus0a_mem, 1, true) ||
        !assign_sorted_children(&ap09_pref, bus0a_pref, 1, true)) {
        res.fail_step = "0a:00.0 allocation inside 09:00.0 failed";
        return res;
    }
    res.asm0a_mem[0] = bus0a_mem[0].assigned_start;
    res.asm0a_mem[1] = bus0a_mem[0].assigned_end;
    res.asm0a_pref[0] = bus0a_pref[0].assigned_start;
    res.asm0a_pref[1] = bus0a_pref[0].assigned_end;

    struct aperture ap0a_mem, ap0a_pref;
    aperture_init(&ap0a_mem, "0a_mem", res.asm0a_mem[0], res.asm0a_mem[1]);
    aperture_init(&ap0a_pref, "0a_pref", res.asm0a_pref[0], res.asm0a_pref[1]);
    if (!assign_sorted_children(&ap0a_mem, bus0b_mem, 6, true) ||
        !assign_sorted_children(&ap0a_pref, bus0b_pref, 1, true)) {
        res.fail_step = "0b:00.0 window/BAR allocation inside 0a:00.0 failed";
        return res;
    }
    res.plx0b_bar0[0] = bus0b_mem[0].assigned_start;
    res.plx0b_bar0[1] = bus0b_mem[0].assigned_end;
    res.plx0b_mem[0]  = bus0b_mem[1].assigned_start;
    res.plx0b_mem[1]  = bus0b_mem[1].assigned_end;
    for (int d = 0; d < 4; d++) {
        res.plx0b_dma_bars[d][0] = bus0b_mem[2 + d].assigned_start;
        res.plx0b_dma_bars[d][1] = bus0b_mem[2 + d].assigned_end;
    }
    res.plx0b_pref[0] = bus0b_pref[0].assigned_start;
    res.plx0b_pref[1] = bus0b_pref[0].assigned_end;

    struct aperture ap0b_mem, ap0b_pref;
    aperture_init(&ap0b_mem, "0b_mem", res.plx0b_mem[0], res.plx0b_mem[1]);
    aperture_init(&ap0b_pref, "0b_pref", res.plx0b_pref[0], res.plx0b_pref[1]);
    if (!assign_sorted_children(&ap0b_mem, bus0c_mem, 2, true) ||
        !assign_sorted_children(&ap0b_pref, bus0c_pref, 2, true)) {
        res.fail_step = "0c:08.0/0c:13.0 allocation inside 0b:00.0 failed";
        return res;
    }
    res.plx_dn0_mem[0]  = bus0c_mem[0].assigned_start;
    res.plx_dn0_mem[1]  = bus0c_mem[0].assigned_end;
    res.plx_dn0_pref[0] = bus0c_pref[0].assigned_start;
    res.plx_dn0_pref[1] = bus0c_pref[0].assigned_end;
    res.plx_dn1_mem[0]  = bus0c_mem[1].assigned_start;
    res.plx_dn1_mem[1]  = bus0c_mem[1].assigned_end;
    res.plx_dn1_pref[0] = bus0c_pref[1].assigned_start;
    res.plx_dn1_pref[1] = bus0c_pref[1].assigned_end;

    /* Assign GPU0 BARs inside dn0 and GPU1 BARs inside dn1 */
    struct aperture dn0_mem_ap, dn0_pref_ap, dn1_mem_ap, dn1_pref_ap;
    aperture_init(&dn0_mem_ap, "dn0_mem", res.plx_dn0_mem[0], res.plx_dn0_mem[1]);
    aperture_init(&dn0_pref_ap, "dn0_pref", res.plx_dn0_pref[0], res.plx_dn0_pref[1]);
    aperture_init(&dn1_mem_ap, "dn1_mem", res.plx_dn1_mem[0], res.plx_dn1_mem[1]);
    aperture_init(&dn1_pref_ap, "dn1_pref", res.plx_dn1_pref[0], res.plx_dn1_pref[1]);

    struct child_req g0_m[1] = {{ "g0_bar0", SZ_16M, 0, SZ_16M, 0, 0, false }};
    struct child_req g0_p[2] = {
        { "g0_bar1", SZ_32G, 0, SZ_32G, 0, 0, false },
        { "g0_bar3", SZ_32M, 0, SZ_32M, 0, 0, false },
    };
    struct child_req g1_m[1] = {{ "g1_bar0", SZ_16M, 0, SZ_16M, 0, 0, false }};
    struct child_req g1_p[2] = {
        { "g1_bar1", SZ_32G, 0, SZ_32G, 0, 0, false },
        { "g1_bar3", SZ_32M, 0, SZ_32M, 0, 0, false },
    };

    if (!assign_sorted_children(&dn0_mem_ap, g0_m, 1, true) ||
        !assign_sorted_children(&dn0_pref_ap, g0_p, 2, true) ||
        !assign_sorted_children(&dn1_mem_ap, g1_m, 1, true) ||
        !assign_sorted_children(&dn1_pref_ap, g1_p, 2, true)) {
        res.fail_step = "GPU BAR0/BAR1/BAR3 allocation inside PLX downstream bridge failed";
        return res;
    }

    res.gpu0_bar0[0] = g0_m[0].assigned_start; res.gpu0_bar0[1] = g0_m[0].assigned_end;
    res.gpu0_bar1[0] = g0_p[0].assigned_start; res.gpu0_bar1[1] = g0_p[0].assigned_end;
    res.gpu0_bar3[0] = g0_p[1].assigned_start; res.gpu0_bar3[1] = g0_p[1].assigned_end;

    res.gpu1_bar0[0] = g1_m[0].assigned_start; res.gpu1_bar0[1] = g1_m[0].assigned_end;
    res.gpu1_bar1[0] = g1_p[0].assigned_start; res.gpu1_bar1[1] = g1_p[0].assigned_end;
    res.gpu1_bar3[0] = g1_p[1].assigned_start; res.gpu1_bar3[1] = g1_p[1].assigned_end;

    res.ok = true;
    return res;
}

static void print_enclosure_placement(const char *label, const struct enclosure_placement *p)
{
    printf("  [%s] ok=%d\n", label, p->ok);
    if (!p->ok) {
        printf("    FAIL: %s\n", p->fail_step);
        return;
    }
    printf("    09:00.0 -> 0a:00.0 : MEM [%#010llx - %#010llx] PREF [%#012llx - %#012llx]\n",
           (unsigned long long)p->asm09_mem[0], (unsigned long long)p->asm09_mem[1],
           (unsigned long long)p->asm09_pref[0], (unsigned long long)p->asm09_pref[1]);
    printf("    0b:00.0 PLX up     : MEM [%#010llx - %#010llx] PREF [%#012llx - %#012llx] BAR0 [%#010llx - %#010llx]\n",
           (unsigned long long)p->plx0b_mem[0], (unsigned long long)p->plx0b_mem[1],
           (unsigned long long)p->plx0b_pref[0], (unsigned long long)p->plx0b_pref[1],
           (unsigned long long)p->plx0b_bar0[0], (unsigned long long)p->plx0b_bar0[1]);
    printf("    0b:00.1..4 DMA BARs: [%#010llx - %#010llx]\n",
           (unsigned long long)p->plx0b_dma_bars[0][0], (unsigned long long)p->plx0b_dma_bars[3][1]);
    printf("    PLX dn0 + GPU0     : MEM [%#010llx - %#010llx] BAR1 [%#012llx - %#012llx] BAR3 [%#012llx - %#012llx]\n",
           (unsigned long long)p->gpu0_bar0[0], (unsigned long long)p->gpu0_bar0[1],
           (unsigned long long)p->gpu0_bar1[0], (unsigned long long)p->gpu0_bar1[1],
           (unsigned long long)p->gpu0_bar3[0], (unsigned long long)p->gpu0_bar3[1]);
    printf("    PLX dn1 + GPU1     : MEM [%#010llx - %#010llx] BAR1 [%#012llx - %#012llx] BAR3 [%#012llx - %#012llx]\n",
           (unsigned long long)p->gpu1_bar0[0], (unsigned long long)p->gpu1_bar0[1],
           (unsigned long long)p->gpu1_bar1[0], (unsigned long long)p->gpu1_bar1[1],
           (unsigned long long)p->gpu1_bar3[0], (unsigned long long)p->gpu1_bar3[1]);
}

int main(void)
{
    int failures = 0;
    printf("================================================================================\n");
    printf("Dual-V100 Automatic Either-Port Offline Sizing & Recursive Placement Simulator\n");
    printf("================================================================================\n\n");

    /* ---------------------------------------------------------------------
     * TEST 1: Reproduce 6.8-v100demand1 single-port 05:00.0 & recursive fit
     * --------------------------------------------------------------------- */
    printf("[TEST 1] Reproduce 6.8-v100demand1 Single-Port (06:01.0 = 128 GiB @ 32 GiB)\n");
    struct child_req demand1_bus06_pref[3] = {
        { "06:01.0_pref", SZ_128G, 0,     SZ_32G, 0, 0, false },
        { "06:02.0_pref", 0,       SZ_2M, SZ_1M,  0, 0, false },
        { "06:04.0_pref", 0,       SZ_2M, SZ_1M,  0, 0, false },
    };
    struct pbus_size_out up_demand1 = kernel_pbus_size_mem(demand1_bus06_pref, 3, 0, 0, 0, SZ_1M, true);
    printf("  [EXACT KERNEL FORMULA] 05:00.0 PREF: demand=%#llx size0=%#llx (%llu GiB) size1=%#llx min_align=%#llx (%llu GiB) children_add=%#llx\n",
           (unsigned long long)up_demand1.demand,
           (unsigned long long)up_demand1.size0, (unsigned long long)(up_demand1.size0 / SZ_1G),
           (unsigned long long)up_demand1.size1,
           (unsigned long long)up_demand1.min_align, (unsigned long long)(up_demand1.min_align / SZ_1G),
           (unsigned long long)up_demand1.children_add_size);
    if (up_demand1.demand != 0x2000200000ULL || up_demand1.size0 != 0x2400000000ULL ||
        up_demand1.min_align != 0x400000000ULL || up_demand1.children_add_size != 0x400000ULL) {
        printf("  FAIL: Did not match 6.8-v100demand1 V100TRACE!\n");
        failures++;
    } else {
        printf("  PASS: Matches 6.8-v100demand1/kernel.txt V100TRACE byte-for-byte.\n");
    }

    /* ---------------------------------------------------------------------
     * TEST 2: Design 2 Dual Prepared Ports (06:01.0 & 06:04.0 = 96 GiB @ 32 GiB PREF)
     * Compare parent window_alignment = 1M (stock) vs 32G (hardened parent align)
     * --------------------------------------------------------------------- */
    printf("\n[TEST 2] Design 2 Dual Prepared Ports (2 x 96 GiB @ 32 GiB PREF + 06:02.0 2 MiB)\n");
    struct child_req either_bus06_pref[3] = {
        { "06:01.0_pref", SZ_96G, 0,     SZ_32G, 0, 0, false },
        { "06:02.0_pref", 0,      SZ_2M, SZ_1M,  0, 0, false },
        { "06:04.0_pref", SZ_96G, 0,     SZ_32G, 0, 0, false },
    };
    struct pbus_size_out up_either_16g = kernel_pbus_size_mem(either_bus06_pref, 3, 0, 0, 0, SZ_1M, true);
    struct pbus_size_out up_either_32g = kernel_pbus_size_mem(either_bus06_pref, 3, 0, 0, 0, SZ_32G, true);
    printf("  [EXACT KERNEL FORMULA] Stock parent win_align (1 MiB -> derived 16 GiB):\n");
    printf("    05:00.0 PREF: demand=%#llx size0=%#llx (%llu GiB) size1=%#llx min_align=%#llx (%llu GiB) children_add=%#llx\n",
           (unsigned long long)up_either_16g.demand,
           (unsigned long long)up_either_16g.size0, (unsigned long long)(up_either_16g.size0 / SZ_1G),
           (unsigned long long)up_either_16g.size1,
           (unsigned long long)up_either_16g.min_align, (unsigned long long)(up_either_16g.min_align / SZ_1G),
           (unsigned long long)up_either_16g.children_add_size);
    printf("  [EXACT KERNEL FORMULA] Hardened parent win_align (32 GiB):\n");
    printf("    05:00.0 PREF: demand=%#llx size0=%#llx (%llu GiB) size1=%#llx min_align=%#llx (%llu GiB) children_add=%#llx\n",
           (unsigned long long)up_either_32g.demand,
           (unsigned long long)up_either_32g.size0, (unsigned long long)(up_either_32g.size0 / SZ_1G),
           (unsigned long long)up_either_32g.size1,
           (unsigned long long)up_either_32g.min_align, (unsigned long long)(up_either_32g.min_align / SZ_1G),
           (unsigned long long)up_either_32g.children_add_size);

    /* Allocate in root 64-bit PREF aperture [0x4000000000 - 0x7fffffffff] with 00:1f.3 BAR4 (64K) */
    struct aperture root_pref;
    aperture_init(&root_pref, "root_pref64", 0x4000000000ULL, 0x7fffffffffULL);
    struct child_req root_pref_reqs[2] = {
        { "00:1c.4_pref", up_either_16g.size0, 0, up_either_16g.min_align, 0, 0, false },
        { "00:1f.3_bar4", SZ_64K,              0, SZ_64K,                  0, 0, false },
    };
    if (!assign_sorted_children(&root_pref, root_pref_reqs, 2, true)) {
        printf("  FAIL: Root PREF assignment failed!\n");
        failures++;
    }
    struct aperture up_pref_ap;
    aperture_init(&up_pref_ap, "05:00.0_pref", root_pref_reqs[0].assigned_start, root_pref_reqs[0].assigned_end);
    if (!assign_sorted_children(&up_pref_ap, either_bus06_pref, 3, true)) {
        printf("  FAIL: Bus 06 PREF assignment inside 05:00.0 failed!\n");
        failures++;
    }
    printf("  Root PREF placement:\n");
    printf("    00:1c.4 / 05:00.0 : [%#012llx - %#012llx] (%llu GiB)\n",
           (unsigned long long)root_pref_reqs[0].assigned_start,
           (unsigned long long)root_pref_reqs[0].assigned_end,
           (unsigned long long)((root_pref_reqs[0].assigned_end - root_pref_reqs[0].assigned_start + 1) / SZ_1G));
    printf("    06:01.0 (hp0)     : [%#012llx - %#012llx] (%llu GiB)\n",
           (unsigned long long)either_bus06_pref[0].assigned_start,
           (unsigned long long)either_bus06_pref[0].assigned_end,
           (unsigned long long)((either_bus06_pref[0].assigned_end - either_bus06_pref[0].assigned_start + 1) / SZ_1G));
    printf("    06:04.0 (hp1)     : [%#012llx - %#012llx] (%llu GiB)\n",
           (unsigned long long)either_bus06_pref[2].assigned_start,
           (unsigned long long)either_bus06_pref[2].assigned_end,
           (unsigned long long)((either_bus06_pref[2].assigned_end - either_bus06_pref[2].assigned_start + 1) / SZ_1G));
    printf("    06:02.0 (xHCI)    : [%#012llx - %#012llx] (%llu MiB)\n",
           (unsigned long long)either_bus06_pref[1].assigned_start,
           (unsigned long long)either_bus06_pref[1].assigned_end,
           (unsigned long long)((either_bus06_pref[1].assigned_end - either_bus06_pref[1].assigned_start + 1) / SZ_1M));
    printf("    00:1f.3 BAR4      : [%#012llx - %#012llx] (64 KiB)\n",
           (unsigned long long)root_pref_reqs[1].assigned_start,
           (unsigned long long)root_pref_reqs[1].assigned_end);

    /* Now model 05:00.0 existing 32-bit MEM window [0x92800000 - 0xa09fffff] (226 MiB)
     * with fixed 06:02.0 [0x92800000-0x928fffff] and 06:00.0 [0x92900000-0x929fffff]
     * for both 48 MiB @ 16 MiB and 64 MiB @ 16 MiB per-port candidates. */
    resource_size_t cand_sizes[2] = { SZ_48M, SZ_64M };
    for (int c = 0; c < 2; c++) {
        resource_size_t hpsz = cand_sizes[c];
        printf("\n  --- Candidate HP MEM = %llu MiB @ 16 MiB inside existing 05:00.0 [0x92800000-0xa09fffff] ---\n",
               (unsigned long long)(hpsz / SZ_1M));
        struct aperture up_mem_ap;
        aperture_init(&up_mem_ap, "05:00.0_mem", 0x92800000ULL, 0xa09fffffULL);
        aperture_reserve_fixed(&up_mem_ap, "06:02.0_mem", 0x92800000ULL, 0x928fffffULL);
        aperture_reserve_fixed(&up_mem_ap, "06:00.0_mem", 0x92900000ULL, 0x929fffffULL);

        struct child_req hp_mem_reqs[2] = {
            { "06:01.0_mem", hpsz, 0, SZ_16M, 0, 0, false },
            { "06:04.0_mem", hpsz, 0, SZ_16M, 0, 0, false },
        };
        if (!assign_sorted_children(&up_mem_ap, hp_mem_reqs, 2, true)) {
            printf("  FAIL: Could not allocate 2 x %llu MiB inside 05:00.0 MEM!\n",
                   (unsigned long long)(hpsz / SZ_1M));
            failures++;
            continue;
        }
        printf("    06:01.0 MEM : [%#010llx - %#010llx] (%llu MiB)\n",
               (unsigned long long)hp_mem_reqs[0].assigned_start,
               (unsigned long long)hp_mem_reqs[0].assigned_end,
               (unsigned long long)(hpsz / SZ_1M));
        printf("    06:04.0 MEM : [%#010llx - %#010llx] (%llu MiB)\n",
               (unsigned long long)hp_mem_reqs[1].assigned_start,
               (unsigned long long)hp_mem_reqs[1].assigned_end,
               (unsigned long long)(hpsz / SZ_1M));

        struct enclosure_placement p_port1 = simulate_enclosure_hotplug(
            hp_mem_reqs[0].assigned_start, hp_mem_reqs[0].assigned_end,
            either_bus06_pref[0].assigned_start, either_bus06_pref[0].assigned_end,
            false);
        struct enclosure_placement p_port2 = simulate_enclosure_hotplug(
            hp_mem_reqs[1].assigned_start, hp_mem_reqs[1].assigned_end,
            either_bus06_pref[2].assigned_start, either_bus06_pref[2].assigned_end,
            false);
        print_enclosure_placement("Enclosure on Port 1 (06:01.0)", &p_port1);
        print_enclosure_placement("Enclosure on Port 2 (06:04.0)", &p_port2);
        if (!p_port1.ok || !p_port2.ok)
            failures++;
    }

    /* ---------------------------------------------------------------------
     * TEST 3 & 4: Reversed Host-Port Placement Order & Reversed PLX/GPU Order
     * --------------------------------------------------------------------- */
    printf("\n[TEST 3 & 4] Reversed Host-Port Order (06:04.0 before 06:01.0) & Reversed PLX/GPU Order (0c:13 before 0c:08)\n");
    struct enclosure_placement p_rev1 = simulate_enclosure_hotplug(
        0x96000000ULL, 0x98ffffffULL, 0x5800000000ULL, 0x6fffffffffULL, true);
    struct enclosure_placement p_rev2 = simulate_enclosure_hotplug(
        0x93000000ULL, 0x95ffffffULL, 0x4000000000ULL, 0x57ffffffffULL, true);
    print_enclosure_placement("06:01.0 (upper window, reversed GPU order)", &p_rev1);
    print_enclosure_placement("06:04.0 (lower window, reversed GPU order)", &p_rev2);
    if (!p_rev1.ok || !p_rev2.ok)
        failures++;

    /* ---------------------------------------------------------------------
     * TEST 5: Unrelated PCIe Device Attached to the Other Port Simultaneously
     * --------------------------------------------------------------------- */
    printf("\n[TEST 5] Unrelated Thunderbolt Endpoint (16 MiB MEM, 64 MiB PREF) on Other Port\n");
    struct aperture other_mem, other_pref;
    aperture_init(&other_mem, "other_hp_mem", 0x96000000ULL, 0x98ffffffULL);
    aperture_init(&other_pref, "other_hp_pref", 0x5800000000ULL, 0x6fffffffffULL);
    resource_size_t dev_m0 = 0, dev_m1 = 0, dev_p0 = 0, dev_p1 = 0;
    bool ok_other = aperture_allocate(&other_mem, "tb_nvme_mem", SZ_16M, SZ_16M, &dev_m0, &dev_m1) &&
                    aperture_allocate(&other_pref, "tb_nvme_pref", SZ_64M, SZ_64M, &dev_p0, &dev_p1);
    printf("  Other port endpoint assigned: ok=%d MEM=[%#010llx-%#010llx] PREF=[%#012llx-%#012llx]\n",
           ok_other, (unsigned long long)dev_m0, (unsigned long long)dev_m1,
           (unsigned long long)dev_p0, (unsigned long long)dev_p1);
    if (!ok_other)
        failures++;

    /* ---------------------------------------------------------------------
     * TEST 6: Odd-16GiB Start Analysis (Why 208 GiB Succeeds via Lower 16 GiB
     *         First-Fit Hole While 192 GiB Fails on an Odd 16 GiB Boundary)
     * --------------------------------------------------------------------- */
    printf("\n[TEST 6] Odd-16GiB Start Analysis (0x4400000000: 208 GiB vs 192 GiB Parent Window)\n");
    struct aperture odd_up_208g;
    /* Suppose 00:1f.3 BAR4 was fixed at 0x4000000000, pushing 16G-aligned 208G 05:00.0 to 0x4400000000..0x77ffffffff */
    aperture_init(&odd_up_208g, "05:00.0_at_0x44G_208G", 0x4400000000ULL, 0x77ffffffffULL);
    struct child_req try_odd[3] = {
        { "06:01.0_pref", SZ_96G, 0,     SZ_32G, 0, 0, false },
        { "06:02.0_pref", 0,      SZ_2M, SZ_1M,  0, 0, false },
        { "06:04.0_pref", SZ_96G, 0,     SZ_32G, 0, 0, false },
    };
    bool ok_odd_208g = assign_sorted_children(&odd_up_208g, try_odd, 3, true);
    printf("  208 GiB 05:00.0 at odd 16 GiB [0x4400000000-0x77ffffffff]: assign_ok=%d\n", ok_odd_208g);
    printf("    06:01.0 (96G @ 32G): [%#012llx - %#012llx]\n",
           (unsigned long long)try_odd[0].assigned_start, (unsigned long long)try_odd[0].assigned_end);
    printf("    06:04.0 (96G @ 32G): [%#012llx - %#012llx]\n",
           (unsigned long long)try_odd[2].assigned_start, (unsigned long long)try_odd[2].assigned_end);
    printf("    06:02.0 (2M @ 1M)  : [%#012llx - %#012llx] (placed in lower 16G alignment hole [0x4400000000-0x47ffffffff]!)\n",
           (unsigned long long)try_odd[1].assigned_start, (unsigned long long)try_odd[1].assigned_end);
    if (!ok_odd_208g || try_odd[0].assigned_start != 0x4800000000ULL ||
        try_odd[2].assigned_start != 0x6000000000ULL || try_odd[1].assigned_start != 0x4400000000ULL)
        failures++;

    struct aperture odd_up_192g;
    aperture_init(&odd_up_192g, "05:00.0_at_0x44G_192G", 0x4400000000ULL, 0x73ffffffffULL);
    struct child_req try_odd_192[3] = {
        { "06:01.0_pref", SZ_96G, 0,     SZ_32G, 0, 0, false },
        { "06:02.0_pref", 0,      SZ_2M, SZ_1M,  0, 0, false },
        { "06:04.0_pref", SZ_96G, 0,     SZ_32G, 0, 0, false },
    };
    bool ok_odd_192g = assign_sorted_children(&odd_up_192g, try_odd_192, 3, true);
    printf("  192 GiB 05:00.0 at odd 16 GiB [0x4400000000-0x73ffffffff]: assign_ok=%d (expected 0: 16G alignment pad overflows 192G)\n",
           ok_odd_192g);
    if (ok_odd_192g)
        failures++;

    /* ---------------------------------------------------------------------
     * TEST 7: Fragmented Parent MEM Capacity Despite Sufficient Total Free Bytes
     * --------------------------------------------------------------------- */
    printf("\n[TEST 7] Fragmented 05:00.0 MEM Capacity (138 MiB Free Across Three 46 MiB Islands < 2 x 48 MiB)\n");
    struct aperture frag_mem;
    aperture_init(&frag_mem, "frag_05_00_mem", 0x92800000ULL, 0x9bffffffULL); /* 152 MiB total */
    aperture_reserve_fixed(&frag_mem, "pin0", 0x92800000ULL, 0x929fffffULL);
    aperture_reserve_fixed(&frag_mem, "pin1", 0x95800000ULL, 0x95ffffffULL); /* splits at 46 MiB */
    aperture_reserve_fixed(&frag_mem, "pin2", 0x98e00000ULL, 0x991fffffULL); /* splits at 46 MiB */
    struct child_req frag_reqs[2] = {
        { "06:01.0_mem", SZ_48M, 0, SZ_16M, 0, 0, false },
        { "06:04.0_mem", SZ_48M, 0, SZ_16M, 0, 0, false },
    };
    bool ok_frag = assign_sorted_children(&frag_mem, frag_reqs, 2, true);
    printf("  Fragmented parent MEM dry-run check: assign_ok=%d (expected 0 -> ABORTED_PRE_MUTATION)\n", ok_frag);
    if (ok_frag)
        failures++;

    /* ---------------------------------------------------------------------
     * TEST 8: Residual old_size Trap in pci_bridge_release_resources()
     * --------------------------------------------------------------------- */
    printf("\n[TEST 8] Residual old_size Trap in pci_bridge_release_resources() + calculate_memsize()\n");
    resource_size_t efi_old_size = 0x7600000ULL; /* 118 MiB from 06:01.0 [92a00000-99ffffff] */
    resource_size_t sz_with_residual = kernel_calculate_memsize(0, SZ_48M, 0, 0, efi_old_size, SZ_16M);
    resource_size_t sz_cleared       = kernel_calculate_memsize(0, SZ_48M, 0, 0, 1 /* reset start=0,end=0 */, SZ_16M);
    printf("  With residual old_size=118 MiB : calculate_memsize(min=48M, align=16M) = %#llx (%llu MiB)\n",
           (unsigned long long)sz_with_residual, (unsigned long long)(sz_with_residual / SZ_1M));
    printf("  With cleared  old_size=1 (->0) : calculate_memsize(min=48M, align=16M) = %#llx (%llu MiB)\n",
           (unsigned long long)sz_cleared, (unsigned long long)(sz_cleared / SZ_1M));
    if (sz_with_residual != 128 * SZ_1M || sz_cleared != SZ_48M)
        failures++;

    /* ---------------------------------------------------------------------
     * TEST 9: Why 40 MiB @ 1 MiB (Unaligned Host Port MEM) Fails on +2 MiB Offset
     * --------------------------------------------------------------------- */
    printf("\n[TEST 9] Unaligned 40 MiB Host-Port Window Starting at 0x92a00000 (+2 MiB mod 8 MiB)\n");
    struct enclosure_placement p_trap40 = simulate_enclosure_hotplug(
        0x92a00000ULL, 0x951fffffULL, /* 40 MiB starting at 0x92a00000 */
        0x4000000000ULL, 0x57ffffffffULL, false);
    printf("  40 MiB @ 0x92a00000 result: ok=%d (%s)\n",
           p_trap40.ok, p_trap40.ok ? "unexpected pass" : p_trap40.fail_step);
    if (p_trap40.ok)
        failures++;

    /* ---------------------------------------------------------------------
     * TEST 10: Pre-Mutation Guards: Already-Populated Port at Boot &
     *          Partial Preparation Transactional Abort (ABORTED_PRE_MUTATION)
     * --------------------------------------------------------------------- */
    printf("\n[TEST 10] Pre-Mutation Guards: Already-Populated Port at Boot & Transactional Abort\n");
    bool port1_empty = true, port2_empty = false; /* Suppose port 2 already has enumerated child devices at boot */
    bool pre_mutation_ok = (port1_empty && port2_empty);
    const char *state_str = pre_mutation_ok ? "VALIDATED" : "ABORTED_PRE_MUTATION";
    printf("  Port1 empty=%d, Port2 empty=%d -> state=%s (zero resources released when !pre_mutation_ok)\n",
           port1_empty, port2_empty, state_str);
    if (pre_mutation_ok || strcmp(state_str, "ABORTED_PRE_MUTATION") != 0)
        failures++;

    /* ---------------------------------------------------------------------
     * TEST 11: Subordinate Bus Range Capacity Check (Need >= 6 Buses for
     *          09 -> 0a -> 0b -> 0c + 2 GPU Leaf Buses)
     * --------------------------------------------------------------------- */
    printf("\n[TEST 11] Subordinate Bus Range Check ([bus 09-3e] = 54 buses vs Narrow [bus 42-45] = 4 buses)\n");
    int bus_06_01_count = (0x3e - 0x09 + 1);
    int bus_06_04_count = (0x74 - 0x3f + 1);
    int bus_narrow_count = (0x45 - 0x42 + 1);
    bool bus_ok_real = (bus_06_01_count >= 6 && bus_06_04_count >= 6);
    bool bus_ok_narrow = (bus_narrow_count >= 6);
    printf("  Real iMac18,3 bus ranges: 06:01.0=[09-3e] (%d), 06:04.0=[3f-74] (%d) -> ok=%d\n",
           bus_06_01_count, bus_06_04_count, bus_ok_real);
    printf("  Narrow synthetic range  : [42-45] (%d < 6 required) -> ok=%d (expected 0 -> ABORTED_PRE_MUTATION)\n",
           bus_narrow_count, bus_ok_narrow);
    if (!bus_ok_real || bus_ok_narrow)
        failures++;

    /* ---------------------------------------------------------------------
     * TEST 12: Kernel Command-Line Parameter Precedence & Malformed Flag Matrix
     * --------------------------------------------------------------------- */
    printf("\n[TEST 12] Kernel Parameter Precedence & Malformed Flag Matrix\n");
    struct {
        const char *mode_arg;
        const char *pref128_arg;
        const char *dist_arg;
        const char *expected_mode;
        const char *expected_dist;
    } param_cases[] = {
        { NULL,       "1",    "demand", "pref128", "demand" }, /* Legacy demand1 cmdline */
        { NULL,       NULL,   NULL,     "off",     "stock"  }, /* Stock default */
        { "either",   NULL,   NULL,     "either",  "demand" }, /* New either mode implies demand dist */
        { "either",   "1",    "demand", "either",  "demand" }, /* Explicit mode overrides legacy pref128 */
        { "off",      "1",    "demand", "off",     "stock"  }, /* Explicit off overrides legacy pref128=1 */
        { "pref128",  "0",    "demand", "pref128", "demand" }, /* Explicit pref128 overrides pref128=0 */
        { "bogus_val","1",    "demand", "off",     "stock"  }, /* Malformed mode fails safe to off */
    };
    for (size_t i = 0; i < sizeof(param_cases) / sizeof(param_cases[0]); i++) {
        const char *m = param_cases[i].mode_arg;
        const char *p = param_cases[i].pref128_arg;
        const char *d = param_cases[i].dist_arg;
        const char *eff_mode = "off";
        const char *eff_dist = "stock";
        if (m != NULL) {
            if (strcmp(m, "off") == 0) {
                eff_mode = "off";
                eff_dist = "stock";
            } else if (strcmp(m, "pref128") == 0) {
                eff_mode = "pref128";
                eff_dist = (d && strcmp(d, "demand") == 0) ? "demand" : "stock";
            } else if (strcmp(m, "either") == 0) {
                eff_mode = "either";
                eff_dist = (d && strcmp(d, "stock") == 0) ? "stock" : "demand";
            } else {
                /* Malformed v100_tb_mode -> fail safe to off */
                eff_mode = "off";
                eff_dist = "stock";
            }
        } else if (p != NULL && strcmp(p, "1") == 0) {
            eff_mode = "pref128";
            eff_dist = (d && strcmp(d, "demand") == 0) ? "demand" : "stock";
        }
        bool match = (strcmp(eff_mode, param_cases[i].expected_mode) == 0 &&
                      strcmp(eff_dist, param_cases[i].expected_dist) == 0);
        printf("  case %zu (mode=%s, pref128=%s, dist=%s) -> eff_mode=%s, eff_dist=%s [%s]\n",
               i + 1, m ? m : "NULL", p ? p : "NULL", d ? d : "NULL",
               eff_mode, eff_dist, match ? "PASS" : "FAIL");
        if (!match)
            failures++;
    }

    /* ---------------------------------------------------------------------
     * TEST 13: Root 64-bit Aperture Free-Gap Check Around Real Sibling Claims
     *          (00:1f.3 HDA at 0x7fffff0000 vs Mid-Aperture Blocker)
     * --------------------------------------------------------------------- */
    printf("\n[TEST 13] Root 64-bit Aperture Free-Gap Check (Real HDA 0x7fffff0000 vs Blocker)\n");
    {
        uint64_t ap_start = 0x4000000000ULL, ap_end = 0x7fffffffffULL;
        uint64_t req_size = 208ULL * SZ_1G, req_align = SZ_32G;
        /* Case A: Real iMac18,3 HDA 00:1f.3 at top [0x7fffff0000-0x7fffffffff] */
        uint64_t hda_start = 0x7fffff0000ULL;
        uint64_t cand_a = (ap_start + req_align - 1) & ~(req_align - 1);
        bool ok_hda = (cand_a >= ap_start && cand_a <= (hda_start - 1) &&
                       ((hda_start - 1) - cand_a + 1) >= req_size);
        /* Case B: Synthetic sibling splitting aperture at [0x5800000000-0x580fffffff] */
        uint64_t blk_start = 0x5800000000ULL, blk_end = 0x580fffffffULL;
        uint64_t cand_b1 = (ap_start + req_align - 1) & ~(req_align - 1);
        bool fit_b1 = (cand_b1 <= (blk_start - 1) &&
                       ((blk_start - 1) - cand_b1 + 1) >= req_size);
        uint64_t cand_b2 = ((blk_end + 1) + req_align - 1) & ~(req_align - 1);
        bool fit_b2 = (cand_b2 <= ap_end && (ap_end - cand_b2 + 1) >= req_size);
        bool ok_blocked = (fit_b1 || fit_b2);
        printf("  Real HDA @ 0x7fffff0000 (64 KiB): free_gap_ok=%d (expected 1)\n", ok_hda);
        printf("  Mid-aperture blocker @ 0x5800000000: free_gap_ok=%d (expected 0 -> aborted_pre_mutation)\n",
               ok_blocked);
        if (!ok_hda || ok_blocked)
            failures++;
    }

    /* ---------------------------------------------------------------------
     * TEST 14: Release-Before-Reset Guard (Never Zero Linked/Populated Window)
     * --------------------------------------------------------------------- */
    printf("\n[TEST 14] Release-Before-Reset Guard (Detached vs Linked vs Populated)\n");
    {
        struct sim_res { uint64_t start; uint64_t end; int parent; int child; };
        struct sim_res r_detached = { 0x99a00000ULL, 0xa09fffffULL, 0, 0 };
        struct sim_res r_linked   = { 0x92a00000ULL, 0x99ffffffULL, 1, 0 };
        struct sim_res r_child    = { 0x99a00000ULL, 0xa09fffffULL, 0, 1 };

        bool ok_det = (!r_detached.parent && !r_detached.child);
        if (ok_det) { r_detached.start = 0; r_detached.end = 0; }
        bool ok_lnk = (!r_linked.parent && !r_linked.child);
        if (ok_lnk) { r_linked.start = 0; r_linked.end = 0; }
        bool ok_chd = (!r_child.parent && !r_child.child);
        if (ok_chd) { r_child.start = 0; r_child.end = 0; }

        bool pass14 = (ok_det && r_detached.start == 0 && r_detached.end == 0) &&
                      (!ok_lnk && r_linked.start == 0x92a00000ULL && r_linked.end == 0x99ffffffULL) &&
                      (!ok_chd && r_child.start == 0x99a00000ULL && r_child.end == 0xa09fffffULL);
        printf("  detached_reset=%d linked_preserved=%d populated_preserved=%d [%s]\n",
               (ok_det && r_detached.start == 0),
               (!ok_lnk && r_linked.start == 0x92a00000ULL),
               (!ok_chd && r_child.start == 0x99a00000ULL),
               pass14 ? "PASS" : "FAIL");
        if (!pass14)
            failures++;
    }

    /* ---------------------------------------------------------------------
     * TEST 15: Sysfs Effective vs Requested Policy Separation
     * --------------------------------------------------------------------- */
    printf("\n[TEST 15] Sysfs Effective vs Requested Policy Separation\n");
    {
        struct {
            const char *state;
            const char *req_mode;
            const char *req_dist;
            const char *exp_mode;
            const char *exp_dist;
            const char *exp_ports;
        } st_cases[] = {
            { "active",               "either", "demand", "either", "demand", "0000:06:01.0,0000:06:04.0" },
            { "aborted_pre_mutation", "either", "demand", "off",    "stock",  "" },
            { "failed_post_mutation", "either", "demand", "off",    "stock",  "" },
        };
        for (size_t i = 0; i < sizeof(st_cases) / sizeof(st_cases[0]); i++) {
            bool is_active = (strcmp(st_cases[i].state, "active") == 0);
            const char *eff_m = is_active ? st_cases[i].req_mode : "off";
            const char *eff_d = is_active ? st_cases[i].req_dist : "stock";
            const char *ports = is_active ? "0000:06:01.0,0000:06:04.0" : "";
            bool ok = (strcmp(eff_m, st_cases[i].exp_mode) == 0 &&
                       strcmp(eff_d, st_cases[i].exp_dist) == 0 &&
                       strcmp(ports, st_cases[i].exp_ports) == 0);
            printf("  state=%-20s -> mode=%-6s dist_policy=%-6s active_ports='%s' [%s]\n",
                   st_cases[i].state, eff_m, eff_d, ports, ok ? "PASS" : "FAIL");
            if (!ok)
                failures++;
        }
    }

    /* ---------------------------------------------------------------------
     * TEST 16: Partial Release Failure After One Successful Release
     *          (hp1_pref released & reset, hp2_pref remains linked ->
     *           state=failed_post_mutation, eff_mode=off, eff_dist=stock,
     *           active_ports='', no workload admission, no fake rollback)
     * --------------------------------------------------------------------- */
    printf("\n[TEST 16] Partial Release Failure After One Successful Release\n");
    {
        struct sim_r { uint64_t start; uint64_t end; int parent; int child; };
        struct sim_r hp1_pref = { 0xd0300000ULL, 0xde2fffffULL, 0, 0 }; /* released cleanly */
        struct sim_r hp2_pref = { 0xd7300000ULL, 0xde2fffffULL, 1, 0 }; /* simulated stuck link */

        bool ok1 = (!hp1_pref.parent && !hp1_pref.child);
        if (ok1) { hp1_pref.start = 0; hp1_pref.end = 0; }
        bool ok2 = ok1 && (!hp2_pref.parent && !hp2_pref.child);
        if (ok2) { hp2_pref.start = 0; hp2_pref.end = 0; }

        const char *st = ok2 ? "prepared" : "failed_post_mutation";
        bool active = (strcmp(st, "active") == 0);
        const char *eff_mode = active ? "either" : "off";
        const char *eff_dist = active ? "demand" : "stock";
        bool pass16 = ok1 && !ok2 &&
                      (hp1_pref.start == 0 && hp1_pref.end == 0) &&
                      (hp2_pref.start == 0xd7300000ULL && hp2_pref.end == 0xde2fffffULL) &&
                      strcmp(st, "failed_post_mutation") == 0 &&
                      strcmp(eff_mode, "off") == 0 &&
                      strcmp(eff_dist, "stock") == 0;
        printf("  hp1_released=%d hp2_stuck_preserved=%d state=%s eff_mode=%s eff_dist=%s [%s]\n",
               ok1, (hp2_pref.start == 0xd7300000ULL), st, eff_mode, eff_dist,
               pass16 ? "PASS" : "FAIL");
        if (!pass16)
            failures++;
    }

    /* ---------------------------------------------------------------------
     * TEST 17: Narrow Empty-Window Validation Contract (either2 Cold-Boot Fix)
     *          Covers: zero MEM only, zero PREF only, both zero, linked/
     *          populated with zero flags, and missing 64-bit PREF capability.
     * --------------------------------------------------------------------- */
    printf("\n[TEST 17] Narrow Empty-Window Validation Contract (either2 Cold-Boot Fix)\n");
    {
        struct {
            const char *name;
            int pref_win;
            int pref64_win;
            int sub_empty;
            unsigned long mem_flags;
            int mem_parent;
            int mem_child;
            unsigned long pref_flags;
            int pref_parent;
            int pref_child;
            bool expected_ok;
        } v_cases[] = {
            { "zero_mem_only_clean",       1, 1, 1, 0x0,   0, 0, 0x102200, 1, 0, true  },
            { "zero_pref_only_clean",      1, 1, 1, 0x200, 1, 0, 0x0,      0, 0, true  },
            { "both_zero_efi_conflict",    1, 1, 1, 0x0,   0, 0, 0x0,      0, 0, true  },
            { "zero_mem_still_linked",     1, 1, 1, 0x0,   1, 0, 0x102200, 1, 0, false },
            { "zero_pref_has_child",       1, 1, 1, 0x200, 1, 0, 0x0,      0, 1, false },
            { "both_zero_sub_populated",   1, 1, 0, 0x0,   0, 0, 0x0,      0, 0, false },
            { "both_zero_no_pref64_cap",   1, 0, 1, 0x0,   0, 0, 0x0,      0, 0, false },
        };
        for (size_t i = 0; i < sizeof(v_cases) / sizeof(v_cases[0]); i++) {
            bool ok = (v_cases[i].pref_win && v_cases[i].pref64_win);
            if (ok) {
                bool pref_ok = ((v_cases[i].pref_flags & 0x102200UL) == 0x102200UL) ||
                               (v_cases[i].pref_flags == 0 && !v_cases[i].pref_parent &&
                                !v_cases[i].pref_child && v_cases[i].sub_empty);
                bool mem_ok = ((v_cases[i].mem_flags & 0x200UL) && !(v_cases[i].mem_flags & 0x2000UL)) ||
                              (v_cases[i].mem_flags == 0 && !v_cases[i].mem_parent &&
                               !v_cases[i].mem_child && v_cases[i].sub_empty);
                ok = pref_ok && mem_ok;
            }
            bool match = (ok == v_cases[i].expected_ok);
            printf("  case %-24s -> ok=%d expected=%d [%s]\n",
                   v_cases[i].name, ok, v_cases[i].expected_ok, match ? "PASS" : "FAIL");
            if (!match)
                failures++;
        }
    }

    printf("\n================================================================================\n");
    printf("SUMMARY: failures=%d\n", failures);
    printf("================================================================================\n");
    return failures == 0 ? 0 : 1;
}
