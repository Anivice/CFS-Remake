#include "journal.h"
#include "volume.h"
#include "error.h"
#include "utils.h"

#include <cstring>
#include <stdexcept>
#include <unordered_set>
#include <vector>

namespace cfs
{
    namespace
    {
        uint64_t journal_header_checksum(const JournalSuperblock & header) noexcept
        {
            JournalSuperblock copy = header;
            copy.header_checksum = 0;
            return utils::arithmetic::hash64(
                reinterpret_cast<const uint8_t *>(&copy), sizeof(copy));
        }

        void seal_journal_header(JournalSuperblock & header) noexcept
        {
            header.header_checksum = 0;
            header.header_checksum = journal_header_checksum(header);
        }

        bool journal_header_is_valid(const JournalSuperblock & header) noexcept
        {
            return header.magic == cfs_journal_magic
                && header.version == cfs_journal_format_version
                && header.header_size == sizeof(JournalSuperblock)
                && header.header_checksum == journal_header_checksum(header)
                && (header.state == JournalClean || header.state == JournalCommitted);
        }

        struct ValidatedRecord
        {
            JournalSuperblock header{};
            uint64_t payload_blocks = 0;
            uint64_t payload_capacity = 0;
        };

        ValidatedRecord validate_committed_record(
            const JournalSuperblock & header,
            const uint64_t block_size,
            const uint64_t journal_blocks,
            const uint64_t block_count)
        {
            if (!journal_header_is_valid(header) || header.state != JournalCommitted) {
                throw error::journal_corrupt_and_unable_to_recover("invalid committed header");
            }
            const uint64_t entry_bytes = sizeof(uint64_t) + block_size;
            const uint64_t payload_capacity = (journal_blocks - 1) * block_size;
            if (header.block_count == 0 || header.block_count > block_count) {
                throw error::journal_corrupt_and_unable_to_recover("invalid block count");
            }
            if (header.payload_bytes != header.block_count * entry_bytes
                || header.payload_bytes > payload_capacity) {
                throw error::journal_corrupt_and_unable_to_recover("invalid payload size");
            }
            return {
                .header = header,
                .payload_blocks = (header.payload_bytes + block_size - 1) / block_size,
                .payload_capacity = payload_capacity,
            };
        }
    }

    Journal::Journal(Volume * parent_fs_governor)
        : parent_(parent_fs_governor),
          journal_start_(parent_fs_governor->static_info_.journal_start),
          journal_end_(parent_fs_governor->static_info_.journal_end),
          block_size_(parent_fs_governor->static_info_.block_size)
    {
        Status current = status();
        if (current.committed) {
            // Volume construction normally does this already; keeping it here
            // makes direct Journal attachment safe too.
            replay_pending(*parent_);
            current = status();
        }
        next_sequence_ = current.valid ? current.sequence + 1 : 1;
        parent_->journal_ = this;
    }

    Journal::~Journal()
    {
        try {
            if (parent_ != nullptr && !parent_->sync_poisoned_ && !parent_->is_corrupted()) {
                commit();
            }
        } catch (std::exception & e) {
            elog("journal shutdown: ", e.what(), "\n");
            if (parent_ != nullptr) parent_->sync_poisoned_ = true;
        } catch (...) {
            if (parent_ != nullptr) parent_->sync_poisoned_ = true;
        }
        if (parent_ != nullptr && parent_->journal_ == this) parent_->journal_ = nullptr;
    }

    Journal::Status Journal::status() const
    {
        Status result;
        const auto * raw = parent_->block_address(journal_start_);
        JournalSuperblock header{};
        std::memcpy(&header, raw, sizeof(header));
        if (header.magic != cfs_journal_magic) return result;
        if (!journal_header_is_valid(header)) return result;
        result.valid = true;
        result.committed = header.state == JournalCommitted;
        result.sequence = header.sequence;
        result.block_count = header.block_count;
        result.payload_bytes = header.payload_bytes;
        return result;
    }

    void Journal::replay_pending(Volume & volume)
    {
        const auto & info = volume.static_info_;
        const uint64_t block_size = info.block_size;
        const uint64_t journal_blocks = info.journal_end - info.journal_start;
        char * raw_header = volume.block_address(info.journal_start);
        JournalSuperblock header{};
        std::memcpy(&header, raw_header, sizeof(header));

        if (header.magic != cfs_journal_magic) return;
        if (!journal_header_is_valid(header)) {
            throw error::journal_corrupt_and_unable_to_recover("bad header checksum");
        }
        if (header.state == JournalClean) return;

        const auto record = validate_committed_record(
            header, block_size, journal_blocks, info.blocks);
        const uint64_t payload_offset = (info.journal_start + 1) * block_size;
        char * payload = volume.block_address(info.journal_start + 1);
        if (utils::arithmetic::hash64(reinterpret_cast<const uint8_t *>(payload), header.payload_bytes)
            != header.payload_checksum) {
            throw error::journal_corrupt_and_unable_to_recover("bad payload checksum");
        }

        std::vector<uint64_t> indexes(header.block_count);
        std::memcpy(indexes.data(), payload, header.block_count * sizeof(uint64_t));
        std::unordered_set<uint64_t> unique;
        unique.reserve(indexes.size());
        for (const uint64_t block : indexes) {
            if (block >= info.blocks || (block >= info.journal_start && block < info.journal_end)
                || !unique.insert(block).second) {
                throw error::journal_corrupt_and_unable_to_recover("invalid block image index");
            }
        }

        const uint64_t images_offset = header.block_count * sizeof(uint64_t);
        for (uint64_t i = 0; i < header.block_count; ++i) {
            const uint64_t block = indexes[i];
            std::memcpy(volume.block_address(block),
                payload + images_offset + i * block_size, block_size);
        }

        // Replaying is idempotent.  Persist every redo image, wait for the
        // durability barrier, and only then clear the commit marker.
        for (const uint64_t block : indexes) {
            volume.storage_->sync(block * block_size, block_size);
        }
        volume.storage_->barrier();

        JournalSuperblock clean{};
        clean.magic = cfs_journal_magic;
        clean.version = cfs_journal_format_version;
        clean.header_size = sizeof(JournalSuperblock);
        clean.sequence = header.sequence;
        clean.state = JournalClean;
        seal_journal_header(clean);
        std::memset(raw_header, 0, block_size);
        std::memcpy(raw_header, &clean, sizeof(clean));
        volume.storage_->sync(info.journal_start * block_size, block_size);
        volume.storage_->barrier();
        (void)payload_offset;
        (void)record;
    }

    uint64_t Journal::commit()
    {
        if (parent_->is_corrupted()) {
            throw std::runtime_error("filesystem has silent block corruption; remount required");
        }
        if (parent_->sync_poisoned_) {
            throw std::runtime_error("volume has an unresolved write error; remount to recover");
        }

        const auto & dirty = parent_->dirty_blocks_;
        if (dirty.empty()) return 0;

        const uint64_t journal_blocks = journal_end_ - journal_start_;
        const uint64_t block_size = block_size_;
        const uint64_t entry_bytes = sizeof(uint64_t) + block_size;
        if (journal_blocks < 2) throw error::journal_capacity_exceeded("journal too small");
        const uint64_t payload_capacity = (journal_blocks - 1) * block_size;
        const uint64_t payload_bytes = dirty.size() * entry_bytes;
        if (payload_bytes > payload_capacity) {
            throw error::journal_capacity_exceeded(
                "transaction needs ", dirty.size(), " blocks but journal holds ",
                payload_capacity / entry_bytes, " images");
        }

        char * payload = parent_->block_address(journal_start_ + 1);
        std::vector<uint64_t> indexes(dirty.begin(), dirty.end());
        std::memcpy(payload, indexes.data(), indexes.size() * sizeof(uint64_t));
        const uint64_t images_offset = indexes.size() * sizeof(uint64_t);
        uint64_t i = 0;
        for (const uint64_t block : dirty) {
            if (block >= parent_->static_info_.blocks
                || (block >= journal_start_ && block < journal_end_)) {
                throw error::journal_capacity_exceeded("journal block cannot be a home block");
            }
            std::memcpy(payload + images_offset + i * block_size,
                parent_->block_address(block), block_size);
            ++i;
        }

        const uint64_t sequence = next_sequence_;
        JournalSuperblock header{};
        header.magic = cfs_journal_magic;
        header.version = cfs_journal_format_version;
        header.header_size = sizeof(JournalSuperblock);
        header.sequence = sequence;
        header.block_count = indexes.size();
        header.payload_bytes = payload_bytes;
        header.payload_checksum = utils::arithmetic::hash64(
            reinterpret_cast<const uint8_t *>(payload), payload_bytes);
        header.state = JournalCommitted;
        seal_journal_header(header);

        char * raw_header = parent_->block_address(journal_start_);
        std::memset(raw_header, 0, block_size);
        std::memcpy(raw_header, &header, sizeof(header));

        try {
            const uint64_t payload_blocks = (payload_bytes + block_size - 1) / block_size;
            for (uint64_t b = 0; b < payload_blocks; ++b) {
                const uint64_t block = journal_start_ + 1 + b;
                parent_->storage_->sync(block * block_size, block_size);
            }
            parent_->storage_->barrier();

            // The commit marker is written only after every payload block.
            parent_->storage_->sync(journal_start_ * block_size, block_size);
            parent_->storage_->barrier();

            // Checkpoint the home locations.  If this is interrupted, the
            // committed redo record survives and is idempotently replayed.
            for (const uint64_t block : dirty) {
                parent_->storage_->sync(block * block_size, block_size);
            }
            parent_->storage_->barrier();

            JournalSuperblock clean{};
            clean.magic = cfs_journal_magic;
            clean.version = cfs_journal_format_version;
            clean.header_size = sizeof(JournalSuperblock);
            clean.sequence = sequence;
            clean.state = JournalClean;
            seal_journal_header(clean);
            std::memset(raw_header, 0, block_size);
            std::memcpy(raw_header, &clean, sizeof(clean));
            parent_->storage_->sync(journal_start_ * block_size, block_size);
            parent_->storage_->barrier();
        } catch (...) {
            parent_->sync_poisoned_ = true;
            throw;
        }

        ++next_sequence_;
        parent_->dirty_blocks_.clear();
        parent_->header.finish_sync();
        return sequence;
    }
}
