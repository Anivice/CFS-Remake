#include "block_attribute_table.h"
#include "volume.h"

namespace cfs
{

cfs::BlockAttributeTable::BlockAttributeTable(Volume *parent_fs_governor,
    Journal *): parent_fs_governor_(parent_fs_governor)
{
    *(uint64_t*)&location_lock_.blocks_ =
        parent_fs_governor->static_info_.data_table_end - parent_fs_governor->static_info_.data_table_start;
    location_lock_.init();
}

cfs::BlockAttributeTable::LockedEntry::LockedEntry(
    BlockAttributeTable *parent,
    const uint64_t index)
:
    parent_(parent), index_(index)
{
    parent->location_lock_.lock(index);
    const auto offset = index * sizeof(BlockAttribute);
    const auto in_page_offset = offset % parent->parent_fs_governor_->static_info_.block_size;
    page_ = offset / parent->parent_fs_governor_->static_info_.block_size
        + parent->parent_fs_governor_->static_info_.data_block_attribute_table_start;
    cfs_assert_simple(parent->parent_fs_governor_->static_info_.data_block_attribute_table_start <= page_
        && page_ < parent->parent_fs_governor_->static_info_.data_block_attribute_table_end);
    // location_lock_ serialises all logical attribute indexes.  Filesystem
    // mutations are already serialised by the root inode block lock.
    data_ = reinterpret_cast<BlockAttribute *>(
        parent->parent_fs_governor_->block_address(page_) + in_page_offset);
    before_ = *data_;
}

cfs::BlockAttributeTable::LockedEntry::~LockedEntry()
{
    try {
        if (std::memcmp(&before_, data_, sizeof(BlockAttribute)) != 0) {
            parent_->parent_fs_governor_->mark_dirty(page_);
        }
    } catch (...) {
    }
    parent_->location_lock_.unlock(index_);
}
}
