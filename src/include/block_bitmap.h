#ifndef CFS_BLOCK_BITMAP_H
#define CFS_BLOCK_BITMAP_H

#include <mutex>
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

        /// get CRC64 of the whole bitmap
        // [[nodiscard]] uint64_t dump_checksum64();
    };

    class MirroredBlockBitmap
    {
        BlockBitmapView mirror1;
        BlockBitmapView mirror2;
        cfs::Volume * parent_fs_governor_;
        Journal * journal_;
        std::mutex dump_mutex_;

    public:
        explicit MirroredBlockBitmap(cfs::Volume * parent_fs_governor, Journal * journal);

        /// Get bit at the specific location
        /// @param index Bit Index
        /// @return The bit at the specific location
        /// @throws cfs::error::assertion_failed Out of bounds
        bool get_bit(uint64_t index);

        /// Set the bit at the specific location
        /// @param index Bit Index
        /// @param new_bit The new bit value
        /// @return NONE
        /// @throws cfs::error::assertion_failed Out of bounds
        void set_bit(uint64_t index, bool new_bit);

        std::vector<uint8_t> dump()
        {
            std::lock_guard lock(dump_mutex_);
            std::vector<uint8_t> ret;
            ret.resize(mirror1.size());
            std::memcpy(ret.data(), mirror1.data(), mirror1.size());
            return ret;
        }
    };
}

#endif // CFS_BLOCK_BITMAP_H
