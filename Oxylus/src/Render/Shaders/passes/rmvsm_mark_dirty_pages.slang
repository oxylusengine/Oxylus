import common;
import gpu;
import rmvsm;

struct ShaderParameters {
    RWTexture2DArray<u32, 1, ImageFormat::R32UI> page_tables;

    RWStructuredBuffer<DispatchIndirectCommand> clear_cmd;
    RWStructuredBuffer<VSMPageAllocator> allocator;
    RWStructuredBuffer<u32> clipmap_dirty_flags;
    StructuredBuffer<VirtualClipmap> clipmaps;
    RWStructuredBuffer<u32> dirty_tiles;
    StructuredBuffer<u32> page_dirty_rects;
};

[[shader("compute")]]
[[numthreads(16, 16, 1)]]
func cs_main(
    u32x3 thread_id : SV_DispatchThreadID,
    uniform ParameterBlock<ShaderParameters> params,
    uniform VSMContext ctx
) -> void {
    if (any(thread_id.xy >= ctx.get_page_table_extent().xy)) {
        return;
    }

    var page = VSMPageMetadata(params.page_tables.Load(thread_id));
    let last_texel = ctx.last_page_texel();
    var rect = u32x4(0u, 0u, last_texel, last_texel);
    if (page.is_backed() && !page.is_dirty() && page.is_invalidated()) {
        if (!page.is_visible()) {
            params.page_tables.Store(thread_id, 0u);
            return;
        }

        let invalidated_rect = vsm_load_page_rect(
            params.page_dirty_rects,
            ctx.page_rect_word(thread_id.z, thread_id.xy),
            last_texel
        );
        let is_rect_empty = any(invalidated_rect.xy > invalidated_rect.zw);
        rect = select(is_rect_empty, rect, invalidated_rect);

        page.set_dirty(true);
        params.page_tables.Store(thread_id, page.data);
    }

    if (page.is_backed() && page.is_dirty()) {
        let physical_coords = page.get_physical_coords(ctx.physcial_page_table_size, ctx.page_size);
        push_dirty_physical_page(params.allocator[0], physical_coords, vsm_pack_page_rect(rect));
        __atomic_add(params.clear_cmd[0].z, 1, MemoryOrder::Relaxed);
        __atomic_max(params.clipmap_dirty_flags[thread_id.z], 1u, MemoryOrder::Relaxed);

        let clipmap = params.clipmaps[thread_id.z];
        let virtual_page = u32x2(com::mod(i32x2(thread_id.xy) - clipmap.page_offset, ctx.page_table_size));
        let page_texel_origin = virtual_page * u32(ctx.page_size);
        let texel_rect = u32x4(page_texel_origin + rect.xy, page_texel_origin + rect.zw);
        vsm_mark_dirty_virtual_texels(params.dirty_tiles, thread_id.z, virtual_page, texel_rect, ctx.last_virtual_texel());
    }
}
