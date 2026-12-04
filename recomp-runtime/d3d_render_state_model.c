#include "d3d_render_state_model.h"
#include <stddef.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

enum {
    D3D_SIMPLE_COMMAND_BASE = 0x00040000u,
    D3D_SIMPLE_METHOD_MASK = 0x00001ffcu,
    /* NV2A Kelvin method offsets, as written by the Xbox D3D8 driver. */
    D3D_METHOD_ALPHA_TEST_ENABLE = D3D_SIMPLE_COMMAND_BASE | 0x0300u,
    D3D_METHOD_BLEND_ENABLE = D3D_SIMPLE_COMMAND_BASE | 0x0304u,
    D3D_METHOD_ALPHA_FUNC = D3D_SIMPLE_COMMAND_BASE | 0x033cu,
    D3D_METHOD_ALPHA_REF = D3D_SIMPLE_COMMAND_BASE | 0x0340u,
    D3D_METHOD_BLEND_SRC = D3D_SIMPLE_COMMAND_BASE | 0x0344u,
    D3D_METHOD_BLEND_DST = D3D_SIMPLE_COMMAND_BASE | 0x0348u,
    D3D_METHOD_BLEND_COLOR = D3D_SIMPLE_COMMAND_BASE | 0x034cu,
    D3D_METHOD_BLEND_EQUATION = D3D_SIMPLE_COMMAND_BASE | 0x0350u,
    D3D_METHOD_POLYGON_OFFSET_ENABLE = D3D_SIMPLE_COMMAND_BASE | 0x0338u,
    D3D_METHOD_POLYGON_OFFSET_FACTOR = D3D_SIMPLE_COMMAND_BASE | 0x0384u,
    D3D_METHOD_POLYGON_OFFSET_UNITS = D3D_SIMPLE_COMMAND_BASE | 0x0388u,
    D3D_METHOD_DEPTH_FUNC = D3D_SIMPLE_COMMAND_BASE | 0x0354u,
    D3D_METHOD_COLOR_MASK = D3D_SIMPLE_COMMAND_BASE | 0x0358u,
    D3D_METHOD_DEPTH_MASK = D3D_SIMPLE_COMMAND_BASE | 0x035cu,
    D3D_METHOD_STENCIL_WRITE_MASK = D3D_SIMPLE_COMMAND_BASE | 0x0360u,
    D3D_METHOD_STENCIL_FUNC = D3D_SIMPLE_COMMAND_BASE | 0x0364u,
    D3D_METHOD_STENCIL_REF = D3D_SIMPLE_COMMAND_BASE | 0x0368u,
    D3D_METHOD_STENCIL_READ_MASK = D3D_SIMPLE_COMMAND_BASE | 0x036cu,
    D3D_METHOD_STENCIL_FAIL = D3D_SIMPLE_COMMAND_BASE | 0x0370u,
    D3D_METHOD_STENCIL_ZFAIL = D3D_SIMPLE_COMMAND_BASE | 0x0374u,
    D3D_METHOD_STENCIL_PASS = D3D_SIMPLE_COMMAND_BASE | 0x0378u,
    /* Comparisons arrive as GL enums, NEVER through ALWAYS. */
    D3D_NV_COMPARE_BASE = 0x00000200u,
    D3D_NV_COMPARE_LAST = 0x00000207u,
    D3D_CULL_NONE = 0u,
    D3D_CULL_CW = 0x00000900u,
    D3D_CULL_CCW = 0x00000901u,
    D3D_ZBUFFER_FALSE = 0u,
    D3D_ZBUFFER_TRUE = 1u,
    D3D_ZBUFFER_USE_W = 2u,
    D3D_FILL_POINT = 0x00001b00u,
    D3D_FILL_WIREFRAME = 0x00001b01u,
    D3D_FILL_SOLID = 0x00001b02u,
};

static bool simple_method_index(
    uint32_t encoded_method,
    uint32_t *index)
{
    if (index == NULL ||
        encoded_method < D3D_SIMPLE_COMMAND_BASE ||
        encoded_method >
            (D3D_SIMPLE_COMMAND_BASE | D3D_SIMPLE_METHOD_MASK) ||
        (encoded_method & 3u) != 0u) {
        return false;
    }
    *index = (encoded_method & D3D_SIMPLE_METHOD_MASK) / 4u;
    return true;
}

void recomp_d3d_render_state_reset(RecompD3dRenderStateModel *model)
{
    if (model != NULL) {
        *model = (RecompD3dRenderStateModel){0};
    }
}

bool recomp_d3d_set_normalize_normals(
    RecompD3dRenderStateModel *model,
    uint32_t value)
{
    if (model == NULL ||
        (value != RECOMP_D3D_NORMALIZE_NORMALS_OFF &&
         value != RECOMP_D3D_NORMALIZE_NORMALS_ON)) {
        return false;
    }
    model->normalize_normals = value;
    ++model->normalize_normals_update_count;
    return true;
}

bool recomp_d3d_set_texture_factor(
    RecompD3dRenderStateModel *model,
    uint32_t value)
{
    if (model == NULL) {
        return false;
    }
    model->texture_factor = value;
    ++model->texture_factor_update_count;
    return true;
}

bool recomp_d3d_set_cull_mode(
    RecompD3dRenderStateModel *model,
    uint32_t value)
{
    if (model == NULL ||
        (value != D3D_CULL_NONE && value != D3D_CULL_CW &&
         value != D3D_CULL_CCW)) {
        return false;
    }
    model->cull_mode = value;
    ++model->cull_mode_update_count;
    return true;
}

bool recomp_d3d_set_multisample_antialias(
    RecompD3dRenderStateModel *model,
    uint32_t value)
{
    if (model == NULL || (value != 0u && value != 1u)) {
        return false;
    }
    model->multisample_antialias = value;
    ++model->multisample_antialias_update_count;
    return true;
}

bool recomp_d3d_set_stencil_enable(
    RecompD3dRenderStateModel *model,
    uint32_t value)
{
    if (model == NULL || (value != 0u && value != 1u)) {
        return false;
    }
    model->stencil_enable = value;
    ++model->stencil_enable_update_count;
    return true;
}

bool recomp_d3d_set_z_enable(
    RecompD3dRenderStateModel *model,
    uint32_t value)
{
    if (model == NULL ||
        (value != D3D_ZBUFFER_FALSE && value != D3D_ZBUFFER_TRUE &&
         value != D3D_ZBUFFER_USE_W)) {
        return false;
    }
    model->z_enable = value;
    ++model->z_enable_update_count;
    return true;
}

bool recomp_d3d_set_fill_mode(
    RecompD3dRenderStateModel *model,
    uint32_t value)
{
    if (model == NULL ||
        (value != D3D_FILL_POINT && value != D3D_FILL_WIREFRAME &&
         value != D3D_FILL_SOLID)) {
        return false;
    }
    model->fill_mode = value;
    ++model->fill_mode_update_count;
    return true;
}

bool recomp_d3d_set_edge_antialias(
    RecompD3dRenderStateModel *model,
    uint32_t value)
{
    if (model == NULL || (value != 0u && value != 1u)) {
        return false;
    }
    model->edge_antialias = value;
    ++model->edge_antialias_update_count;
    return true;
}

bool recomp_d3d_set_simple_render_state(
    RecompD3dRenderStateModel *model,
    uint32_t encoded_method,
    uint32_t value)
{
    uint32_t index;

    if (model == NULL || !simple_method_index(encoded_method, &index)) {
        return false;
    }
    model->simple_values[index] = value;
    model->simple_present[index / 32u] |= 1u << (index % 32u);
    ++model->simple_update_count;
    return true;
}

bool recomp_d3d_get_simple_render_state(
    const RecompD3dRenderStateModel *model,
    uint32_t encoded_method,
    uint32_t *value)
{
    uint32_t index;

    if (model == NULL || value == NULL ||
        !simple_method_index(encoded_method, &index) ||
        (model->simple_present[index / 32u] &
         (1u << (index % 32u))) == 0u) {
        return false;
    }
    *value = model->simple_values[index];
    return true;
}

RecompD3dCullMode recomp_d3d_cull_state(const RecompD3dRenderStateModel *model)
{
    if (model == NULL) {
        return RECOMP_D3D_CULL_NONE;
    }
    if (model->cull_mode == D3D_CULL_CW) {
        return RECOMP_D3D_CULL_CLOCKWISE;
    }
    if (model->cull_mode == D3D_CULL_CCW) {
        return RECOMP_D3D_CULL_COUNTER_CLOCKWISE;
    }
    return RECOMP_D3D_CULL_NONE;
}

bool recomp_d3d_polygon_offset(
    const RecompD3dRenderStateModel *model, int32_t *units, float *slope)
{
    uint32_t enabled = 0u, factor_bits = 0u, units_bits = 0u;
    float factor, bias;
    if (units == NULL || slope == NULL) return false;
    *units = 0;
    *slope = 0.0f;
    recomp_d3d_get_simple_render_state(model, D3D_METHOD_POLYGON_OFFSET_ENABLE, &enabled);
    if (enabled == 0u) return true;
    recomp_d3d_get_simple_render_state(model, D3D_METHOD_POLYGON_OFFSET_FACTOR, &factor_bits);
    recomp_d3d_get_simple_render_state(model, D3D_METHOD_POLYGON_OFFSET_UNITS, &units_bits);
    memcpy(&factor, &factor_bits, sizeof factor);
    memcpy(&bias, &units_bits, sizeof bias);
    if (!isfinite(factor) || !isfinite(bias) || bias < -2147483648.0f ||
        bias >= 2147483648.0f || truncf(bias) != bias) return false;
    *units = (int32_t)bias;
    *slope = factor;
    return true;
}

bool recomp_d3d_compare_func_from_nv(
    uint32_t value,
    RecompD3dCompareFunc *func)
{
    if (func == NULL || value < D3D_NV_COMPARE_BASE ||
        value > D3D_NV_COMPARE_LAST) {
        return false;
    }
    *func = (RecompD3dCompareFunc)(value - D3D_NV_COMPARE_BASE);
    return true;
}

bool recomp_d3d_stencil_op_from_nv(uint32_t value, RecompD3dStencilOp *op)
{
    if (op == NULL) {
        return false;
    }
    switch (value) {
    case 0x1e00u:
        *op = RECOMP_D3D_STENCIL_KEEP;
        return true;
    case 0x0000u:
        *op = RECOMP_D3D_STENCIL_ZERO;
        return true;
    case 0x1e01u:
        *op = RECOMP_D3D_STENCIL_REPLACE;
        return true;
    case 0x1e02u:
        *op = RECOMP_D3D_STENCIL_INCRSAT;
        return true;
    case 0x1e03u:
        *op = RECOMP_D3D_STENCIL_DECRSAT;
        return true;
    case 0x150au:
        *op = RECOMP_D3D_STENCIL_INVERT;
        return true;
    case 0x8507u:
        *op = RECOMP_D3D_STENCIL_INCRWRAP;
        return true;
    case 0x8508u:
        *op = RECOMP_D3D_STENCIL_DECRWRAP;
        return true;
    default:
        return false;
    }
}

/* Reads one simple state, or reports absence so the caller can apply the
   guest-side default rather than the host's. */
static bool simple_or_absent(
    const RecompD3dRenderStateModel *model,
    uint32_t method,
    uint32_t *value)
{
    return recomp_d3d_get_simple_render_state(model, method, value);
}

/* An unmapped value leaves the field at its Xbox D3D8 default, so log each
   method/value pair once instead of letting it pass silently (0xf005 once drew
   as the default ADD). Per-thread tables keep this race-free. */
static void report_unmapped(uint32_t method, uint32_t value, bool mapped)
{
    static _Thread_local struct { uint32_t method, value; } seen[32];
    static _Thread_local size_t count;
    if (mapped) return;
    for (size_t i = 0u; i < count; ++i)
        if (seen[i].method == method && seen[i].value == value) return;
    if (count == sizeof seen / sizeof seen[0]) return;
    seen[count].method = method;
    seen[count].value = value;
    ++count;
    fprintf(stderr, "recomp d3d: unmapped NV2A value method=%05x value=%08x\n",
        (unsigned)method, (unsigned)value);
}

void recomp_d3d_depth_state(
    const RecompD3dRenderStateModel *model,
    RecompD3dDepthState *state)
{
    uint32_t value;

    if (state == NULL) {
        return;
    }

    /* Xbox D3D8 defaults, used whenever the guest has not written the state. */
    state->depth_test_enable = true;
    state->depth_write_enable = true;
    state->depth_func = RECOMP_D3D_COMPARE_LESS_EQUAL;
    state->alpha_test_enable = false;
    state->alpha_func = RECOMP_D3D_COMPARE_ALWAYS;
    state->alpha_ref = 0u;
    state->stencil_enable = false;
    state->stencil_func = RECOMP_D3D_COMPARE_ALWAYS;
    state->stencil_ref = 0u;
    state->stencil_read_mask = 0xffu;
    state->stencil_write_mask = 0xffu;
    state->stencil_fail = RECOMP_D3D_STENCIL_KEEP;
    state->stencil_zfail = RECOMP_D3D_STENCIL_KEEP;
    state->stencil_pass = RECOMP_D3D_STENCIL_KEEP;

    if (model == NULL) {
        return;
    }

    /* D3DRS_ZENABLE has its own entry point rather than a simple method, and
       its third value (USEW) still tests depth, so anything non-zero enables
       the test. */
    state->depth_test_enable = model->z_enable != D3D_ZBUFFER_FALSE;
    state->stencil_enable = model->stencil_enable != 0u;

    if (simple_or_absent(model, D3D_METHOD_DEPTH_MASK, &value)) {
        state->depth_write_enable = value != 0u;
    }
    if (simple_or_absent(model, D3D_METHOD_DEPTH_FUNC, &value)) {
        report_unmapped(D3D_METHOD_DEPTH_FUNC, value,
            recomp_d3d_compare_func_from_nv(value, &state->depth_func));
    }
    if (simple_or_absent(model, D3D_METHOD_ALPHA_TEST_ENABLE, &value)) {
        state->alpha_test_enable = value != 0u;
    }
    if (simple_or_absent(model, D3D_METHOD_ALPHA_FUNC, &value)) {
        report_unmapped(D3D_METHOD_ALPHA_FUNC, value,
            recomp_d3d_compare_func_from_nv(value, &state->alpha_func));
    }
    if (simple_or_absent(model, D3D_METHOD_ALPHA_REF, &value)) {
        state->alpha_ref = value & 0xffu;
    }
    if (simple_or_absent(model, D3D_METHOD_STENCIL_FUNC, &value)) {
        report_unmapped(D3D_METHOD_STENCIL_FUNC, value,
            recomp_d3d_compare_func_from_nv(value, &state->stencil_func));
    }
    if (simple_or_absent(model, D3D_METHOD_STENCIL_REF, &value)) {
        state->stencil_ref = value & 0xffu;
    }
    if (simple_or_absent(model, D3D_METHOD_STENCIL_READ_MASK, &value)) {
        state->stencil_read_mask = value & 0xffu;
    }
    if (simple_or_absent(model, D3D_METHOD_STENCIL_WRITE_MASK, &value)) {
        state->stencil_write_mask = value & 0xffu;
    }
    if (simple_or_absent(model, D3D_METHOD_STENCIL_FAIL, &value)) {
        report_unmapped(D3D_METHOD_STENCIL_FAIL, value,
            recomp_d3d_stencil_op_from_nv(value, &state->stencil_fail));
    }
    if (simple_or_absent(model, D3D_METHOD_STENCIL_ZFAIL, &value)) {
        report_unmapped(D3D_METHOD_STENCIL_ZFAIL, value,
            recomp_d3d_stencil_op_from_nv(value, &state->stencil_zfail));
    }
    if (simple_or_absent(model, D3D_METHOD_STENCIL_PASS, &value)) {
        report_unmapped(D3D_METHOD_STENCIL_PASS, value,
            recomp_d3d_stencil_op_from_nv(value, &state->stencil_pass));
    }
}

bool recomp_d3d_blend_factor_from_nv(
    uint32_t value,
    RecompD3dBlendFactor *factor)
{
    if (factor == NULL) {
        return false;
    }
    /* ZERO and ONE sit outside the 0x03xx run, so this cannot be arithmetic. */
    switch (value) {
    case 0x0000u:
        *factor = RECOMP_D3D_BLEND_ZERO;
        return true;
    case 0x0001u:
        *factor = RECOMP_D3D_BLEND_ONE;
        return true;
    case 0x0300u:
        *factor = RECOMP_D3D_BLEND_SRC_COLOR;
        return true;
    case 0x0301u:
        *factor = RECOMP_D3D_BLEND_INV_SRC_COLOR;
        return true;
    case 0x0302u:
        *factor = RECOMP_D3D_BLEND_SRC_ALPHA;
        return true;
    case 0x0303u:
        *factor = RECOMP_D3D_BLEND_INV_SRC_ALPHA;
        return true;
    case 0x0304u:
        *factor = RECOMP_D3D_BLEND_DST_ALPHA;
        return true;
    case 0x0305u:
        *factor = RECOMP_D3D_BLEND_INV_DST_ALPHA;
        return true;
    case 0x0306u:
        *factor = RECOMP_D3D_BLEND_DST_COLOR;
        return true;
    case 0x0307u:
        *factor = RECOMP_D3D_BLEND_INV_DST_COLOR;
        return true;
    case 0x0308u:
        *factor = RECOMP_D3D_BLEND_SRC_ALPHA_SATURATE;
        return true;
    case 0x8001u:
        *factor = RECOMP_D3D_BLEND_CONSTANT_COLOR;
        return true;
    case 0x8002u:
        *factor = RECOMP_D3D_BLEND_INV_CONSTANT_COLOR;
        return true;
    case 0x8003u:
        *factor = RECOMP_D3D_BLEND_CONSTANT_ALPHA;
        return true;
    case 0x8004u:
        *factor = RECOMP_D3D_BLEND_INV_CONSTANT_ALPHA;
        return true;
    default:
        return false;
    }
}

bool recomp_d3d_blend_op_from_nv(uint32_t value, RecompD3dBlendOp *op)
{
    if (op == NULL) {
        return false;
    }
    switch (value) {
    case 0x8006u:
        *op = RECOMP_D3D_BLEND_OP_ADD;
        return true;
    case 0x8007u:
        *op = RECOMP_D3D_BLEND_OP_MIN;
        return true;
    case 0x8008u:
        *op = RECOMP_D3D_BLEND_OP_MAX;
        return true;
    case 0x800au:
        *op = RECOMP_D3D_BLEND_OP_SUBTRACT;
        return true;
    case 0x800bu:
        *op = RECOMP_D3D_BLEND_OP_REVERSE_SUBTRACT;
        return true;
    case 0xf005u:
        /* REVSUBTRACTSIGNED as dst - src; the signed range is not modelled
           (docs/bring-up.md). */
        *op = RECOMP_D3D_BLEND_OP_REVERSE_SUBTRACT;
        return true;
    default:
        /* ADDSIGNED (0xf006) has no observed caller. */
        return false;
    }
}

void recomp_d3d_blend_state(
    const RecompD3dRenderStateModel *model,
    RecompD3dBlendState *state)
{
    uint32_t value;

    if (state == NULL) {
        return;
    }

    state->blend_enable = false;
    state->color_write_mask = 0x0fu;
    state->src_factor = RECOMP_D3D_BLEND_ONE;
    state->dst_factor = RECOMP_D3D_BLEND_ZERO;
    state->op = RECOMP_D3D_BLEND_OP_ADD;
    state->constant_color = 0u;

    if (model == NULL) {
        return;
    }

    if (simple_or_absent(model, D3D_METHOD_BLEND_ENABLE, &value)) {
        state->blend_enable = value != 0u;
    }
    if (simple_or_absent(model, D3D_METHOD_COLOR_MASK, &value)) {
        /* NV2A stores B/G/R/A enables in bits 0/8/16/24. */
        state->color_write_mask = (uint8_t)(
            ((value & 0x00010000u) != 0u ? 1u : 0u) |
            ((value & 0x00000100u) != 0u ? 2u : 0u) |
            ((value & 0x00000001u) != 0u ? 4u : 0u) |
            ((value & 0x01000000u) != 0u ? 8u : 0u));
    }
    if (simple_or_absent(model, D3D_METHOD_BLEND_SRC, &value)) {
        report_unmapped(D3D_METHOD_BLEND_SRC, value,
            recomp_d3d_blend_factor_from_nv(value, &state->src_factor));
    }
    if (simple_or_absent(model, D3D_METHOD_BLEND_DST, &value)) {
        report_unmapped(D3D_METHOD_BLEND_DST, value,
            recomp_d3d_blend_factor_from_nv(value, &state->dst_factor));
    }
    if (simple_or_absent(model, D3D_METHOD_BLEND_COLOR, &value)) {
        state->constant_color = value;
    }
    if (simple_or_absent(model, D3D_METHOD_BLEND_EQUATION, &value)) {
        report_unmapped(D3D_METHOD_BLEND_EQUATION, value,
            recomp_d3d_blend_op_from_nv(value, &state->op));
    }
}

bool recomp_d3d_texture_factor_selected(
    uint32_t color_op,
    uint32_t color_arg1,
    uint32_t alpha_op,
    uint32_t alpha_arg1)
{
    return color_op == 2u && color_arg1 == 3u &&
        alpha_op == 2u && alpha_arg1 == 3u;
}

bool recomp_d3d_texture_factor_modulate_selected(
    const uint32_t stage[6],
    uint32_t next_color_op)
{
    return stage != NULL && next_color_op == 1u &&
        stage[0] == 4u && stage[1] == 3u && stage[2] == 1u &&
        stage[3] == 4u && stage[4] == 3u && stage[5] == 1u;
}

bool recomp_d3d_reflection_material(const uint32_t stages[4][32])
{
    if (stages == NULL) return false;
    const bool third = stages[3][RECOMP_D3D_TSS_COLOROP] != 1u;
    const uint32_t blend = stages[1][RECOMP_D3D_TSS_COLOROP];
    if ((blend != 14u && blend != 16u) || (third && blend != 14u)) return false;
    const uint32_t arguments[4][6] = {
        {2u, 2u, 1u, 4u, 2u, 0u},
        {blend, 2u, 1u, blend, 2u, 1u},
        {4u, 0u, 1u, 4u, 0u, 1u},
        {4u, 0u, 1u, 4u, 0u, 1u},
    };
    /* Stage 2 modulates by diffuse or, in material modes 9 and 11 (table
       0x7affc8), by its own texture. */
    const uint32_t texture_final[6] = {4u, 2u, 1u, 4u, 2u, 1u};
    static const uint32_t offsets[] = {
        RECOMP_D3D_TSS_COLOROP,
        RECOMP_D3D_TSS_COLORARG1,
        RECOMP_D3D_TSS_COLORARG2,
        RECOMP_D3D_TSS_ALPHAOP,
        RECOMP_D3D_TSS_ALPHAARG1,
        RECOMP_D3D_TSS_ALPHAARG2,
    };
    for (uint32_t stage = 0u; stage < (third ? 4u : 3u); ++stage) {
        bool texture_match = !third && stage == 2u;
        /* Material mode 21 (0x7affc8) blends stage-1 color only; its alpha
           entry 18 (0x7b0078) is SELECTARG1(CURRENT). */
        const bool color_only = stage == 1u &&
            stages[1][RECOMP_D3D_TSS_ALPHAOP] == 2u &&
            stages[1][RECOMP_D3D_TSS_ALPHAARG1] == 1u;
        for (uint32_t i = 0u; i < 6u; ++i) {
            if (stage == 2u && stages[stage][offsets[i]] != texture_final[i]) texture_match = false;
        }
        for (uint32_t i = 0u; i < (color_only ? 3u : 6u) && !texture_match; ++i) {
            if (stages[stage][offsets[i]] != arguments[third && stage == 2u ? 1u : stage][i]) return false;
        }
        if (stages[stage][RECOMP_D3D_TSS_RESULTARG] != 0u) return false;
    }
    for (uint32_t stage = 0u; stage < (third ? 3u : 2u); ++stage) {
        /* D3DTADDRESS WRAP (1) or CLAMP (3); BORDER needs D3DTSS_BORDERCOLOR. */
        if ((stages[stage][RECOMP_D3D_TSS_ADDRESSU] != 1u &&
             stages[stage][RECOMP_D3D_TSS_ADDRESSU] != 3u) ||
            (stages[stage][RECOMP_D3D_TSS_ADDRESSV] != 1u &&
             stages[stage][RECOMP_D3D_TSS_ADDRESSV] != 3u) ||
            stages[stage][RECOMP_D3D_TSS_MINFILTER] != 2u ||
            stages[stage][RECOMP_D3D_TSS_MAGFILTER] != 2u ||
            stages[stage][RECOMP_D3D_TSS_COLORKEYOP] != 0u ||
            stages[stage][RECOMP_D3D_TSS_COLORSIGN] != 0u ||
            (stages[stage][RECOMP_D3D_TSS_ALPHAKILL] != 0u &&
             (stage == 2u || stages[stage][RECOMP_D3D_TSS_ALPHAKILL] != 4u))) {
            return false;
        }
    }
    /* Any blend stage may take camera-space reflection coordinates (COUNT2,
       byte +0xf mode 1 of table 0x7b018c); mode 0 reads mesh UV0 instead. */
    bool generated[3], mesh[3];
    for (uint32_t stage = 0u; stage < 3u; ++stage) {
        generated[stage] = stages[stage][RECOMP_D3D_TSS_TEXTURETRANSFORMFLAGS] == 2u &&
            stages[stage][RECOMP_D3D_TSS_TEXCOORDINDEX] == 0x30000u;
        mesh[stage] = stages[stage][RECOMP_D3D_TSS_TEXTURETRANSFORMFLAGS] == 0u &&
            stages[stage][RECOMP_D3D_TSS_TEXCOORDINDEX] == 0u;
    }
    return (mesh[0] || generated[0]) && (mesh[1] || generated[1]) &&
        (!third || ((mesh[2] || generated[2]) &&
            stages[3][RECOMP_D3D_TSS_TEXTURETRANSFORMFLAGS] == 0u));
}

bool recomp_d3d_diffuse_rgb_is_zero(
    uint32_t ambient,
    uint32_t active_light_head,
    const float emissive[3])
{
    /* Equality with zero also rejects NaNs and infinities. */
    return (ambient & 0x00ffffffu) == 0u && active_light_head == 0u &&
        emissive != NULL && emissive[0] == 0.0f &&
        emissive[1] == 0.0f && emissive[2] == 0.0f;
}

RecompD3dMaterialAlphaMode recomp_d3d_texture_material_alpha_mode(
    uint32_t color_op,
    uint32_t color_arg1,
    uint32_t color_arg2,
    uint32_t alpha_op,
    uint32_t alpha_arg1,
    uint32_t alpha_arg2)
{
    if (color_op == 2u && color_arg1 == 2u && color_arg2 == 1u &&
        alpha_op == 4u && alpha_arg1 == 2u && alpha_arg2 == 0u) {
        return RECOMP_D3D_MATERIAL_ALPHA_MODULATE_TEXTURE;
    }
    if (color_op == 4u && color_arg1 == 2u && color_arg2 == 0u &&
        ((alpha_op == 2u && alpha_arg1 == 0u) ||
         (alpha_op == 3u && alpha_arg2 == 0u))) {
        return RECOMP_D3D_MATERIAL_ALPHA_SELECT_DIFFUSE;
    }
    return RECOMP_D3D_MATERIAL_ALPHA_NONE;
}
