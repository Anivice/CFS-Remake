#ifndef CFS_BLOCK_BITMAP_H
#define CFS_BLOCK_BITMAP_H

#include <vector>

#include "bitmap.h"
#include "cfs_format.h"

namespace cfs
{
class Volume;
class Journal;
    class BlockBitmapView : public Bitmap
    {
    public:
        explicit BlockBitmapView(char * mapped_area, uint64_t data_block_numbers);

        [[nodiscard]] void * data() const { return this->data_array_; }
        [[nodiscard]] uint64_t size() const { return this->bytes_required_; }
    };

    /// Two on-disk copies of the allocation bitmap.  Each bit access is
    /// protected by the block locks of the bitmap pages it reads/writes.
    class MirroredBlockBitmap
    {
        BlockBitmapView mirror1;
        BlockBitmapView mirror2;
        cfs::Volume * parent_fs_governor_;

    public:
        explicit MirroredBlockBitmap(cfs::Volume * parent_fs_governor, Journal * journal);

        bool get_bit(uint64_t index);
        void set_bit(uint64_t index, bool new_bit);

        std::vector<uint8_t> dump()
        {
            std::vector<uint8_t> ret;
            ret.resize(mirror1.size());
            std::memcpy(ret.data(), mirror1.data(), mirror1.size());
            return ret;
        }
    };
}

#endif // CFS_BLOCK_BITMAP_H
