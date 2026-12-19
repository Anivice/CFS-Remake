#include "block_bitmap.h"
#include "volume.h"
#include "journal.h"

#include <cstring>

namespace cfs
{

cfs::BlockBitmapView::BlockBitmapView(char *mapped_area, const uint64_t data_block_numbers)
{
    init_data_array = [&](const uint64_t)->bool
    {
        data_array_ = reinterpret_cast<uint8_t *>(mapped_area);
        return true;
    };

    cfs::Bitmap::init(data_block_numbers);
}

cfs::MirroredBlockBitmap::MirroredBlockBitmap(cfs::Volume *parent_fs_governor, Journal *)
:
    mirror1(parent_fs_governor->block_address(parent_fs_governor->static_info_.data_bitmap_start),
        parent_fs_governor->static_info_.data_table_end - parent_fs_governor->static_info_.data_table_start),
    mirror2(parent_fs_governor->block_address(parent_fs_governor->static_info_.data_bitmap_backup_start),
            parent_fs_governor->static_info_.data_table_end - parent_fs_governor->static_info_.data_table_start),
    parent_fs_governor_(parent_fs_governor)
{
}

bool cfs::MirroredBlockBitmap::get_bit(const uint64_t index)
{
    cfs_assert_simple(index < (parent_fs_governor_->static_info_.data_table_end - parent_fs_governor_->static_info_.data_table_start))
    const auto page_bare = index / (parent_fs_governor_->static_info_.block_size * 8);
    const auto bitmap_01 = parent_fs_governor_->static_info_.data_bitmap_start + page_bare;
    const auto bitmap_02 = parent_fs_governor_->static_info_.data_bitmap_backup_start + page_bare;
    bool map1, map2;
    {
        auto lock1 = parent_fs_governor_->lock(bitmap_01);
        auto lock2 = parent_fs_governor_->lock(bitmap_02);
        map1 = mirror1.get_bit(index);
        map2 = mirror2.get_bit(index);
    }
    if (map1 != map2)
    {
        elog("Filesystem bitmap corrupted at runtime, fsck needed!\n");
        throw cfs::error::filesystem_head_corrupt_and_unable_to_recover();
    }
    return map1;
}

void cfs::MirroredBlockBitmap::set_bit(const uint64_t index, const bool new_bit)
{
    cfs_assert_simple(index < (parent_fs_governor_->static_info_.data_table_end - parent_fs_governor_->static_info_.data_table_start))

    const auto page_bare = index / (parent_fs_governor_->static_info_.block_size * 8);
    const auto bitmap_01 = parent_fs_governor_->static_info_.data_bitmap_start + page_bare;
    const auto bitmap_02 = parent_fs_governor_->static_info_.data_bitmap_backup_start + page_bare;
    auto lock1 = parent_fs_governor_->lock(bitmap_01);
    auto lock2 = parent_fs_governor_->lock(bitmap_02);
    parent_fs_governor_->prepare_block_mutation(bitmap_01);
    parent_fs_governor_->prepare_block_mutation(bitmap_02);
    mirror1.set_bit(index, new_bit);
    mirror2.set_bit(index, new_bit);
    lock1.mark_dirty();
    lock2.mark_dirty();
}
}
