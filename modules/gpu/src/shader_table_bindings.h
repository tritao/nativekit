#ifndef NATIVEKIT_SHADER_TABLE_BINDINGS_H
#define NATIVEKIT_SHADER_TABLE_BINDINGS_H

#include "nativekit_gpu_shader_table.h"
#include "sokol_gfx.h"

// The builder validates the logical slots before the table supplies the registers.
static inline void shader_table_apply_bindings(sg_shader_desc *desc,
                                                const nkgpu_shader_table_entry *entry) {
    for (uint32_t i = 0; i < entry->block_count; ++i) {
        const nkgpu_shader_table_block *block = &entry->blocks[i];
        sg_shader_uniform_block *uniform = &desc->uniform_blocks[block->slot];
        uniform->hlsl_register_b_n = (uint8_t)block->binding;
        uniform->msl_buffer_n = (uint8_t)block->binding;
    }
    for (uint32_t i = 0; i < entry->texture_count; ++i) {
        const nkgpu_shader_table_texture *row = &entry->textures[i];
        sg_shader_texture_view *texture = &desc->views[row->view].texture;
        sg_shader_sampler *sampler = &desc->samplers[row->sampler];
        texture->hlsl_register_t_n = (uint8_t)row->view_binding;
        texture->msl_texture_n = (uint8_t)row->view_binding;
        sampler->hlsl_register_s_n = (uint8_t)row->sampler_binding;
        sampler->msl_sampler_n = (uint8_t)row->sampler_binding;
    }
}

#endif
