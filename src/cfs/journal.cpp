#include "journal.h"
#include "volume.h"
#include "error.h"
#include "utils.h"

#include <array>
#include <cstring>
#include <stdexcept>
#include <unordered_set>
#include <vector>

namespace cfs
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
            && (header.state == JournalClean
                || header.state == JournalCommitted
                || header.state == JournalPrepared);
    }

    namespace
    {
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
            if (journal_blocks <= cfs_journal_header_blocks) {
                throw error::journal_corrupt_and_unable_to_recover("journal has no payload space");
            }
            const uint64_t entry_bytes = sizeof(uint64_t) + block_size;
            const uint64_t payload_capacity = (journal_blocks - cfs_journal_header_blocks) * block_size;
            if (header.block_count == 0 || header.block_count > block_count) {
                throw error::journal_corrupt_and_unable_to_recover("invalid block count");
            }
            if (header.block_count > UINT64_MAX / entry_bytes
                || header.payload_bytes != header.block_count * entry_bytes
                || header.payload_bytes > payload_capacity) {
                throw error::journal_corrupt_and_unable_to_recover("invalid payload size");
            }
            return {
                .header = header,
                .payload_blocks = (header.payload_bytes + block_size - 1) / block_size,
                .payload_capacity = payload_capacity,
            };
        }

        JournalSuperblock make_header(const uint64_t sequence, const JournalState state,
            const uint64_t block_count, const uint64_t payload_bytes, const uint64_t payload_checksum)
        {
            JournalSuperblock header{};
            header.magic = cfs_journal_magic;
            header.version = cfs_journal_format_version;
            header.header_size = sizeof(JournalSuperblock);
            header.sequence = sequence;
            header.state = state;
            header.block_count = block_count;
            header.payload_bytes = payload_bytes;
            header.payload_checksum = payload_checksum;
            seal_journal_header(header);
            return header;
        }
    }

    Journal::EffectiveHeader Journal::inspect_headers(Volume & volume)
    {
        const auto & info = volume.static_info_;
        std::array<JournalSuperblock, cfs_journal_header_blocks> copies{};
        std::array<bool, cfs_journal_header_blocks> valid{};
        uint64_t highest = 0;
        bool any = false;
        for (uint64_t slot = 0; slot < cfs_journal_header_blocks; ++slot) {
            std::memcpy(&copies[slot], volume.block_address(info.journal_start + slot), sizeof(JournalSuperblock));
            valid[slot] = journal_header_is_valid(copies[slot]);
            if (valid[slot]) {
                any = true;
                if (copies[slot].sequence > highest) highest = copies[slot].sequence;
            }
        }

        EffectiveHeader result;
        if (!any) return result;

        const JournalSuperblock * committed = nullptr;
        const JournalSuperblock * clean = nullptr;
        const JournalSuperblock * prepared = nullptr;
        for (uint64_t slot = 0; slot < cfs_journal_header_blocks; ++slot) {
            if (!valid[slot] || copies[slot].sequence != highest) continue;
            if (copies[slot].state == JournalCommitted) committed = &copies[slot];
            else if (copies[slot].state == JournalClean) clean = &copies[slot];
            else if (copies[slot].state == JournalPrepared) prepared = &copies[slot];
        }

        if (committed != nullptr) {
            result.header = *committed;
            for (uint64_t slot = 0; slot < cfs_journal_header_blocks; ++slot) {
                if (valid[slot] && copies[slot].sequence == highest
                    && copies[slot].state == JournalCommitted
                    && std::memcmp(&copies[slot], committed, sizeof(JournalSuperblock)) != 0) {
                    result.conflict = true;
                    return result;
                }
            }
        } else if (clean != nullptr && prepared == nullptr) {
            result.header = *clean;
            for (uint64_t slot = 0; slot < cfs_journal_header_blocks; ++slot) {
                if (valid[slot] && copies[slot].sequence == highest
                    && copies[slot].state == JournalClean
                    && std::memcmp(&copies[slot], clean, sizeof(JournalSuperblock)) != 0) {
                    result.conflict = true;
                    return result;
                }
            }
        } else if (prepared != nullptr && clean == nullptr) {
            result.header = *prepared;
            for (uint64_t slot = 0; slot < cfs_journal_header_blocks; ++slot) {
                if (valid[slot] && copies[slot].sequence == highest
                    && copies[slot].state == JournalPrepared
                    && std::memcmp(&copies[slot], prepared, sizeof(JournalSuperblock)) != 0) {
                    result.conflict = true;
                    return result;
                }
            }
        } else {
            // A same-generation Clean/Prepared pair is not a state any writer
            // can publish. Never guess which side is authoritative.
            result.conflict = true;
            return result;
        }

        result.valid = true;
        result.normalized = valid[0] && valid[1]
            && copies[0].state == JournalClean && copies[1].state == JournalClean
            && copies[0].sequence == copies[1].sequence
            && std::memcmp(&copies[0], &copies[1], sizeof(JournalSuperblock)) == 0;
        return result;
    }

    void Journal::write_header(Volume & volume, const uint64_t slot, const JournalSuperblock & header)
    {
        const auto & info = volume.static_info_;
        if (slot >= cfs_journal_header_blocks) {
            throw error::journal_corrupt_and_unable_to_recover("journal header slot out of range");
        }
        const uint64_t block = info.journal_start + slot;
        char * destination = volume.block_address(block);
        std::memset(destination, 0, info.block_size);
        std::memcpy(destination, &header, sizeof(header));
        volume.storage_->sync(block * info.block_size, info.block_size);
        volume.storage_->barrier();
    }

    void Journal::write_clean_pair(Volume & volume, const uint64_t sequence)
    {
        const JournalSuperblock clean = make_header(sequence, JournalClean, 0, 0, 0);
        // Writing Clean to one of two Committed copies is safe: equal sequence
        // with a Committed member still resolves to Committed (idempotent
        // replay). The old generation is never left as a plausible record.
        write_header(volume, 0, clean);
        write_header(volume, 1, clean);
    }

    Journal::Journal(Volume * parent_fs_governor)
        : parent_(parent_fs_governor),
          journal_start_(parent_fs_governor->static_info_.journal_start),
          journal_end_(parent_fs_governor->static_info_.journal_end),
          block_size_(parent_fs_governor->static_info_.block_size)
    {
        EffectiveHeader current = inspect_headers(*parent_);
        if (!current.valid || current.conflict) {
            throw error::journal_corrupt_and_unable_to_recover("journal state cannot be established");
        }
        if (current.header.state == JournalCommitted) {
            replay_pending(*parent_);
            current = inspect_headers(*parent_);
        } else if (!current.normalized) {
            // Normalize a torn companion copy or an uncommitted Prepared
            // record before accepting new writes.
            write_clean_pair(*parent_, current.header.sequence);
        }
        next_sequence_ = current.header.sequence + 1;
        parent_->journal_ = this;
    }

    Journal::~Journal()
    {
        try {
            if (parent_ != nullptr && !parent_->is_unavailable()) {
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

    uint64_t Journal::maximum_dirty_blocks() const noexcept
    {
        const uint64_t blocks = journal_end_ - journal_start_;
        if (blocks <= cfs_journal_header_blocks) return 0;
        return (blocks - cfs_journal_header_blocks) * block_size_
            / (block_size_ + sizeof(uint64_t));
    }

    Journal::Status Journal::status() const
    {
        Status result;
        const EffectiveHeader current = inspect_headers(*parent_);
        if (!current.valid || current.conflict) return result;
        result.valid = true;
        result.committed = current.header.state == JournalCommitted;
        result.prepared = current.header.state == JournalPrepared;
        result.sequence = current.header.sequence;
        result.block_count = current.header.block_count;
        result.payload_bytes = current.header.payload_bytes;
        return result;
    }

    void Journal::replay_pending(Volume & volume)
    {
        const auto & info = volume.static_info_;
        if (info.journal_end - info.journal_start <= cfs_journal_header_blocks) {
            throw error::journal_corrupt_and_unable_to_recover("journal region is too small");
        }
        const EffectiveHeader current = inspect_headers(volume);
        if (!current.valid) {
            throw error::journal_corrupt_and_unable_to_recover(
                "journal initialization is missing or both checksummed copies are invalid");
        }
        if (current.conflict) {
            throw error::journal_corrupt_and_unable_to_recover(
                "journal header copies disagree at the highest generation");
        }
        if (current.header.state == JournalClean) {
            if (!current.normalized) write_clean_pair(volume, current.header.sequence);
            return;
        }
        if (current.header.state == JournalPrepared) {
            // No Committed copy was durable when the crash happened, so home
            // blocks were never allowed to change. Discard the tentative log.
            write_clean_pair(volume, current.header.sequence);
            return;
        }

        const uint64_t block_size = info.block_size;
        const uint64_t journal_blocks = info.journal_end - info.journal_start;
        const auto record = validate_committed_record(
            current.header, block_size, journal_blocks, info.blocks);
        const uint64_t payload_offset = (info.journal_start + cfs_journal_header_blocks) * block_size;
        char * payload = volume.block_address(info.journal_start + cfs_journal_header_blocks);
        if (utils::arithmetic::hash64(reinterpret_cast<const uint8_t *>(payload), record.header.payload_bytes)
            != record.header.payload_checksum) {
            throw error::journal_corrupt_and_unable_to_recover("bad payload checksum");
        }

        std::vector<uint64_t> indexes(record.header.block_count);
        std::memcpy(indexes.data(), payload, record.header.block_count * sizeof(uint64_t));
        std::unordered_set<uint64_t> unique;
        unique.reserve(indexes.size());
        for (const uint64_t block : indexes) {
            if (block >= info.blocks || (block >= info.journal_start && block < info.journal_end)
                || !unique.insert(block).second) {
                throw error::journal_corrupt_and_unable_to_recover("invalid block image index");
            }
        }

        const uint64_t images_offset = record.header.block_count * sizeof(uint64_t);
        for (uint64_t i = 0; i < record.header.block_count; ++i) {
            const uint64_t block = indexes[i];
            std::memcpy(volume.block_address(block),
                payload + images_offset + i * block_size, block_size);
        }

        // Replaying is idempotent. Persist every redo image, wait for the
        // durability barrier, and only then clear both commit copies.
        for (const uint64_t block : indexes) {
            volume.storage_->sync(block * block_size, block_size);
        }
        volume.storage_->barrier();
        write_clean_pair(volume, record.header.sequence);
        (void)payload_offset;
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
        if (journal_blocks <= cfs_journal_header_blocks) {
            throw error::journal_capacity_exceeded("journal too small");
        }
        const uint64_t payload_capacity = (journal_blocks - cfs_journal_header_blocks) * block_size;
        const uint64_t payload_bytes = dirty.size() * entry_bytes;
        if (payload_bytes > payload_capacity) {
            throw error::journal_capacity_exceeded(
                "transaction needs ", dirty.size(), " blocks but journal holds ",
                payload_capacity / entry_bytes, " images");
        }
        if (next_sequence_ == UINT64_MAX) {
            throw error::journal_capacity_exceeded("journal sequence exhausted");
        }

        char * payload = parent_->block_address(journal_start_ + cfs_journal_header_blocks);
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
        const uint64_t payload_checksum = utils::arithmetic::hash64(
            reinterpret_cast<const uint8_t *>(payload), payload_bytes);
        const JournalSuperblock prepared = make_header(sequence, JournalPrepared,
            indexes.size(), payload_bytes, payload_checksum);
        const JournalSuperblock committed = make_header(sequence, JournalCommitted,
            indexes.size(), payload_bytes, payload_checksum);
        const uint64_t payload_blocks = (payload_bytes + block_size - 1) / block_size;

        try {
            // 1. Payload becomes durable before any commit marker exists.
            for (uint64_t b = 0; b < payload_blocks; ++b) {
                const uint64_t block = journal_start_ + cfs_journal_header_blocks + b;
                parent_->storage_->sync(block * block_size, block_size);
            }
            parent_->storage_->barrier();

            // 2. Retire both old Clean/Committed copies before offering a
            // commit state. A torn Prepared write can only discard a log;
            // home blocks are still untouched at this point.
            write_header(*parent_, 0, prepared);
            write_header(*parent_, 1, prepared);

            // 3. A Committed copy on either header slot is sufficient. Home
            // checkpointing starts only after both copies are durable.
            write_header(*parent_, 0, committed);
            write_header(*parent_, 1, committed);

            // 4. Overwrite home locations. An interruption is replayed from
            // the still-durable redundant commit marker.
            for (const uint64_t block : dirty) {
                parent_->storage_->sync(block * block_size, block_size);
            }
            parent_->storage_->barrier();

            // 5. Both copies become Clean. Until both are written, same-
            // generation Clean+Committed still resolves to Committed and an
            // idempotent replay remains safe.
            write_clean_pair(*parent_, sequence);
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
