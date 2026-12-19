#include "volume.h"
#include "cfs_format.h"
#include "error.h"
#include "journal.h"
#include "utils.h"

#include <algorithm>
#include <cstring>
#include <ranges>
#include <stdexcept>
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

void cfs::Volume::HeaderAccessor::set(const Superblock::RuntimeInfo & info)
{
    Superblock updated = logical_;
    updated.runtime_info = info;
    ++updated.generation;
    seal_superblock(updated);
    logical_ = updated;

    // Only the inactive bank is touched.  The committed bank remains a
    // complete fallback until this pending generation is checkpointed.
    pending_bank_ = 1 - committed_bank_;
    dirty_ = true;
    for (uint64_t slot = 0; slot < cfs_header_copies_per_bank; ++slot) {
        const uint64_t block = header_copy_block(pending_bank_, slot, parent_->static_info_.blocks);
        parent_->prepare_block_mutation(block);
        std::memcpy(parent_->block_address(block), &updated, sizeof(updated));
        parent_->mark_dirty(block);
    }
}

void cfs::Volume::HeaderAccessor::adopt(const Superblock & record, const uint64_t bank)
{
    logical_ = record;
    committed_bank_ = bank;
    pending_bank_ = 1 - bank;
    dirty_ = false;
}

void cfs::Volume::HeaderAccessor::finish_sync() noexcept
{
    if (dirty_) {
        committed_bank_ = pending_bank_;
        dirty_ = false;
    }
}

cfs::Superblock cfs::Volume::HeaderAccessor::get_info()
{
    return logical_;
}

void cfs::Volume::BlockLockTable::lock(const uint64_t index)
{
    for (;;) {
        {
            std::lock_guard guard(bitmap_mtx_);
            if (!bitmap.get_bit(index)) {
                bitmap.set_bit(index, true);
                return;
            }
        }
        std::unique_lock lock(bitmap_mtx_);
        cv.wait(lock, [&]->bool { return !bitmap.get_bit(index); });
    }
}

void cfs::Volume::BlockLockTable::unlock(const uint64_t index)
{
    {
        std::lock_guard guard(bitmap_mtx_);
        bitmap.set_bit(index, false);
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
            && info.data_block_attribute_table_end == info.attribute_checksum_start
            && info.attribute_checksum_start < info.attribute_checksum_end
            && info.attribute_checksum_end == info.data_table_start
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

    // Find any complete valid record to learn block geometry.  The final
    // winner is chosen from the eight expected copies by generation below.
    Superblock first_valid{};
    bool saw_magic = false;
    bool found = false;
    for (uint64_t offset = 0; offset + sizeof(Superblock) <= storage_size; offset += 512) {
        Superblock candidate{};
        std::memcpy(&candidate, storage_->data() + offset, sizeof(candidate));
        if (candidate.magic == cfs_magic_number) saw_magic = true;
        if (is_valid_copy(candidate)) {
            first_valid = candidate;
            found = true;
            break;
        }
    }

    if (!found) {
        if (saw_magic) throw error::filesystem_head_corrupt_and_unable_to_recover();
        throw error::not_even_a_cfs_filesystem();
    }

    static_info_ = first_valid.static_info;
    // The declared block range must fit the mapped image without overflow.
    if (static_info_.blocks > storage_size / static_info_.block_size) {
        throw error::filesystem_head_corrupt_and_unable_to_recover();
    }
    // One extra bit after the real block range is the stable root gate.
    bitlocker_.blocks_ = static_info_.blocks + 1;
    bitlocker_.init();

    struct SelectedHeader {
        Superblock record{};
        uint64_t block = 0;
        uint64_t bank = 0;
    };

    auto find_best_header = [&]() -> SelectedHeader {
        std::vector<SelectedHeader> candidates;
        for (uint64_t bank = 0; bank < cfs_header_banks; ++bank) {
            for (uint64_t slot = 0; slot < cfs_header_copies_per_bank; ++slot) {
                const uint64_t block = header_copy_block(bank, slot, static_info_.blocks);
                Superblock copy{};
                std::memcpy(&copy, storage_->data() + block * static_info_.block_size, sizeof(copy));
                if (!is_valid_copy(copy)) continue;
                if (std::memcmp(&copy.static_info, &static_info_, sizeof(static_info_)) != 0) continue;
                candidates.push_back({ .record = copy, .block = block, .bank = bank });
            }
        }
        if (candidates.empty()) throw error::filesystem_head_corrupt_and_unable_to_recover();

        SelectedHeader best = candidates.front();
        for (const auto & candidate : candidates) {
            if (candidate.record.generation > best.record.generation) {
                best = candidate;
            } else if (candidate.record.generation == best.record.generation
                && std::memcmp(&candidate.record, &best.record, sizeof(Superblock)) != 0) {
                throw error::filesystem_head_corrupt_and_unable_to_recover();
            }
        }
        return best;
    };

    SelectedHeader best = find_best_header();
    header.parent_ = this;
    header.adopt(best.record, best.bank);

    // Replay a committed write-ahead transaction before exposing the Volume.
    // Replay may install a newer header bank; choose again afterwards so that
    // the in-memory logical superblock matches the recovered image.
    Journal::replay_pending(*this);
    best = find_best_header();
    header.adopt(best.record, best.bank);

    // Repair any corrupt/minority copy inside the winning bank from the valid
    // record we just adopted. The other bank is left untouched as fallback.
    bool repaired = false;
    for (uint64_t slot = 0; slot < cfs_header_copies_per_bank; ++slot) {
        const uint64_t block = header_copy_block(best.bank, slot, static_info_.blocks);
        if (std::memcmp(storage_->data() + block * static_info_.block_size,
                &best.record, sizeof(best.record)) == 0) continue;
        std::memcpy(storage_->data() + block * static_info_.block_size,
            &best.record, sizeof(best.record));
        storage_->sync(block * static_info_.block_size, static_info_.block_size);
        repaired = true;
    }
    if (repaired) storage_->barrier();
}

std::vector<uint64_t> cfs::Volume::retained_root_pointers() const
{
    std::vector<uint64_t> roots;
    const uint64_t map_size = static_info_.data_table_end - static_info_.data_table_start;
    for (uint64_t bank = 0; bank < cfs_header_banks; ++bank) {
        for (uint64_t slot = 0; slot < cfs_header_copies_per_bank; ++slot) {
            const uint64_t block = header_copy_block(bank, slot, static_info_.blocks);
            Superblock copy{};
            std::memcpy(&copy, storage_->data() + block * static_info_.block_size, sizeof(copy));
            if (!is_valid_copy(copy)) continue;
            if (std::memcmp(&copy.static_info, &static_info_, sizeof(static_info_)) != 0) continue;
            const uint64_t root = copy.runtime_info.root_inode_pointer;
            if (root >= map_size) continue;
            if (std::find(roots.begin(), roots.end(), root) == roots.end()) roots.push_back(root);
        }
    }
    return roots;
}

char * cfs::Volume::block_address(const uint64_t index) noexcept
{
    return storage_->data() + index * static_info_.block_size;
}

void cfs::Volume::report_silent_corruption(
    const uint64_t block, const uint64_t stored_checksum, const uint64_t actual_checksum)
{
    if (!corrupted_) {
        corrupted_ = true;
        wlog("WARNING: silent block corruption detected: block ", block,
            " checksum mismatch (stored ", stored_checksum, ", computed ", actual_checksum,
            "); filesystem is poisoned, all reads and writes return EIO until remount.\n");
    }
    throw error::silent_block_corruption(
        "block ", block, " checksum mismatch while filesystem is poisoned");
}

void cfs::Volume::mark_dirty(const uint64_t index)
{
    cfs_assert_simple(index < static_info_.blocks);
    dirty_blocks_.insert(index);
}

void cfs::Volume::prepare_block_mutation(const uint64_t index)
{
    cfs_assert_simple(index < static_info_.blocks);
    if (!transaction_active_ || transaction_before_.contains(index)) return;
    auto & bytes = transaction_before_[index];
    bytes.resize(static_info_.block_size);
    std::memcpy(bytes.data(), block_address(index), static_info_.block_size);
}

cfs::Volume::Transaction::Transaction(Volume *owner) : owner_(owner), active_(true) { }

cfs::Volume::Transaction::Transaction(Transaction &&other) noexcept
    : owner_(other.owner_), active_(other.active_)
{
    other.owner_ = nullptr;
    other.active_ = false;
}

cfs::Volume::Transaction::~Transaction()
{
    if (!active_ || owner_ == nullptr) return;
    if (!owner_->sync_poisoned_) {
        try {
            for (const auto & [index, bytes] : owner_->transaction_before_) {
                std::memcpy(owner_->block_address(index), bytes.data(), bytes.size());
            }
            owner_->dirty_blocks_ = owner_->transaction_dirty_before_;
            owner_->header.logical_ = owner_->transaction_header_before_;
            owner_->header.committed_bank_ = owner_->transaction_header_bank_before_;
            owner_->header.pending_bank_ = owner_->transaction_header_pending_before_;
            owner_->header.dirty_ = owner_->transaction_header_dirty_before_;
        } catch (...) {
        }
    }
    owner_->transaction_before_.clear();
    owner_->transaction_dirty_before_.clear();
    owner_->transaction_active_ = false;
    owner_ = nullptr;
}

void cfs::Volume::Transaction::accept_commit() noexcept
{
    if (!active_ || owner_ == nullptr) return;
    owner_->transaction_before_.clear();
    owner_->transaction_dirty_before_.clear();
    owner_->transaction_active_ = false;
    active_ = false;
    owner_ = nullptr;
}

cfs::Volume::Transaction cfs::Volume::begin_transaction()
{
    if (transaction_active_) {
        throw std::logic_error("nested CFS transactions are not supported");
    }
    transaction_active_ = true;
    transaction_dirty_before_ = dirty_blocks_;
    transaction_before_.clear();
    transaction_header_before_ = header.logical_;
    transaction_header_bank_before_ = header.committed_bank_;
    transaction_header_pending_before_ = header.pending_bank_;
    transaction_header_dirty_before_ = header.dirty_;
    return Transaction(this);
}

void cfs::Volume::sync()
{
    if (corrupted_) {
        throw std::runtime_error("filesystem has silent block corruption; remount required");
    }
    if (sync_poisoned_) {
        throw std::runtime_error("volume has an unresolved write error; remount to recover");
    }

    if (journal_ != nullptr) {
        journal_->commit();
        return;
    }

    if (dirty_blocks_.empty()) {
        header.finish_sync();
        return;
    }

    auto blocks = dirty_blocks_;
    auto next = blocks.begin();
    try {
        for (; next != blocks.end(); ++next) {
            storage_->sync(*next * static_info_.block_size, static_info_.block_size);
        }
        storage_->barrier();
    } catch (...) {
        dirty_blocks_.insert(next, blocks.end());
        throw;
    }
    dirty_blocks_.clear();
    header.finish_sync();
}

cfs::Volume::BlockLock cfs::Volume::lock(const uint64_t index)
{
    cfs_assert_simple(index < static_info_.blocks);
    if (corrupted_) throw error::silent_block_corruption("filesystem is poisoned by block corruption");
    return { this, block_address(index), index, static_info_.block_size };
}

cfs::Volume::BlockLock cfs::Volume::root_guard()
{
    return { this, block_address(0), static_info_.blocks, static_info_.block_size };
}

cfs::Volume::~Volume() noexcept
{
    if (sync_poisoned_ || corrupted_ || transaction_active_) return;
    try {
        sync();
    } catch (std::exception & e) {
        elog(e.what(), "\n");
    } catch (...) {
    }
}
}
