#ifndef CFS_BLOCK_ALLOCATOR_H
#define CFS_BLOCK_ALLOCATOR_H

#include <cstdint>
#include <mutex>
#include <vector>

#include "block_attribute_table.h"
#include "block_bitmap.h"
#include "journal.h"
#include "volume.h"

make_simple_error_class(no_more_free_spaces)

namespace cfs
{
    class BlockAllocator {
        MirroredBlockBitmap * bitmap_;
        Volume::HeaderAccessor * header_;
        BlockAttributeTable * block_attribute_;
        Journal * journal_;
        std::mutex mutex_;

    public:
        BlockAllocator(
            MirroredBlockBitmap * bitmap,
            Volume::HeaderAccessor * header,
            BlockAttributeTable * block_attribute,
            Journal * journal);

        /// allocate a new block
        /// @return New block index
        /// @throws cfs::error::no_more_free_spaces Space ran out
        [[nodiscard]] uint64_t allocate();

        /// deallocate a block
        /// @param index Block index
        void deallocate(uint64_t index);

        /// dump bitmap data
        [[nodiscard]] std::vector<uint8_t> dump_bitmap() const { return bitmap_->dump(); }

        /// get allocation status of a block
        [[nodiscard]] bool is_allocated(const uint64_t index) const { return bitmap_->get_bit(index); }
    };
}

#endif // CFS_BLOCK_ALLOCATOR_H
