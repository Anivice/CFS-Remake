#ifndef CFS_BLOCK_ALLOCATOR_H
#define CFS_BLOCK_ALLOCATOR_H

#include <cstdint>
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

    public:
        BlockAllocator(
            MirroredBlockBitmap * bitmap,
            Volume::HeaderAccessor * header,
            BlockAttributeTable * block_attribute,
            Journal * journal);

        /// Allocate a previously free block. Protected by the filesystem's
        /// root/inode block locks, so no second userspace mutex is needed.
        [[nodiscard]] uint64_t allocate();

        /// Drop an active reference. A snapshot-owned block is left frozen.
        void deallocate(uint64_t index);

        [[nodiscard]] std::vector<uint8_t> dump_bitmap() const { return bitmap_->dump(); }
        [[nodiscard]] bool is_allocated(const uint64_t index) const { return bitmap_->get_bit(index); }
    };
}

#endif // CFS_BLOCK_ALLOCATOR_H
