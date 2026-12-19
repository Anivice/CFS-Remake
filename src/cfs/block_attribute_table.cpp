#include "block_attribute_table.h"
#include "volume.h"
#include "utils.h"

namespace cfs
{

cfs::BlockAttributeTable::BlockAttributeTable(Volume *parent_fs_governor,
    Journal *): parent_fs_governor_(parent_fs_governor)
{
    *(uint64_t*)&location_lock_.blocks_ =
        parent_fs_governor->static_info_.data_table_end - parent_fs_governor->static_info_.data_table_start;
    location_lock_.init();
    const auto & info = parent_fs_governor->static_info_;
    const uint64_t attribute_pages = info.data_block_attribute_table_end - info.data_block_attribute_table_start;
    if (attribute_pages * sizeof(AttributePageSeal)
        > (info.attribute_checksum_end - info.attribute_checksum_start) * info.block_size) {
        throw error::invalid_argument("attribute checksum region is too small");
    }
    // A missing or zero seal is corruption, not an invitation to trust or
    // silently re-seal an existing metadata page.
    for (uint64_t page = 0; page < attribute_pages; ++page) {
        verify_attribute_page(page);
    }
}

uint64_t BlockAttributeTable::checksum_block(const uint64_t attribute_page) const noexcept
{
    const auto & info = parent_fs_governor_->static_info_;
    const uint64_t byte = attribute_page * sizeof(AttributePageSeal);
    return info.attribute_checksum_start + byte / info.block_size;
}

AttributePageSeal & BlockAttributeTable::seal(const uint64_t attribute_page) noexcept
{
    const auto & info = parent_fs_governor_->static_info_;
    const uint64_t byte = attribute_page * sizeof(AttributePageSeal);
    return *reinterpret_cast<AttributePageSeal *>(
        parent_fs_governor_->block_address(info.attribute_checksum_start + byte / info.block_size)
        + byte % info.block_size);
}

const AttributePageSeal & BlockAttributeTable::seal(const uint64_t attribute_page) const noexcept
{
    const auto & info = parent_fs_governor_->static_info_;
    const uint64_t byte = attribute_page * sizeof(AttributePageSeal);
    return *reinterpret_cast<const AttributePageSeal *>(
        parent_fs_governor_->block_address(info.attribute_checksum_start + byte / info.block_size)
        + byte % info.block_size);
}

void BlockAttributeTable::verify_attribute_page(const uint64_t attribute_page)
{
    const auto & info = parent_fs_governor_->static_info_;
    const uint64_t page_block = info.data_block_attribute_table_start + attribute_page;
    const uint64_t actual = utils::arithmetic::hash64(
        reinterpret_cast<const uint8_t *>(parent_fs_governor_->block_address(page_block)),
        info.block_size);
    const auto & stored = seal(attribute_page);
    if (stored.magic != cfs_attribute_page_magic || stored.checksum != actual) {
        parent_fs_governor_->report_silent_corruption(
            checksum_block(attribute_page), stored.checksum, actual);
    }
}

void BlockAttributeTable::refresh_attribute_page_seal(const uint64_t attribute_page)
{
    const auto & info = parent_fs_governor_->static_info_;
    const uint64_t page_block = info.data_block_attribute_table_start + attribute_page;
    const uint64_t seal_block = checksum_block(attribute_page);
    // Capture the old checksum-block bytes before changing the seal so an
    // enclosing transaction can roll back both halves together.
    parent_fs_governor_->prepare_block_mutation(seal_block);
    auto & stored = seal(attribute_page);
    stored.magic = cfs_attribute_page_magic;
    stored.checksum = utils::arithmetic::hash64(
        reinterpret_cast<const uint8_t *>(parent_fs_governor_->block_address(page_block)),
        info.block_size);
    parent_fs_governor_->mark_dirty(seal_block);
}

void BlockAttributeTable::initialize_checksum_seals(Volume & volume)
{
    const auto & info = volume.static_info_;
    const uint64_t attribute_pages = info.data_block_attribute_table_end - info.data_block_attribute_table_start;
    for (uint64_t page = 0; page < attribute_pages; ++page) {
        uint64_t checksum = 0;
        {
            const auto attribute_lock = volume.lock(info.data_block_attribute_table_start + page);
            checksum = utils::arithmetic::hash64(
                reinterpret_cast<const uint8_t *>(attribute_lock.data()), info.block_size);
        }
        const uint64_t byte = page * sizeof(AttributePageSeal);
        const uint64_t seal_block = info.attribute_checksum_start + byte / info.block_size;
        auto seal_lock = volume.lock(seal_block);
        auto * target = reinterpret_cast<AttributePageSeal *>(
            seal_lock.mutable_data() + byte % info.block_size);
        target->magic = cfs_attribute_page_magic;
        target->checksum = checksum;
    }
}

cfs::BlockAttributeTable::LockedEntry::LockedEntry(
    BlockAttributeTable *parent,
    const uint64_t index)
:
    parent_(parent), index_(index)
{
    parent->location_lock_.lock(index);
    try {
        const auto offset = index * sizeof(BlockAttribute);
        const auto in_page_offset = offset % parent->parent_fs_governor_->static_info_.block_size;
        page_ = offset / parent->parent_fs_governor_->static_info_.block_size
            + parent->parent_fs_governor_->static_info_.data_block_attribute_table_start;
        cfs_assert_simple(parent->parent_fs_governor_->static_info_.data_block_attribute_table_start <= page_
            && page_ < parent->parent_fs_governor_->static_info_.data_block_attribute_table_end);
        const uint64_t attribute_page = page_
            - parent->parent_fs_governor_->static_info_.data_block_attribute_table_start;
        parent->verify_attribute_page(attribute_page);
        // The caller edits through this pointer. Capture the page before exposing
        // it so a failed filesystem operation can restore its metadata too.
        parent->parent_fs_governor_->prepare_block_mutation(page_);
        data_ = reinterpret_cast<BlockAttribute *>(
            parent->parent_fs_governor_->block_address(page_) + in_page_offset);
        before_ = *data_;
    } catch (...) {
        // A failed constructor never runs ~LockedEntry().
        parent->location_lock_.unlock(index);
        throw;
    }
}

cfs::BlockAttributeTable::LockedEntry::~LockedEntry()
{
    try {
        if (std::memcmp(&before_, data_, sizeof(BlockAttribute)) != 0) {
            const uint64_t attribute_page = page_
                - parent_->parent_fs_governor_->static_info_.data_block_attribute_table_start;
            parent_->refresh_attribute_page_seal(attribute_page);
            parent_->parent_fs_governor_->mark_dirty(page_);
        }
    } catch (...) {
    }
    parent_->location_lock_.unlock(index_);
}
}
