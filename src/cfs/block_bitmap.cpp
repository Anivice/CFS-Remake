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
        data_array_ = (uint8_t*)mapped_area;
        return true;
    };

    cfs::Bitmap::init(data_block_numbers);
}

// uint64_t cfs::BlockBitmapView::dump_checksum64()
// {
    // std::lock_guard lock_(this->overall_mtx_);
    // return cfs::utils::arithmetic::hash64(data_array_, bytes_required_);
// }

cfs::MirroredBlockBitmap::MirroredBlockBitmap(cfs::Volume *parent_fs_governor, Journal * journal)
:
    mirror1(parent_fs_governor->block_address(parent_fs_governor->static_info_.data_bitmap_start),
        parent_fs_governor->static_info_.data_table_end - parent_fs_governor->static_info_.data_table_start),
    mirror2(parent_fs_governor->block_address(parent_fs_governor->static_info_.data_bitmap_backup_start),
            parent_fs_governor->static_info_.data_table_end - parent_fs_governor->static_info_.data_table_start),
    parent_fs_governor_(parent_fs_governor),
    journal_(journal)
{
}

bool cfs::MirroredBlockBitmap::get_bit(const uint64_t index)
{
    cfs_assert_simple(index < (parent_fs_governor_->static_info_.data_table_end - parent_fs_governor_->static_info_.data_table_start))
    // huge multipage state lock (really slow, so it'd better be in cache pool)
    const auto page_bare = index / (parent_fs_governor_->static_info_.block_size * 8);
    const auto bitmap_01 = parent_fs_governor_->static_info_.data_bitmap_start + page_bare;
    const auto bitmap_02 = parent_fs_governor_->static_info_.data_bitmap_backup_start + page_bare;
    bool map1, map2;
    {
        auto lock1 = parent_fs_governor_->lock(bitmap_01);
        auto lock2 = parent_fs_governor_->lock(bitmap_02);
        map1 = mirror1.get_bit(index, false);
        map2 = mirror2.get_bit(index, false);
    }
    if (map1 != map2)
    {
        elog("Filesystem bitmap corrupted at runtime, fsck needed!\n");
        journal_->push_action(CorruptionDetected, BitmapMirrorInconsistent);
        elog("Cannot recover from fatal fault\n");
        throw cfs::error::filesystem_head_corrupt_and_unable_to_recover();
    }

    // small_cache_.set_fast_cache(index, map1);
    return map1;
}

void cfs::MirroredBlockBitmap::set_bit(const uint64_t index, const bool new_bit)
{
    cfs_assert_simple(index < (parent_fs_governor_->static_info_.data_table_end - parent_fs_governor_->static_info_.data_table_start))

    std::lock_guard lock(dump_mutex_);
    bool success = false;
    const auto original = this->get_bit(index);
    CFS_TRANSACTION(journal_, success, FilesystemBitmapModification, original, new_bit, index);
    const auto page_bare = index / (parent_fs_governor_->static_info_.block_size * 8);
    const auto bitmap_01 = parent_fs_governor_->static_info_.data_bitmap_start + page_bare;
    const auto bitmap_02 = parent_fs_governor_->static_info_.data_bitmap_backup_start + page_bare;
    auto lock1 = parent_fs_governor_->lock(bitmap_01);
    auto lock2 = parent_fs_governor_->lock(bitmap_02);
    mirror1.set_bit(index, new_bit, false);
    mirror2.set_bit(index, new_bit, false);
    parent_fs_governor_->mark_dirty(bitmap_01);
    parent_fs_governor_->mark_dirty(bitmap_02);
    success = true;
}
}
