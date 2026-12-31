/* SPDX-License-Identifier: MIT
 * SPIR-V normalization applied to every shader before it reaches the driver.
 *
 * ready_spirv_sink_bitcasts
 *   Rewrites  %b = OpBitcast %vecN_T2 %v          (vector reinterpretation)
 *             %c = OpCompositeExtract %T2 %b i
 *   into      %e = OpCompositeExtract %T1 %v i
 *             %c = OpBitcast %T2 %e                (scalar reinterpretation)
 *
 *   Both forms compute the same value: reinterpreting a vector of N scalars
 *   and taking component i is reinterpreting component i. The scalar form
 *   is what a compiler front end emits for `floatBitsToUint(v.x)`; the vector
 *   form is `floatBitsToUint(v).x`, which translators such as dxil-spirv emit
 *   for integer fields read from a constant buffer declared as float4[].
 *
 *   Why it matters: NVIDIA's proprietary shader compiler (bug 7014466, all
 *   driver branches from 595 to 620, x86-64 and AArch64) aborts the process
 *   when a narrow-integer idiom (for example a 4-bit bit reversal written
 *   with shifts and masks) is fed by the vector form: its optimizer turns
 *   trunc(extractelement(bitcast <4 x float> to <4 x i32>)) into
 *   extractelement(bitcast ... to <32 x i4>), which its integer legalizer
 *   cannot lower ("Instruction not yet supported for illegal integer type").
 *   When the vector is itself loaded from memory (the constant-buffer case),
 *   the component is loaded on its own, at the point of the original load:
 *             %p = OpAccessChain %ptr_T1 %pointer i
 *             %e = OpLoad %T1 %p
 *             %c = OpBitcast %T2 %e
 *   This is what `floatBitsToUint(buffer.v.x)` compiles to, and the form the
 *   compiler handles: with a vector in sight its optimizer puts the vector
 *   reinterpretation back (bitcast(extract(v)) -> extract(bitcast(v))).
 *   Loads with memory operands (alignment, volatile) are left as they are.
 *   The rewrite is not tied to any application or shader, and is valid
 *   SPIR-V with the same meaning on every driver.
 */
#ifndef READY_SPIRV_FIXUP_H
#define READY_SPIRV_FIXUP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* SpvHasResultAndType: the header declares it plain `inline`, which in C
 * emits no definition; give it internal linkage here. */
#define SPV_ENABLE_UTILITY_CODE
#define inline static inline
#include "ThirdParty/spirv/unified1/spirv.h"
#undef inline

/* Returns a malloc'ed module with the rewrite applied and its size in words,
 * or NULL when the module needs no change (or is not well-formed SPIR-V, in
 * which case it is passed on untouched). */
static uint32_t *ready_spirv_sink_bitcasts(const uint32_t *code, size_t words, size_t *out_words, unsigned *out_rewrites)
{
    if (!code || words < 5 || code[0] != SpvMagicNumber) return NULL;
    const uint32_t bound = code[3];
    if (bound == 0 || bound > (1u << 24)) return NULL;
    /* Per id: where it is defined and, for values, its type. */
    uint32_t *defined_at = calloc(bound, sizeof(uint32_t));
    uint32_t *type_of = calloc(bound, sizeof(uint32_t));
    /* Per word offset of a rewritten extract or a split load: index into the
     * work list (plus one). */
    struct ready_spv_extract { uint32_t at, load_at, index, element, pointer, pointer_type, constant; } *extracts = NULL;
    size_t extract_count = 0, extract_capacity = 0;
    uint32_t *rewritten = NULL;
    uint32_t *new_decls = NULL;
    size_t new_decl_words = 0, new_decl_capacity = 0;
    size_t first_function = 0;
    bool well_formed = defined_at && type_of;
    for (size_t at = 5; well_formed && at < words;) {
        const uint32_t count = code[at] >> 16, opcode = code[at] & 0xffff;
        if (count == 0 || at + count > words) { well_formed = false; break; }
        bool has_result = false, has_type = false;
        SpvHasResultAndType((SpvOp)opcode, &has_result, &has_type);
        if (has_result && count > (has_type ? 2u : 1u)) {
            const uint32_t id = code[at + (has_type ? 2 : 1)];
            if (id < bound) { defined_at[id] = (uint32_t)at; type_of[id] = has_type ? code[at + 1] : 0; }
        }
        if (opcode == SpvOpFunction && !first_function) first_function = at;
        at += count;
    }
    if (!well_formed || !first_function) goto done;
#define READY_SPV_OP(id) ((id) < bound && defined_at[id] ? (code[defined_at[id]] & 0xffff) : 0u)
#define READY_SPV_WORD(id, n) (code[defined_at[id] + (n)])
#define READY_SPV_COUNT(id) (code[defined_at[id]] >> 16)
    /* A numeric scalar type's bit width, 0 for anything else. */
#define READY_SPV_SCALAR_BITS(id) \
    ((READY_SPV_OP(id) == SpvOpTypeInt || READY_SPV_OP(id) == SpvOpTypeFloat) && READY_SPV_COUNT(id) >= 3 ? READY_SPV_WORD(id, 2) : 0u)
    uint32_t next_id = bound;
    /* Pass 1: which extracts qualify. */
    for (size_t at = 5; at < words; at += code[at] >> 16) {
        if ((code[at] & 0xffff) != SpvOpCompositeExtract || (code[at] >> 16) != 5) continue;
        const uint32_t result_type = code[at + 1], composite = code[at + 3], index = code[at + 4];
        if (READY_SPV_OP(composite) != SpvOpBitcast || READY_SPV_COUNT(composite) != 4) continue;
        const uint32_t to_vector = READY_SPV_WORD(composite, 1), source = READY_SPV_WORD(composite, 3);
        const uint32_t from_vector = source < bound ? type_of[source] : 0;
        if (READY_SPV_OP(to_vector) != SpvOpTypeVector || READY_SPV_OP(from_vector) != SpvOpTypeVector) continue;
        if (READY_SPV_COUNT(to_vector) != 4 || READY_SPV_COUNT(from_vector) != 4) continue;
        const uint32_t components = READY_SPV_WORD(to_vector, 3);
        if (components != READY_SPV_WORD(from_vector, 3) || index >= components) continue;
        const uint32_t to_scalar = READY_SPV_WORD(to_vector, 2), from_scalar = READY_SPV_WORD(from_vector, 2);
        const uint32_t bits = READY_SPV_SCALAR_BITS(to_scalar);
        if (!bits || bits != READY_SPV_SCALAR_BITS(from_scalar) || to_scalar == from_scalar) continue;
        if (result_type != to_scalar) continue;
        if (extract_count == extract_capacity) {
            const size_t capacity = extract_capacity ? extract_capacity * 2 : 64;
            void *grown = realloc(extracts, capacity * sizeof(*extracts));
            if (!grown) goto done;
            extracts = grown;
            extract_capacity = capacity;
        }
        struct ready_spv_extract *entry = &extracts[extract_count];
        *entry = (struct ready_spv_extract){.at = (uint32_t)at, .index = index};
        /* The vector comes straight from memory: load the component alone. */
        if (READY_SPV_OP(source) == SpvOpLoad && READY_SPV_COUNT(source) == 4) {
            const uint32_t pointer = READY_SPV_WORD(source, 3);
            const uint32_t pointer_type = pointer < bound ? type_of[pointer] : 0;
            if (READY_SPV_OP(pointer_type) == SpvOpTypePointer && READY_SPV_COUNT(pointer_type) == 4 &&
                READY_SPV_WORD(pointer_type, 3) == from_vector) {
                const uint32_t storage = READY_SPV_WORD(pointer_type, 2);
                /* Share the split of the same (load, component). */
                for (size_t i = 0; i < extract_count; ++i)
                    if (extracts[i].load_at == defined_at[source] && extracts[i].index == index) { *entry = extracts[i]; entry->at = (uint32_t)at; break; }
                if (!entry->load_at) {
                    /* A pointer-to-component type and the index constant: reuse declared ones. */
                    uint32_t component_pointer = 0, constant = 0, int_type = 0;
                    for (size_t scan = 5; scan < first_function; scan += code[scan] >> 16) {
                        const uint32_t op = code[scan] & 0xffff, n = code[scan] >> 16;
                        if (op == SpvOpTypePointer && n == 4 && code[scan + 2] == storage && code[scan + 3] == from_scalar)
                            component_pointer = code[scan + 1];
                        else if (op == SpvOpTypeInt && n == 4 && code[scan + 2] == 32 && !int_type)
                            int_type = code[scan + 1];
                        else if (op == SpvOpConstant && n == 4 && code[scan + 3] == index && !constant &&
                                 READY_SPV_OP(code[scan + 1]) == SpvOpTypeInt && READY_SPV_WORD(code[scan + 1], 2) == 32)
                            constant = code[scan + 2];
                    }
                    for (size_t scan = 0; scan + 3 < new_decl_words; scan += new_decls[scan] >> 16) {
                        const uint32_t op = new_decls[scan] & 0xffff;
                        if (op == SpvOpTypePointer && new_decls[scan + 2] == storage && new_decls[scan + 3] == from_scalar)
                            component_pointer = new_decls[scan + 1];
                        else if (op == SpvOpConstant && new_decls[scan + 3] == index)
                            constant = new_decls[scan + 2];
                    }
                    if (new_decl_words + 8 > new_decl_capacity) {
                        const size_t capacity = new_decl_capacity ? new_decl_capacity * 2 : 64;
                        void *grown = realloc(new_decls, capacity * sizeof(uint32_t));
                        if (!grown) goto done;
                        new_decls = grown;
                        new_decl_capacity = capacity;
                    }
                    if (!component_pointer) {
                        component_pointer = next_id++;
                        new_decls[new_decl_words++] = (4u << 16) | SpvOpTypePointer;
                        new_decls[new_decl_words++] = component_pointer;
                        new_decls[new_decl_words++] = storage;
                        new_decls[new_decl_words++] = from_scalar;
                    }
                    if (!constant && int_type) {
                        constant = next_id++;
                        new_decls[new_decl_words++] = (4u << 16) | SpvOpConstant;
                        new_decls[new_decl_words++] = int_type;
                        new_decls[new_decl_words++] = constant;
                        new_decls[new_decl_words++] = index;
                    }
                    if (constant) {
                        entry->load_at = defined_at[source];
                        entry->pointer_type = component_pointer;
                        entry->constant = constant;
                        entry->pointer = next_id++;
                        entry->element = next_id++;
                    }
                }
            }
        }
        if (!entry->load_at) entry->element = next_id++;   /* extract, then reinterpret */
        ++extract_count;
    }
    if (!extract_count || next_id <= bound || next_id >= (1u << 24)) goto done;
    rewritten = malloc((words + new_decl_words + extract_count * 9) * sizeof(uint32_t));
    if (rewritten) {
        size_t out = 5;
        memcpy(rewritten, code, 5 * sizeof(uint32_t));
        for (size_t at = 5; at < words;) {
            const uint32_t count = code[at] >> 16;
            if (at == first_function && new_decl_words) {
                memcpy(rewritten + out, new_decls, new_decl_words * sizeof(uint32_t));
                out += new_decl_words;
            }
            const struct ready_spv_extract *entry = NULL;
            for (size_t i = 0; i < extract_count && !entry; ++i)
                if (extracts[i].at == at) entry = &extracts[i];
            if (entry) {
                if (!entry->load_at) {
                    const uint32_t composite = code[at + 3];
                    const uint32_t source = READY_SPV_WORD(composite, 3);
                    rewritten[out++] = (5u << 16) | SpvOpCompositeExtract;
                    rewritten[out++] = READY_SPV_WORD(type_of[source], 2);
                    rewritten[out++] = entry->element;
                    rewritten[out++] = source;
                    rewritten[out++] = code[at + 4];
                }
                rewritten[out++] = (4u << 16) | SpvOpBitcast;
                rewritten[out++] = code[at + 1];
                rewritten[out++] = code[at + 2];
                rewritten[out++] = entry->element;
            } else {
                memcpy(rewritten + out, code + at, count * sizeof(uint32_t));
                out += count;
                if ((code[at] & 0xffff) == SpvOpLoad)
                    /* Component loads right after the vector load they split. */
                    for (size_t i = 0; i < extract_count; ++i) {
                        if (extracts[i].load_at != at) continue;
                        bool emitted = false;
                        for (size_t j = 0; j < i && !emitted; ++j)
                            emitted = extracts[j].load_at == at && extracts[j].element == extracts[i].element;
                        if (emitted) continue;
                        const uint32_t vector_type = code[at + 1];
                        rewritten[out++] = (5u << 16) | SpvOpAccessChain;
                        rewritten[out++] = extracts[i].pointer_type;
                        rewritten[out++] = extracts[i].pointer;
                        rewritten[out++] = code[at + 3];
                        rewritten[out++] = extracts[i].constant;
                        rewritten[out++] = (4u << 16) | SpvOpLoad;
                        rewritten[out++] = READY_SPV_WORD(vector_type, 2);
                        rewritten[out++] = extracts[i].element;
                        rewritten[out++] = extracts[i].pointer;
                    }
            }
            at += count;
        }
        rewritten[3] = next_id;
        *out_words = out;
        if (out_rewrites) *out_rewrites = (unsigned)extract_count;
    }
#undef READY_SPV_OP
#undef READY_SPV_WORD
#undef READY_SPV_COUNT
#undef READY_SPV_SCALAR_BITS
done:
    free(new_decls);
    free(extracts);
    free(defined_at);
    free(type_of);
    return rewritten;
}

#endif
