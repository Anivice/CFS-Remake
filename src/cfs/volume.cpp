#include "volume.h"
#include "cfs_format.h"
#include "error.h"
#include "utils.h"

#include <cstring>
#include <map>
#include <ranges>
#include <vector>

namespace cfs
{

void cfs::Volume::BlockLockTable::LockBitmap::create(const uint64_t size)
{
    init_data_array = [&](const uint64_t bytes)->bool
    {
        try {
            data.resize(bytes, 0);
            data_array_ = data.data();
            return true;
        }
        catch (cfs::error::assertion_failed &) {
            throw;
        }
        catch (...) {
            return false;
        }
    };

    cfs::Bitmap::init(size);
}

uint64_t superblock_checksum(const Superblock & superblock) noexcept
{
    Superblock copy = superblock;
    copy.checksum = 0;
    return utils::arithmetic::hash64(reinterpret_cast<const uint8_t *>(&copy), sizeof(copy));
}

void seal_superblock(Superblock & superblock) noexcept
{
    superblock.checksum = 0;
    superblock.checksum = superblock_checksum(superblock);
}

cfs::Superblock::RuntimeInfo cfs::Volume::HeaderAccessor::load()
{
    return fs_head->runtime_info;
}

void cfs::Volume::HeaderAccessor::set(const Superblock::RuntimeInfo & info)
{
    Superblock updated = *fs_head;
    updated.runtime_info = info;
    ++updated.generation;
    seal_superblock(updated);

    const auto & block_count = parent_->static_info_.blocks;
    for (uint64_t i = 0; i < cfs_header_copies; ++i) {
        const uint64_t block = i < cfs_header_copies_per_side
            ? i
            : block_count - cfs_header_copies_per_side + (i - cfs_header_copies_per_side);
        auto * destination = reinterpret_cast<Superblock *>(parent_->block_address(block));
        *destination = updated;
        parent_->mark_dirty(block);
    }
    fs_head = reinterpret_cast<Superblock *>(parent_->block_address(0));
}

cfs::Superblock cfs::Volume::HeaderAccessor::get_info()
{
    std::lock_guard lock(mtx_);
    return *fs_head;
}

void cfs::Volume::BlockLockTable::lock(const uint64_t index)
{
    auto try_acquire_lock = [&]->bool
    {
        std::lock_guard lock(bitmap_mtx_);
        // release_block_id_this_time = UINT64_MAX;
        if (bitmap.get_bit(index, false)) {
            return false;
        }

        bitmap.set_bit(index, true, false);
        return true;
    };

    while (!try_acquire_lock())
    {
        std::unique_lock<std::mutex> lock(bitmap_mtx_);
        cv.wait(lock, [&]->bool { return !bitmap.get_bit(index, false); });
    }
}

void cfs::Volume::BlockLockTable::unlock(const uint64_t index)
{
    try {
        std::lock_guard lock(bitmap_mtx_);
        bitmap.set_bit(index, false, false);
        // release_block_id_this_time = index;
    }
    catch (cfs::error::assertion_failed &) {
        throw;
    }
    catch (...) {
    }
    cv.notify_all();
}

namespace
{
    bool geometry_is_valid(const Superblock & superblock) noexcept
    {
        const auto & info = superblock.static_info;
        if (info.block_size < 512 || (info.block_size & (info.block_size - 1)) != 0) return false;
        if (info.blocks <= cfs_header_copies) return false;
        if (info.data_bitmap_start != cfs_header_copies_per_side) return false;
        if (!(info.data_bitmap_start < info.data_bitmap_end
            && info.data_bitmap_end == info.data_bitmap_backup_start
            && info.data_bitmap_backup_start < info.data_bitmap_backup_end
            && info.data_bitmap_backup_end == info.data_block_attribute_table_start
            && info.data_block_attribute_table_start < info.data_block_attribute_table_end
            && info.data_block_attribute_table_end == info.data_table_start
            && info.data_table_start < info.data_table_end
            && info.data_table_end == info.journal_start
            && info.journal_start < info.journal_end
            && info.journal_end == info.blocks - cfs_header_copies_per_side)) return false;
        return info.journal_start < info.blocks - cfs_header_copies_per_side;
    }

    bool is_valid_copy(const Superblock & superblock) noexcept
    {
        return superblock.magic == cfs_magic_number
            && superblock.format_version == cfs_disk_format_version
            && superblock.header_size == cfs_header_size
            && superblock.checksum == superblock_checksum(superblock)
            && geometry_is_valid(superblock);
    }
}

cfs::Volume::Volume(std::unique_ptr<VolumeStorage> storage)
    : storage_(std::move(storage)), static_info_({})
{
    if (!storage_) {
        throw error::invalid_argument("Volume storage must not be null");
    }

    const auto storage_size = storage_->size();
    if (storage_size < sizeof(Superblock)) {
        throw error::cannot_even_read_cfs_header_in_that_small_tiny_file();
    }

    // Header copies live at the first and last four block addresses.  Locate
    // one valid copy first (normally copy zero); only then is block size known.
    const Superblock * first_valid = nullptr;
    bool saw_magic = false;
    for (uint64_t offset = 0; offset + sizeof(Superblock) <= storage_size; offset += 512) {
        const auto * candidate = reinterpret_cast<const Superblock *>(storage_->data() + offset);
        if (candidate->magic == cfs_magic_number) saw_magic = true;
        if (is_valid_copy(*candidate)) {
            first_valid = candidate;
            break;
        }
    }

    if (first_valid == nullptr) {
        if (saw_magic) throw error::filesystem_head_corrupt_and_unable_to_recover();
        throw error::not_even_a_cfs_filesystem();
    }

    const auto block_size = first_valid->static_info.block_size;
    const auto block_count = first_valid->static_info.blocks;

    std::vector<Superblock> valid_copies;
    std::vector<uint64_t> valid_blocks;
    for (uint64_t i = 0; i < cfs_header_copies; ++i) {
        const uint64_t block = i < cfs_header_copies_per_side
            ? i
            : block_count - cfs_header_copies_per_side + (i - cfs_header_copies_per_side);
        const uint64_t offset = block * block_size;
        if (offset + sizeof(Superblock) > storage_size) continue;
        Superblock copy{};
        std::memcpy(&copy, storage_->data() + offset, sizeof(copy));
        if (is_valid_copy(copy)) {
            valid_copies.push_back(copy);
            valid_blocks.push_back(block);
        }
    }

    // Four copies at the head and four at the tail.  A candidate needs a
    // strict majority (at least five of eight) to be accepted.  A torn crash
    // image without a majority is left to fsck instead of guessing.
    std::size_t winner = valid_copies.size();
    for (std::size_t i = 0; i < valid_copies.size(); ++i) {
        std::size_t votes = 0;
        for (std::size_t j = 0; j < valid_copies.size(); ++j) {
            if (std::memcmp(&valid_copies[i], &valid_copies[j], sizeof(Superblock)) == 0) ++votes;
        }
        if (votes >= (cfs_header_copies / 2 + 1)) {
            winner = i;
            break;
        }
    }
    if (winner == valid_copies.size()) {
        throw error::filesystem_head_corrupt_and_unable_to_recover();
    }

    const Superblock & canonical = valid_copies[winner];
    *const_cast<Superblock::StaticInfo *>(&static_info_) = canonical.static_info;

    header.parent_ = this;
    header.fs_head = reinterpret_cast<Superblock *>(storage_->data() + valid_blocks[winner] * block_size);
    *const_cast<uint64_t *>(&bitlocker_.blocks_) = static_info_.blocks;
    bitlocker_.init();

    // Update the runtime state and write every copy with a new generation.
    // This also repairs the minority/invalid copies after a majority vote.
    decltype(Superblock::RuntimeInfo::flags) flags = { .clean = 0 };
    static_assert(sizeof(flags) == sizeof(uint64_t));
    header.set_info<cfs::RuntimeFlagsField>(*reinterpret_cast<uint64_t *>(&flags));
    header.set_info<MountTimestampField>(utils::get_timestamp());
}

char * cfs::Volume::block_address(const uint64_t index) noexcept
{
    return storage_->data() + index * static_info_.block_size;
}

void cfs::Volume::mark_dirty(const uint64_t index)
{
    cfs_assert_simple(index < static_info_.blocks);
    std::lock_guard lock(dirty_mutex_);
    dirty_blocks_.insert(index);
}

void cfs::Volume::sync()
{
    std::set<uint64_t> blocks;
    {
        std::lock_guard lock(dirty_mutex_);
        blocks.swap(dirty_blocks_);
    }

    auto next = blocks.begin();
    try {
        for (; next != blocks.end(); ++next) {
            storage_->sync(*next * static_info_.block_size, static_info_.block_size);
        }
    } catch (...) {
        std::lock_guard lock(dirty_mutex_);
        dirty_blocks_.insert(next, blocks.end());
        throw;
    }
}

cfs::Volume::BlockLock cfs::Volume::lock(const uint64_t index)
{
    cfs_assert_simple(index < static_info_.blocks);
    return { this, block_address(index), index, static_info_.block_size };
}

cfs::Volume::~Volume() noexcept
{
    try {
        decltype(Superblock::RuntimeInfo::flags) flags = { .clean = 1 };
        static_assert(sizeof(flags) == sizeof(uint64_t));
        header.set_info<cfs::RuntimeFlagsField>(*reinterpret_cast<uint64_t *>(&flags));
        sync();
    } catch (std::exception & e) {
        elog(e.what(), "\n");
    }
}
}
