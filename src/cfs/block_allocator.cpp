#include "block_allocator.h"
#include "volume.h"
#include "block_attribute_table.h"
#include "block_bitmap.h"
#include "journal.h"
#include "error.h"

namespace cfs
{

cfs::BlockAllocator::BlockAllocator(
    MirroredBlockBitmap *bitmap,
    Volume::HeaderAccessor *header,
    BlockAttributeTable *block_attribute,
    Journal *)
: bitmap_(bitmap), header_(header), block_attribute_(block_attribute)
{
}

uint64_t cfs::BlockAllocator::allocate()
{
    const auto static_info = header_->get_static_info();
    const auto map_size = static_info.data_table_end - static_info.data_table_start;

    auto allocate_at_this_index = [&](const uint64_t index) -> uint64_t
    {
        bitmap_->set_bit(index, true);
        block_attribute_->clear(index, {
            .block_status = BlockStatus::Available,
            .block_type = BlockType::CowRedundancy,
            .checksum_sealed = 0,
            .allocation_oom_scan_per_refresh_count = 0,
            .block_checksum = 0
        });
        // The header field is a scanning hint only. It is updated with the
        // same block lock / transaction that owns this allocation.
        header_->set_info<LastAllocatedBlockField>(index);
        return index;
    };

    for (const uint64_t start : {
            header_->get_info<LastAllocatedBlockField>() + 1,
            uint64_t(0) }) {
        for (uint64_t i = start; i < map_size; ++i) {
            if (!bitmap_->get_bit(i)) return allocate_at_this_index(i);
        }
    }

    // Old CoW pages may well still be reachable from a snapshot. Reclaiming
    // them from an allocation hint alone is unsafe; ownership-aware offline
    // maintenance is the only place allowed to release them.
    throw error::no_more_free_spaces();
}

void cfs::BlockAllocator::deallocate(const uint64_t index)
{
    const auto attr = block_attribute_->get(index);
    if (attr.block_status == BlockStatus::Available) {
        block_attribute_->set<BlockTypeField>(index, BlockType::CowRedundancy);
    }
}
}
