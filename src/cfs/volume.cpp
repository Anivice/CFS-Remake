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

cfs::Superblock::RuntimeInfo cfs::Volume::HeaderAccessor::load()
{
    auto blk0 = parent_->lock(0);
    auto blk_last = parent_->lock(tailing_header_blk_id_);
    const auto ret = fs_head->runtime_info;
    return ret;
}

void cfs::Volume::HeaderAccessor::set(const Superblock::RuntimeInfo & info)
{
    // first, lock both
    auto blk0 = parent_->lock(0);
    auto blk_last = parent_->lock(tailing_header_blk_id_);

    // then, cow
    fs_head->runtime_info_cow = fs_head->runtime_info;
    fs_end->runtime_info_cow = fs_end->runtime_info;

    // then, we load in
    fs_head->runtime_info = info;
    fs_end->runtime_info = info;

    parent_->mark_dirty(0);
    parent_->mark_dirty(tailing_header_blk_id_);
}

cfs::Superblock cfs::Volume::HeaderAccessor::get_info()
{
    std::lock_guard lock(mtx_);
    auto blk0 = parent_->lock(0);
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

cfs::Volume::Volume(std::unique_ptr<VolumeStorage> storage)
    : storage_(std::move(storage)), static_info_({})
{
    if (!storage_) {
        throw error::invalid_argument("Volume storage must not be null");
    }
    global_control_flags.store({});
    if (storage_->size() < sizeof(Superblock)) {
        throw error::cannot_even_read_cfs_header_in_that_small_tiny_file();
    }
    // get basic info
    auto * header_temp = (Superblock *)storage_->data();
    auto * header_temp_tail = (Superblock *)(storage_->data() + storage_->size() - sizeof(Superblock));
    if (header_temp->magic != cfs_magic_number) {
        throw error::not_even_a_cfs_filesystem();
    }

    header_temp->runtime_info_cow = header_temp->runtime_info;
    header_temp->runtime_info.flags.clean = 0;
    header_temp->runtime_info.mount_timestamp = utils::get_timestamp();
    header_temp_tail->runtime_info_cow = header_temp_tail->runtime_info;
    header_temp_tail->runtime_info = header_temp->runtime_info;

    const auto static_info_crc64 = utils::arithmetic::hash64(header_temp->static_info);
    const auto static_info_dup_checksum = utils::arithmetic::hash64(header_temp->static_info_dup);
    std::map < uint64_t, decltype(header_temp->static_info) > static_info_map;
    std::vector < std::pair < uint64_t, decltype(header_temp->static_info) > > static_info_vector;
    bool patch_zeros = false;
    Superblock::StaticInfo static_info_patch = { };
    auto push = [&](const uint64_t crc64, const decltype(header_temp->static_info) & info)
    {
        if (info.block_size == 0 || info.blocks == 0
            || info.data_bitmap_backup_start == 0
            || info.data_bitmap_backup_end == 0
            || info.data_bitmap_start == 0
            || info.data_bitmap_end == 0
            || info.data_block_attribute_table_start == 0
            || info.data_block_attribute_table_end == 0
            || info.data_table_start == 0
            || info.data_table_end == 0
            || info.journal_start == 0
            || info.journal_end == 0)
        {
            patch_zeros = true;
            return; // ignore obvious faulty ones
        }
        static_info_map[crc64] = info;
        static_info_vector.emplace_back(crc64, info);
    };
    push(static_info_crc64, header_temp->static_info);
    push(static_info_dup_checksum, header_temp->static_info_dup);
    push(header_temp->static_info_checksum, header_temp->static_info);
    push(header_temp->static_info_checksum_dup, header_temp->static_info_dup);
    push(static_info_crc64, header_temp_tail->static_info);
    push(static_info_dup_checksum, header_temp_tail->static_info_dup);
    push(header_temp_tail->static_info_checksum, header_temp_tail->static_info);
    push(header_temp_tail->static_info_checksum_dup, header_temp_tail->static_info_dup);

    if (static_info_map.size() > 1) // different checksum
    {
        // count which one has the highest similarity
        std::map < uint64_t /* checksum */, uint64_t /* appearances */ > appearances;
        std::ranges::for_each(static_info_vector | std::views::keys, [&](const uint64_t index) { appearances[index]++; });
        uint64_t most_appeared_crc64 = 0, most_appeared_crc64_count = 0;
        std::ranges::for_each(appearances, [&](const std::pair <uint64_t, uint64_t> & index)
        {
            if (most_appeared_crc64_count < index.second)
            {
                most_appeared_crc64 = index.first;
                most_appeared_crc64_count = index.second;
            }
        });

        if (most_appeared_crc64_count != 1)
        {
            header_temp->static_info                    = static_info_map[most_appeared_crc64];
            header_temp->static_info_dup                = header_temp->static_info;
            header_temp->static_info_checksum           = most_appeared_crc64;
            header_temp->static_info_checksum_dup       = most_appeared_crc64;
            header_temp_tail->static_info               = header_temp->static_info;
            header_temp_tail->static_info_dup           = header_temp->static_info;
            header_temp_tail->static_info_checksum      = header_temp->static_info_checksum;
            header_temp_tail->static_info_checksum_dup  = header_temp->static_info_checksum;
            static_info_patch = header_temp->static_info;
        }
        else
        {
            throw error::filesystem_head_corrupt_and_unable_to_recover();
        }
    }

    if (patch_zeros)
    {
        if (static_info_map.size() == 1) {
            static_info_patch = static_info_map.begin()->second;
        }
        header_temp->static_info            = static_info_patch;
        header_temp->static_info_dup        = static_info_patch;
        header_temp_tail->static_info       = static_info_patch;
        header_temp_tail->static_info_dup   = static_info_patch;
    }

    *const_cast<Superblock::StaticInfo *>(&static_info_) = header_temp->static_info;

    // init header
    header.parent_ = this;
    *const_cast<uint64_t *>(&header.tailing_header_blk_id_) = static_info_.blocks - 1;
    header.fs_head = header_temp;
    header.fs_end = header_temp_tail;
    *const_cast<uint64_t *>(&bitlocker_.blocks_) = static_info_.blocks;
    bitlocker_.init();

    // Header recovery and the runtime_info update above wrote both copies.
    mark_dirty(0);
    mark_dirty(static_info_.blocks - 1);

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
