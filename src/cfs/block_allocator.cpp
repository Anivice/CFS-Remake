#include "block_allocator.h"
#include "volume.h"
#include "block_attribute_table.h"
#include "block_bitmap.h"
#include "journal.h"
#include "error.h"

#include <algorithm>
#include <map>
#include <ranges>

namespace cfs
{

cfs::BlockAllocator::BlockAllocator(
    MirroredBlockBitmap *bitmap,
    Volume::HeaderAccessor *header,
    BlockAttributeTable *block_attribute,
    Journal *journal)
: bitmap_(bitmap), header_(header), block_attribute_(block_attribute), journal_(journal)
{
}

uint64_t cfs::BlockAllocator::allocate()
{
    std::lock_guard<std::mutex> allocation_lock(mutex_);
    const auto static_info = header_->get_static_info();
    const auto map_size = static_info.data_table_end - static_info.data_table_start;
    bool operation_success = true;
    CFS_TRANSACTION(journal_, operation_success, GlobalTransaction_AllocateBlock);

    auto allocate_at_this_index = [&](const uint64_t index)
    {
        bitmap_->set_bit(index, true);
        block_attribute_->clear(index, {
            .block_status = BlockStatus::Available,
            .block_type = BlockType::CowRedundancy,
            .block_type_cow = 0,
            .allocation_oom_scan_per_refresh_count = 0,
            .index_node_referencing_number = 1,
            .block_checksum = 0
        });
    };

    auto refresh_allocate = [&](bool & success, const uint64_t start, const uint64_t end)
    {
        /// start from 0
        for (uint64_t i = start; i < end; ++i)
        {
            if (!bitmap_->get_bit(i)) {
                /// get one
                /// record last allocated position
                header_->set_info<LastAllocatedBlockField>(i);
                // allocate
                allocate_at_this_index(i);
                success = true;
                return i;
            }
        }

        success = false;
        return 0ul;
    };

    auto fully_allocate_by_running_through = [&]->uint64_t
    {
        bool success;
        if (const uint64_t ret = refresh_allocate(success, 0, map_size); !success)
        {
            // not found
            /// Record OOM refresh
            for (uint64_t i = 0; i < map_size; ++i)
            {
                if (bitmap_->get_bit(i)) {
                    block_attribute_->inc<OomScanCountField>(i);
                }
            }

            /// deallocate oldest redundancies
            uint64_t oldest = 0;
            std::map < uint64_t, uint64_t > scanned_cow_blocks;
            for (uint64_t i = 0; i < map_size; ++i)
            {
                if (bitmap_->get_bit(i))
                {
                    if (const auto attr = block_attribute_->get(i);
                        attr.block_type == BlockType::CowRedundancy || attr.index_node_referencing_number == 0)
                    {
                        const auto refresh = block_attribute_->get<OomScanCountField>(i);
                        if (oldest < refresh) oldest = refresh;
                        scanned_cow_blocks[i] = refresh;
                    }
                }
            }

            /// remove oldest ones
            std::ranges::for_each(scanned_cow_blocks, [&](const std::pair<uint64_t, uint64_t> & block)
            {
                if (block.second >= oldest / 2) {
                    bitmap_->set_bit(block.first, false);
                }
            });

            // run the allocator again
            if (const auto ret_again = refresh_allocate(success, 0, map_size); !success) {
                journal_->push_action(FilesystemBlockExhausted);
                // still, no free blocks, report the filesystem as fully occupied
                operation_success = false;
                throw error::no_more_free_spaces();
            } else {
                return ret_again; // found one
            }
        }
        else {
            return ret; // found
        }
    };

    if (header_->get_info<LastAllocatedBlockField>() + 1 < map_size)
    {
        bool success;
        if (const auto ret = refresh_allocate(
            success,
            header_->get_info<LastAllocatedBlockField>() + 1,
            map_size); success)
        {
            return ret;
        }
    }

    return fully_allocate_by_running_through();
}

void cfs::BlockAllocator::deallocate(const uint64_t index)
{
    std::lock_guard<std::mutex> allocation_lock(mutex_);
    // cfs_assert_simple(index != 0);
    bool success = false;
    CFS_TRANSACTION(journal_, success, GlobalTransaction_DeallocateBlock, index);

    const auto attr = block_attribute_->get(index);
    if (attr.block_status == BlockStatus::Available && attr.index_node_referencing_number <= 1) {
        block_attribute_->move<BlockTypeField, BlockTypeCowField>(index);
        block_attribute_->set<BlockTypeField>(index, BlockType::CowRedundancy);
    } else {
        block_attribute_->dec<RefCountField>(index);
    }
    success = true;
}
}
