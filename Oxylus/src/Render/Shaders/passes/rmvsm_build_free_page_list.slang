import common;
import gpu;
import rmvsm;

// the count pass sizes the eviction buckets, the place pass writes each evictable page into its bucket
[[vk::constant_id(0)]] const bool IS_PLACE_PASS = false;

[[vk::binding(0)]] RWStructuredBuffer<VSMPageAllocator> allocator;
[[vk::binding(1)]] StructuredBuffer<u32> page_owners;
// counts in the first VSM_EVICTION_BUCKET_COUNT words, place cursors in the next ones
[[vk::binding(2)]] RWStructuredBuffer<u32> eviction_buckets;
[[vk::binding(3)]] Texture2DArray<u32> page_tables;
[[vk::binding(4)]] Texture2DArray<u32> pointspot_page_tables_mip0;
[[vk::binding(5)]] Texture2DArray<u32> pointspot_page_tables_mip1;
[[vk::binding(6)]] Texture2DArray<u32> pointspot_page_tables_mip2;
[[vk::binding(7)]] Texture2DArray<u32> pointspot_page_tables_mip3;
[[vk::binding(8)]] Texture2DArray<u32> pointspot_page_tables_mip4;
[[vk::binding(9)]] Texture2DArray<u32> pointspot_page_tables_mip5;

func is_in_table(in Texture2DArray<u32> table, i32x3 address) -> bool {
    var width = 0u;
    var height = 0u;
    var layers = 0u;
    table.GetDimensions(width, height, layers);
    return all(address >= 0) && all(u32x3(address) < u32x3(width, height, layers));
}

// the owner's entry, or 0 when the owner is gone or out of range
func load_owner_entry(in VSMPageOwner owner) -> u32 {
    if (!owner.is_valid) {
        return 0u;
    }

    switch (owner.mip) {
        case -1: return is_in_table(page_tables, owner.address) ? page_tables.Load(i32x4(owner.address, 0)) : 0u;
        case 0: return is_in_table(pointspot_page_tables_mip0, owner.address) ? pointspot_page_tables_mip0.Load(i32x4(owner.address, 0)) : 0u;
        case 1: return is_in_table(pointspot_page_tables_mip1, owner.address) ? pointspot_page_tables_mip1.Load(i32x4(owner.address, 0)) : 0u;
        case 2: return is_in_table(pointspot_page_tables_mip2, owner.address) ? pointspot_page_tables_mip2.Load(i32x4(owner.address, 0)) : 0u;
        case 3: return is_in_table(pointspot_page_tables_mip3, owner.address) ? pointspot_page_tables_mip3.Load(i32x4(owner.address, 0)) : 0u;
        case 4: return is_in_table(pointspot_page_tables_mip4, owner.address) ? pointspot_page_tables_mip4.Load(i32x4(owner.address, 0)) : 0u;
        case 5: return is_in_table(pointspot_page_tables_mip5, owner.address) ? pointspot_page_tables_mip5.Load(i32x4(owner.address, 0)) : 0u;
        default: return 0u;
    }
}

[[shader("compute")]]
[[numthreads(64, 1, 1)]]
func cs_main(
    u32 thread_id : SV_DispatchThreadID,
    uniform u32 physical_page_count,
) -> void {
    let is_page = thread_id < physical_page_count;
    var is_free = false;
    var is_evictable = false;
    var bucket = 0u;
    if (is_page) {
        let entry = VSMPageMetadata(load_owner_entry(vsm_unpack_page_owner(page_owners[thread_id])));
        let is_owned = entry.is_backed() && entry.get_physical_address() == thread_id;
        is_free = !is_owned;
        is_evictable = is_owned && !entry.is_visible();
        bucket = vsm_eviction_bucket(entry.get_age());
    }

    if (IS_PLACE_PASS) {
        if (is_evictable) {
            var base = 0u;
            for (var i = 0u; i < bucket; i++) {
                base += eviction_buckets[i];
            }

            let offset = __atomic_add(eviction_buckets[VSM_EVICTION_BUCKET_COUNT + bucket], 1u, MemoryOrder::Relaxed);
            allocator[0].evictable_page_list[base + offset] = thread_id;
        }

        return;
    }

    if (is_evictable) {
        __atomic_add(eviction_buckets[bucket], 1u, MemoryOrder::Relaxed);
        __atomic_add(allocator[0].evictable_page_count, 1u, MemoryOrder::Relaxed);
    }

    let local_offset = WavePrefixCountBits(is_free);
    let wave_total = WaveActiveCountBits(is_free);

    var wave_base = 0u;
    if (WaveIsFirstLane()) {
        wave_base = reserve_free_page_slots(allocator[0], wave_total);
    }
    wave_base = WaveReadLaneFirst(wave_base);

    if (is_free) {
        allocator[0].free_page_list[wave_base + local_offset] = thread_id;
    }
}
