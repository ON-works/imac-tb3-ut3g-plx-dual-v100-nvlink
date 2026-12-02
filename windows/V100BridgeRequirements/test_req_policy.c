#include <stdio.h>
#include <string.h>
#include "v100_req_policy.h"

static int gTestsRun = 0;
static int gTestsFailed = 0;

#define EXPECT_TRUE(cond, msg) do { \
    gTestsRun++; \
    if (!(cond)) { \
        fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
        gTestsFailed++; \
    } \
} while (0)

#define EXPECT_EQ_U64(a, b, msg) do { \
    gTestsRun++; \
    uint64_t _va = (uint64_t)(a); \
    uint64_t _vb = (uint64_t)(b); \
    if (_va != _vb) { \
        fprintf(stderr, "FAIL [%s:%d]: %s (got 0x%llx, expected 0x%llx)\n", \
                __FILE__, __LINE__, (msg), (unsigned long long)_va, (unsigned long long)_vb); \
        gTestsFailed++; \
    } \
} while (0)

static v100_pad_spec_t make_d1_locked_spec(void)
{
    v100_pad_spec_t s;
    memset(&s, 0, sizeof(s));
    s.allowed_role_mask = V100_ROLE_BIT(V100_ROLE_PLX_UPSTREAM);
    s.allowed_irp_path_mask = (uint32_t)V100_IRP_PATH_QUERY_REQ_0B;
    s.expected_type = V100_CM_RESOURCE_MEMORY_LARGE_TYPE;
    s.required_flags_mask = V100_CM_RESOURCE_MEMORY_PREFETCHABLE | V100_CM_RESOURCE_MEMORY_WINDOW_DECODE;
    s.required_flags_value = V100_CM_RESOURCE_MEMORY_PREFETCHABLE | V100_CM_RESOURCE_MEMORY_WINDOW_DECODE;
    s.forbidden_flags_mask = 0U;
    s.expected_orig_length = V100_INNER_COLLAPSED_64G_64M;
    s.min_orig_alignment = 1ULL * V100_MIB;
    s.target_length = V100_TARGET_LEN_128G;
    s.min_target_alignment = V100_MIN_ALIGN_32G;
    return s;
}

static v100_norm_mem_req_t make_plx_pref64_desc(void)
{
    v100_norm_mem_req_t d;
    memset(&d, 0, sizeof(d));
    d.type = V100_CM_RESOURCE_MEMORY_LARGE_TYPE;
    d.flags = V100_CM_RESOURCE_MEMORY_LARGE_40 |
              V100_CM_RESOURCE_MEMORY_PREFETCHABLE |
              V100_CM_RESOURCE_MEMORY_WINDOW_DECODE;
    d.option = 0U;
    d.length = V100_INNER_COLLAPSED_64G_64M;
    d.alignment = 32ULL * V100_GIB;
    d.min_address = 0x5000000000ULL;
    d.max_address = 0x6FFFFFFFFFULL;
    return d;
}

int main(void)
{
    v100_pad_spec_t spec = make_d1_locked_spec();
    v100_norm_mem_req_t pref = make_plx_pref64_desc();
    v100_norm_mem_req_t mem32 = {
        .type = V100_CM_RESOURCE_MEMORY_TYPE,
        .flags = V100_CM_RESOURCE_MEMORY_WINDOW_DECODE,
        .option = 0U,
        .length = 32ULL * V100_MIB
    };
    mem32.alignment = 1ULL * V100_MIB;
    mem32.min_address = 0x90000000ULL;
    mem32.max_address = 0xFEFFFFFFULL;

    /* 1. Observe mode never mutates */
    {
        v100_norm_mem_req_t alt[2] = { mem32, pref };
        v100_alt_eval_result_t r = v100_eval_alternative(
            V100_MODE_OBSERVE, V100_ROLE_PLX_UPSTREAM, V100_IRP_PATH_QUERY_REQ_0B, &spec, alt, 2);
        EXPECT_EQ_U64(r.decision, V100_DECISION_OBSERVE_ONLY, "Observe mode must not mutate");
        EXPECT_EQ_U64(r.matched_index, (uint64_t)-1, "Observe mode matched_index == -1");
    }

    /* 2. Fail-closed if D1 fixture length == 0 */
    {
        v100_pad_spec_t unset = spec;
        unset.expected_orig_length = 0ULL;
        v100_alt_eval_result_t r = v100_eval_alternative(
            V100_MODE_PAD_PREFETCH, V100_ROLE_PLX_UPSTREAM, V100_IRP_PATH_QUERY_REQ_0B, &unset, &pref, 1);
        EXPECT_EQ_U64(r.decision, V100_DECISION_SPEC_UNSET_FAIL_CLOSED, "Unset fixture fails closed");
    }

    /* 3. Exact D1 fixture matches inside [0x50..0x6f] with 32 GiB alignment */
    {
        v100_norm_mem_req_t alt[2] = { mem32, pref };
        v100_alt_eval_result_t r = v100_eval_alternative(
            V100_MODE_PAD_PREFETCH, V100_ROLE_PLX_UPSTREAM, V100_IRP_PATH_QUERY_REQ_0B, &spec, alt, 2);
        EXPECT_EQ_U64(r.decision, V100_DECISION_APPLY_PAD, "Valid PLX window expands to 128 GiB");
        EXPECT_EQ_U64(r.matched_index, 1ULL, "Matched PREF64 descriptor at index 1");
        EXPECT_EQ_U64(r.new_length, 128ULL * V100_GIB, "Expanded length == 128 GiB");
        EXPECT_EQ_U64(r.new_alignment, 32ULL * V100_GIB, "Alignment kept at 32 GiB (not forced 128 GiB)");
    }

    /* 4. Prevent double mutation across IRP_MN_FILTER_RESOURCE_REQUIREMENTS (0x0D) when locked to 0x0B */
    {
        v100_alt_eval_result_t r = v100_eval_alternative(
            V100_MODE_PAD_PREFETCH, V100_ROLE_PLX_UPSTREAM, V100_IRP_PATH_FILTER_REQ_0D, &spec, &pref, 1);
        EXPECT_EQ_U64(r.decision, V100_DECISION_IRP_PATH_MISMATCH, "Disallows unauthorized second IRP path");
    }

    /* 5. Role guard rejects host parent & passthrough */
    {
        v100_alt_eval_result_t r1 = v100_eval_alternative(
            V100_MODE_PAD_PREFETCH, V100_ROLE_HOST_PARENT, V100_IRP_PATH_QUERY_REQ_0B, &spec, &pref, 1);
        v100_alt_eval_result_t r2 = v100_eval_alternative(
            V100_MODE_PAD_PREFETCH, V100_ROLE_PASSTHROUGH, V100_IRP_PATH_QUERY_REQ_0B, &spec, &pref, 1);
        EXPECT_EQ_U64(r1.decision, V100_DECISION_ROLE_MISMATCH, "Host parent bridge not mutated");
        EXPECT_EQ_U64(r2.decision, V100_DECISION_ROLE_MISMATCH, "Passthrough bridge not mutated");
    }

    /* 6. Refuses CmResourceTypeMemory (no implicit Memory -> MemoryLarge promotion) */
    {
        v100_norm_mem_req_t bad = pref;
        bad.type = V100_CM_RESOURCE_MEMORY_TYPE;
        v100_alt_eval_result_t r = v100_eval_alternative(
            V100_MODE_PAD_PREFETCH, V100_ROLE_PLX_UPSTREAM, V100_IRP_PATH_QUERY_REQ_0B, &spec, &bad, 1);
        EXPECT_EQ_U64(r.decision, V100_DECISION_NO_MATCH_IN_ALTERNATIVE, "Rejects wrong descriptor type cleanly");
        uint64_t nl = 0, na = 0;
        EXPECT_EQ_U64(v100_eval_single_descriptor(V100_MODE_PAD_PREFETCH, V100_ROLE_PLX_UPSTREAM,
                                                  V100_IRP_PATH_QUERY_REQ_0B, &spec, &bad, &nl, &na),
                      V100_DECISION_TYPE_MISMATCH, "Direct check reports TYPE_MISMATCH");
    }

    /* 7. Ambiguity guard: two matching descriptors in one alternative must NOT mutate */
    {
        v100_norm_mem_req_t alt[2] = { pref, pref };
        v100_alt_eval_result_t r = v100_eval_alternative(
            V100_MODE_PAD_PREFETCH, V100_ROLE_PLX_UPSTREAM, V100_IRP_PATH_QUERY_REQ_0B, &spec, alt, 2);
        EXPECT_EQ_U64(r.decision, V100_DECISION_AMBIGUOUS_MULTIPLE_MATCHES, "Ambiguous match skips mutation");
        EXPECT_EQ_U64(r.match_count, 2ULL, "Reports exact match count");
    }

    /* 8. Range too small inside parent MaximumAddress rejected */
    {
        v100_norm_mem_req_t tight = pref;
        tight.min_address = 0x5800000000ULL;
        tight.max_address = 0x6FFFFFFFFFULL; /* 96 GiB span < 128 GiB */
        v100_alt_eval_result_t r = v100_eval_alternative(
            V100_MODE_PAD_PREFETCH, V100_ROLE_PLX_UPSTREAM, V100_IRP_PATH_QUERY_REQ_0B, &spec, &tight, 1);
        EXPECT_EQ_U64(r.decision, V100_DECISION_RANGE_TOO_SMALL_FOR_TARGET, "Rejects 128 GiB when parent range < 128 GiB");
    }

    /* 9. Arithmetic overflow & non-power-of-two alignment guards */
    {
        uint64_t start = 0;
        EXPECT_TRUE(!v100_validate_range_fit(128ULL * V100_GIB, 32ULL * V100_GIB,
                                            0xFFFFFFFF00000000ULL, UINT64_MAX, &start),
                    "Guards against uint64 wraparound near UINT64_MAX");
        EXPECT_TRUE(!v100_validate_range_fit(128ULL * V100_GIB, 24ULL * V100_GIB,
                                            0x4000000000ULL, 0x7FFFFFFFFFULL, &start),
                    "Rejects non-power-of-two alignment");
    }

    /* 10. LARGE_40 vs LARGE_48 vs LARGE_64 representation bounds */
    {
        v100_norm_mem_req_t l64 = pref;
        l64.flags = V100_CM_RESOURCE_MEMORY_LARGE_64 |
                    V100_CM_RESOURCE_MEMORY_PREFETCHABLE |
                    V100_CM_RESOURCE_MEMORY_WINDOW_DECODE;
        l64.alignment = 32ULL * V100_GIB; /* Lower 32 bits are zero! */
        uint64_t nl = 0, na = 0;
        EXPECT_EQ_U64(v100_eval_single_descriptor(V100_MODE_PAD_PREFETCH, V100_ROLE_PLX_UPSTREAM,
                                                  V100_IRP_PATH_QUERY_REQ_0B, &spec, &l64, &nl, &na),
                      V100_DECISION_APPLY_PAD, "LARGE_64 accepts 32 GiB / 128 GiB aligned values");

        l64.alignment = 1ULL * V100_GIB; /* bit 30 set -> lowest 32 bits != 0 -> invalid for LARGE_64 */
        v100_pad_spec_t tight_align_spec = spec;
        tight_align_spec.min_target_alignment = 1ULL * V100_GIB;
        EXPECT_EQ_U64(v100_eval_single_descriptor(V100_MODE_PAD_PREFETCH, V100_ROLE_PLX_UPSTREAM,
                                                  V100_IRP_PATH_QUERY_REQ_0B, &tight_align_spec, &l64, &nl, &na),
                      V100_DECISION_ENCODING_UNREPRESENTABLE, "LARGE_64 rejects alignment with non-zero low 32 bits");
    }

    printf("TEST SUMMARY: %d passed, %d failed (total %d assertions)\n",
           gTestsRun - gTestsFailed, gTestsFailed, gTestsRun);
    return gTestsFailed == 0 ? 0 : 1;
}
