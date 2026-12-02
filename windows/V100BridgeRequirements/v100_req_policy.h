#ifndef V100_REQ_POLICY_H
#define V100_REQ_POLICY_H

#ifdef _KERNEL_MODE
typedef unsigned char      uint8_t;
typedef unsigned short     uint16_t;
typedef unsigned int       uint32_t;
typedef unsigned __int64   uint64_t;
typedef unsigned __int64   size_t;
#ifndef UINT64_MAX
#define UINT64_MAX 0xffffffffffffffffULL
#endif
#ifndef NULL
#define NULL ((void *)0)
#endif
#ifndef __cplusplus
typedef unsigned char      bool;
#define true  ((bool)1)
#define false ((bool)0)
#endif
#else
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Normalized WDK memory/resource constants matching <wdm.h> */
#define V100_CM_RESOURCE_MEMORY_TYPE            3U   /* CmResourceTypeMemory */
#define V100_CM_RESOURCE_MEMORY_LARGE_TYPE      7U   /* CmResourceTypeMemoryLarge */

#define V100_CM_RESOURCE_MEMORY_PREFETCHABLE    0x0004U
#define V100_CM_RESOURCE_MEMORY_WINDOW_DECODE   0x0040U
#define V100_CM_RESOURCE_MEMORY_LARGE_40        0x0200U
#define V100_CM_RESOURCE_MEMORY_LARGE_48        0x0400U
#define V100_CM_RESOURCE_MEMORY_LARGE_64        0x0800U
#define V100_CM_RESOURCE_MEMORY_LARGE_MASK      0x0E00U

#define V100_GIB (1024ULL * 1024ULL * 1024ULL)
#define V100_MIB (1024ULL * 1024ULL)

#define V100_INNER_COLLAPSED_64G_64M  (64ULL * V100_GIB + 64ULL * V100_MIB)
#define V100_MIN_ALIGN_32G            (32ULL * V100_GIB)
#define V100_TARGET_LEN_128G          (128ULL * V100_GIB)

typedef enum {
    V100_MODE_OBSERVE = 0,
    V100_MODE_PAD_PREFETCH = 1
} v100_filter_mode_t;

typedef enum {
    V100_ROLE_PASSTHROUGH = 0,
    V100_ROLE_HOST_PARENT = 1,       /* Intel 8086:15D3 dev=1 func=0 (06:01.0) */
    V100_ROLE_ASMEDIA_UPSTREAM = 2,  /* 1B21:2461 child of 8086:15D3 */
    V100_ROLE_ASMEDIA_DOWNSTREAM = 3,/* 1B21:2461 child of 1B21:2461 */
    V100_ROLE_PLX_UPSTREAM = 4,      /* 10B5:8749 child of 1B21:2461 */
    V100_ROLE_UPSTREAM_TB3 = 5       /* 8086:A114 (00:1c.4) & 8086:1578 (05:00.0) */
} v100_bridge_role_t;

#define V100_ROLE_BIT(role) (1U << (unsigned)(role))

typedef enum {
    V100_IRP_PATH_NONE = 0,
    V100_IRP_PATH_QUERY_REQ_0B = 1,  /* EarlyChildBusFilter IRP_MN_QUERY_RESOURCE_REQUIREMENTS */
    V100_IRP_PATH_FILTER_REQ_0D = 2  /* RegisteredUpper IRP_MN_FILTER_RESOURCE_REQUIREMENTS */
} v100_irp_path_t;

/* Portable representation populated in Windows by RtlIoDecodeMemIoResource() */
typedef struct {
    uint8_t  type;
    uint16_t flags;
    uint8_t  option;
    uint64_t length;
    uint64_t alignment;
    uint64_t min_address;
    uint64_t max_address;
} v100_norm_mem_req_t;

/* Explicit D1-gated fixture expectations. If expected_orig_length == 0, policy fails closed (Observe only). */
typedef struct {
    uint32_t allowed_role_mask;
    uint32_t allowed_irp_path_mask; /* Single authorized path only; avoids double mutation */
    uint8_t  expected_type;         /* Must match exact type (no Memory -> MemoryLarge promotion) */
    uint16_t required_flags_mask;
    uint16_t required_flags_value;
    uint16_t forbidden_flags_mask;
    uint64_t expected_orig_length;  /* Exact D1 fixture length (e.g. 64 GiB + 64 MiB), 0 = fail-closed */
    uint64_t min_orig_alignment;    /* Optional sanity lower bound */
    uint64_t target_length;         /* 128 GiB */
    uint64_t min_target_alignment;  /* 32 GiB (never unnecessarily forces 128 GiB) */
} v100_pad_spec_t;

typedef enum {
    V100_DECISION_OBSERVE_ONLY = 0,
    V100_DECISION_SPEC_UNSET_FAIL_CLOSED,
    V100_DECISION_ROLE_MISMATCH,
    V100_DECISION_IRP_PATH_MISMATCH,
    V100_DECISION_TYPE_MISMATCH,
    V100_DECISION_FLAGS_MISMATCH,
    V100_DECISION_LENGTH_MISMATCH,
    V100_DECISION_RANGE_INVALID_OR_OVERFLOW,
    V100_DECISION_RANGE_TOO_SMALL_FOR_TARGET,
    V100_DECISION_ALIGNMENT_INVALID,
    V100_DECISION_ENCODING_UNREPRESENTABLE,
    V100_DECISION_AMBIGUOUS_MULTIPLE_MATCHES,
    V100_DECISION_NO_MATCH_IN_ALTERNATIVE,
    V100_DECISION_APPLY_PAD
} v100_policy_decision_t;

typedef struct {
    v100_policy_decision_t decision;
    int                    matched_index;     /* Descriptor index within alternative, or -1 */
    uint32_t               match_count;
    uint64_t               new_length;
    uint64_t               new_alignment;
} v100_alt_eval_result_t;

bool v100_is_power_of_two_u64(uint64_t val);

/* Checks if an IO_RESOURCE_DESCRIPTOR Memory/MemoryLarge alignment & length can be represented safely. */
bool v100_validate_range_fit(uint64_t target_len,
                             uint64_t target_align,
                             uint64_t min_addr,
                             uint64_t max_addr,
                             uint64_t *aligned_start_out);

/* Evaluate whether one normalized descriptor strictly matches D1 fixture criteria & can expand safely. */
v100_policy_decision_t v100_eval_single_descriptor(v100_filter_mode_t mode,
                                                   v100_bridge_role_t role,
                                                   v100_irp_path_t irp_path,
                                                   const v100_pad_spec_t *spec,
                                                   const v100_norm_mem_req_t *desc,
                                                   uint64_t *new_len_out,
                                                   uint64_t *new_align_out);

/* Evaluate an entire IO_RESOURCE_LIST alternative; requires unambiguous match_count == 1 to mutate. */
v100_alt_eval_result_t v100_eval_alternative(v100_filter_mode_t mode,
                                             v100_bridge_role_t role,
                                             v100_irp_path_t irp_path,
                                             const v100_pad_spec_t *spec,
                                             const v100_norm_mem_req_t *descs,
                                             size_t num_descs);

const char *v100_decision_str(v100_policy_decision_t d);

#ifdef __cplusplus
}
#endif

#endif /* V100_REQ_POLICY_H */
