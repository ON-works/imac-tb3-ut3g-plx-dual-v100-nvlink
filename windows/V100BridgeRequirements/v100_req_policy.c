#include "v100_req_policy.h"

bool v100_is_power_of_two_u64(uint64_t val)
{
    return val != 0ULL && ((val & (val - 1ULL)) == 0ULL);
}

static uint64_t u64_max(uint64_t a, uint64_t b)
{
    return (a > b) ? a : b;
}

/* Check RtlIoEncodeMemIoResource representation constraints (large memory low-zero bit rules) */
static bool can_represent_large_memory(uint8_t type, uint16_t flags, uint64_t len, uint64_t align)
{
    if (len == 0ULL || !v100_is_power_of_two_u64(align))
        return false;

    if (type == V100_CM_RESOURCE_MEMORY_TYPE) {
        return (len <= 0xFFFFFFFFULL) && (align <= 0xFFFFFFFFULL);
    }

    if (type != V100_CM_RESOURCE_MEMORY_LARGE_TYPE)
        return false;

    uint16_t lf = (uint16_t)(flags & V100_CM_RESOURCE_MEMORY_LARGE_MASK);
    if (lf == V100_CM_RESOURCE_MEMORY_LARGE_40) {
        return ((len & 0xFFULL) == 0ULL) && ((align & 0xFFULL) == 0ULL) &&
               ((len >> 8) <= 0xFFFFFFFFULL) && ((align >> 8) <= 0xFFFFFFFFULL);
    }
    if (lf == V100_CM_RESOURCE_MEMORY_LARGE_48) {
        return ((len & 0xFFFFULL) == 0ULL) && ((align & 0xFFFFULL) == 0ULL) &&
               ((len >> 16) <= 0xFFFFFFFFULL) && ((align >> 16) <= 0xFFFFFFFFULL);
    }
    if (lf == V100_CM_RESOURCE_MEMORY_LARGE_64) {
        return ((len & 0xFFFFFFFFULL) == 0ULL) && ((align & 0xFFFFFFFFULL) == 0ULL) &&
               ((len >> 32) <= 0xFFFFFFFFULL) && ((align >> 32) <= 0xFFFFFFFFULL);
    }

    /* Unknown/ambiguous MemoryLarge sub-encoding */
    return false;
}

bool v100_validate_range_fit(uint64_t target_len,
                             uint64_t target_align,
                             uint64_t min_addr,
                             uint64_t max_addr,
                             uint64_t *aligned_start_out)
{
    if (target_len == 0ULL || !v100_is_power_of_two_u64(target_align))
        return false;
    if (min_addr > max_addr)
        return false;

    uint64_t rem = min_addr & (target_align - 1ULL);
    uint64_t add = (rem == 0ULL) ? 0ULL : (target_align - rem);
    if (min_addr > UINT64_MAX - add)
        return false;

    uint64_t start = min_addr + add;
    if (start > max_addr)
        return false;
    if (start > UINT64_MAX - (target_len - 1ULL))
        return false;

    uint64_t end = start + (target_len - 1ULL);
    if (end > max_addr)
        return false;

    if (aligned_start_out)
        *aligned_start_out = start;
    return true;
}

v100_policy_decision_t v100_eval_single_descriptor(v100_filter_mode_t mode,
                                                   v100_bridge_role_t role,
                                                   v100_irp_path_t irp_path,
                                                   const v100_pad_spec_t *spec,
                                                   const v100_norm_mem_req_t *desc,
                                                   uint64_t *new_len_out,
                                                   uint64_t *new_align_out)
{
    if (new_len_out)
        *new_len_out = 0ULL;
    if (new_align_out)
        *new_align_out = 0ULL;

    if (!spec || !desc)
        return V100_DECISION_SPEC_UNSET_FAIL_CLOSED;

    if (mode != V100_MODE_PAD_PREFETCH)
        return V100_DECISION_OBSERVE_ONLY;

    /* Fail closed until D1 fixture values are explicitly configured */
    if (spec->expected_orig_length == 0ULL || spec->target_length == 0ULL ||
        spec->allowed_role_mask == 0U || spec->allowed_irp_path_mask == 0U) {
        return V100_DECISION_SPEC_UNSET_FAIL_CLOSED;
    }

    if ((spec->allowed_role_mask & V100_ROLE_BIT(role)) == 0U)
        return V100_DECISION_ROLE_MISMATCH;

    if ((spec->allowed_irp_path_mask & (uint32_t)irp_path) == 0U)
        return V100_DECISION_IRP_PATH_MISMATCH;

    /* No implicit Memory -> MemoryLarge type promotion */
    if (desc->type != spec->expected_type)
        return V100_DECISION_TYPE_MISMATCH;

    if ((desc->flags & spec->required_flags_mask) != spec->required_flags_value)
        return V100_DECISION_FLAGS_MISMATCH;

    if ((desc->flags & spec->forbidden_flags_mask) != 0U)
        return V100_DECISION_FLAGS_MISMATCH;

    if (desc->length != spec->expected_orig_length)
        return V100_DECISION_LENGTH_MISMATCH;

    if (desc->alignment < spec->min_orig_alignment || !v100_is_power_of_two_u64(desc->alignment))
        return V100_DECISION_ALIGNMENT_INVALID;

    uint64_t chosen_align = u64_max(desc->alignment, spec->min_target_alignment);
    if (!v100_is_power_of_two_u64(chosen_align))
        return V100_DECISION_ALIGNMENT_INVALID;

    if (!can_represent_large_memory(desc->type, desc->flags, spec->target_length, chosen_align))
        return V100_DECISION_ENCODING_UNREPRESENTABLE;

    if (desc->min_address > desc->max_address)
        return V100_DECISION_RANGE_INVALID_OR_OVERFLOW;

    if (!v100_validate_range_fit(spec->target_length, chosen_align,
                                 desc->min_address, desc->max_address, NULL)) {
        return V100_DECISION_RANGE_TOO_SMALL_FOR_TARGET;
    }

    if (new_len_out)
        *new_len_out = spec->target_length;
    if (new_align_out)
        *new_align_out = chosen_align;
    return V100_DECISION_APPLY_PAD;
}

v100_alt_eval_result_t v100_eval_alternative(v100_filter_mode_t mode,
                                             v100_bridge_role_t role,
                                             v100_irp_path_t irp_path,
                                             const v100_pad_spec_t *spec,
                                             const v100_norm_mem_req_t *descs,
                                             size_t num_descs)
{
    v100_alt_eval_result_t res;
    res.decision = V100_DECISION_NO_MATCH_IN_ALTERNATIVE;
    res.matched_index = -1;
    res.match_count = 0U;
    res.new_length = 0ULL;
    res.new_alignment = 0ULL;

    if (!spec || !descs || num_descs == 0U)
        return res;

    if (mode != V100_MODE_PAD_PREFETCH) {
        res.decision = V100_DECISION_OBSERVE_ONLY;
        return res;
    }

    if (spec->expected_orig_length == 0ULL || spec->target_length == 0ULL ||
        spec->allowed_role_mask == 0U || spec->allowed_irp_path_mask == 0U) {
        res.decision = V100_DECISION_SPEC_UNSET_FAIL_CLOSED;
        return res;
    }

    if ((spec->allowed_role_mask & V100_ROLE_BIT(role)) == 0U) {
        res.decision = V100_DECISION_ROLE_MISMATCH;
        return res;
    }

    if ((spec->allowed_irp_path_mask & (uint32_t)irp_path) == 0U) {
        res.decision = V100_DECISION_IRP_PATH_MISMATCH;
        return res;
    }

    /* First detect structural ambiguity: count all descriptors sharing target type+flags+length */
    v100_policy_decision_t first_reject = V100_DECISION_NO_MATCH_IN_ALTERNATIVE;
    size_t i;
    for (i = 0U; i < num_descs; i++) {
        uint64_t nl = 0ULL;
        uint64_t na = 0ULL;
        v100_policy_decision_t d = v100_eval_single_descriptor(mode, role, irp_path, spec, &descs[i], &nl, &na);
        if (d == V100_DECISION_APPLY_PAD) {
            res.match_count++;
            if (res.matched_index < 0) {
                res.matched_index = (int)i;
                res.new_length = nl;
                res.new_alignment = na;
            }
        } else if (d == V100_DECISION_RANGE_TOO_SMALL_FOR_TARGET ||
                   d == V100_DECISION_RANGE_INVALID_OR_OVERFLOW ||
                   d == V100_DECISION_ENCODING_UNREPRESENTABLE ||
                   d == V100_DECISION_ALIGNMENT_INVALID) {
            first_reject = d;
        }
    }

    if (res.match_count == 1U) {
        res.decision = V100_DECISION_APPLY_PAD;
        return res;
    }
    if (res.match_count > 1U) {
        res.decision = V100_DECISION_AMBIGUOUS_MULTIPLE_MATCHES;
        res.matched_index = -1;
        res.new_length = 0ULL;
        res.new_alignment = 0ULL;
        return res;
    }

    res.decision = first_reject;
    return res;
}

const char *v100_decision_str(v100_policy_decision_t d)
{
    switch (d) {
    case V100_DECISION_OBSERVE_ONLY: return "OBSERVE_ONLY";
    case V100_DECISION_SPEC_UNSET_FAIL_CLOSED: return "SPEC_UNSET_FAIL_CLOSED";
    case V100_DECISION_ROLE_MISMATCH: return "ROLE_MISMATCH";
    case V100_DECISION_IRP_PATH_MISMATCH: return "IRP_PATH_MISMATCH";
    case V100_DECISION_TYPE_MISMATCH: return "TYPE_MISMATCH";
    case V100_DECISION_FLAGS_MISMATCH: return "FLAGS_MISMATCH";
    case V100_DECISION_LENGTH_MISMATCH: return "LENGTH_MISMATCH";
    case V100_DECISION_RANGE_INVALID_OR_OVERFLOW: return "RANGE_INVALID_OR_OVERFLOW";
    case V100_DECISION_RANGE_TOO_SMALL_FOR_TARGET: return "RANGE_TOO_SMALL_FOR_TARGET";
    case V100_DECISION_ALIGNMENT_INVALID: return "ALIGNMENT_INVALID";
    case V100_DECISION_ENCODING_UNREPRESENTABLE: return "ENCODING_UNREPRESENTABLE";
    case V100_DECISION_AMBIGUOUS_MULTIPLE_MATCHES: return "AMBIGUOUS_MULTIPLE_MATCHES";
    case V100_DECISION_NO_MATCH_IN_ALTERNATIVE: return "NO_MATCH_IN_ALTERNATIVE";
    case V100_DECISION_APPLY_PAD: return "APPLY_PAD";
    default: return "UNKNOWN";
    }
}
