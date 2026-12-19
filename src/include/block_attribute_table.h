#ifndef CFS_BLOCK_ATTRIBUTE_TABLE_H
#define CFS_BLOCK_ATTRIBUTE_TABLE_H

#include <cstdint>
#include <cstring>
#include <mutex>
#include <type_traits>
#include <vector>

#include "cfs_format.h"
#include "error.h"
#include "utils.h"
#include "volume.h"

namespace cfs
{
class Journal;
    class BlockStatusField { };    // => BlockStatus
    class BlockTypeField { };      // => BlockType
    class BlockTypeCowField { };
    class OomScanCountField { };
    class RefCountField { }; // Max 0xFFFF (65535) depth of snapshots
    class BlockChecksumField { };

    class BlockAttributeTable {
        Volume * parent_fs_governor_;
        Journal * journal_;
        cfs::Volume::BlockLockTable location_lock_;
        // std::atomic_bool dirty_ = false;

    public:
        // bool dirty() { return dirty_; }

        /// Copy the whole attribute table as it is stored on disk.
        std::vector<uint8_t> dump()
        {
            const uint64_t map_len = parent_fs_governor_->static_info_.data_table_end - parent_fs_governor_->static_info_.data_table_start;
            std::vector<uint32_t> entries;
            entries.reserve(map_len);
            for (uint64_t i = 0; i < map_len; i++)
            {
                uint32_t it = 0;
                *reinterpret_cast<BlockAttribute *>(&it) = get(i);
                entries.push_back(it);
            }

            std::vector<uint8_t> bytes(map_len * sizeof(uint32_t), 0);
            std::memcpy(bytes.data(), entries.data(), bytes.size());
            return bytes;
        }

        explicit BlockAttributeTable(Volume * parent_fs_governor, Journal * journal);

        class LockedEntry {
            BlockAttribute before_ { };
            BlockAttributeTable * parent_;

        public:
            BlockAttribute * data_;
            BlockAttribute * operator->() const { return data_; }
            BlockAttribute & operator*() const { return *data_; }

        private:
            const uint64_t index_;
            uint64_t page_ = 0;
            explicit LockedEntry(BlockAttributeTable * parent, uint64_t index);

        public:
            ~LockedEntry();

            friend class BlockAttributeTable;
            NO_COPY_OBJ(LockedEntry)
        };

    protected:
        [[nodiscard]] LockedEntry lock(const uint64_t index) { return LockedEntry(this, index); }

    public:
        BlockAttribute get(const uint64_t index) { return *lock(index); }

        template < typename Type >
        requires (std::is_same_v<Type, BlockStatusField>
            || std::is_same_v<Type, BlockTypeField>
            || std::is_same_v<Type, BlockTypeCowField>
            || std::is_same_v<Type, OomScanCountField>
            || std::is_same_v<Type, RefCountField>
            || std::is_same_v<Type, BlockChecksumField>)
        uint32_t get(uint64_t index);

        template < typename Type >
        requires (std::is_same_v<Type, BlockStatusField>
            || std::is_same_v<Type, BlockTypeField>
            || std::is_same_v<Type, BlockTypeCowField>
            || std::is_same_v<Type, OomScanCountField>
            || std::is_same_v<Type, RefCountField>
            || std::is_same_v<Type, BlockChecksumField>)
        void set(uint64_t index, uint32_t value);

        /// move value
        /// @tparam Type1 From
        /// @tparam Type2 To
        /// @param index Block Index
        template < typename Type1, typename Type2 >
        requires (
               std::is_same_v<Type1, BlockStatusField>
            || std::is_same_v<Type1, BlockTypeField>
            || std::is_same_v<Type1, BlockTypeCowField>
            || std::is_same_v<Type1, OomScanCountField>
            || std::is_same_v<Type1, RefCountField>
            || std::is_same_v<Type1, BlockChecksumField>
            || std::is_same_v<Type2, BlockStatusField>
            || std::is_same_v<Type2, BlockTypeField>
            || std::is_same_v<Type2, BlockTypeCowField>
            || std::is_same_v<Type2, OomScanCountField>
            || std::is_same_v<Type2, RefCountField>
            || std::is_same_v<Type2, BlockChecksumField>)
        void move(uint64_t index);

        template < typename Type >
        requires (std::is_same_v<Type, OomScanCountField>
            || std::is_same_v<Type, RefCountField>)
        void inc(uint64_t index, uint32_t value = 1);

        template < typename Type >
        requires (std::is_same_v<Type, OomScanCountField>
            || std::is_same_v<Type, RefCountField>)
        void dec(uint64_t index, uint32_t value = 1);

        void clear(const uint64_t index, const BlockAttribute & value = { })
        {
            const auto lock_ = lock(index);
            *lock_ = value;
        }
        friend class LockedEntry;
    };

    template<typename Type>
    requires (std::is_same_v<Type, BlockStatusField>
        || std::is_same_v<Type, BlockTypeField>
        || std::is_same_v<Type, BlockTypeCowField>
        || std::is_same_v<Type, OomScanCountField>
        || std::is_same_v<Type, RefCountField>
        || std::is_same_v<Type, BlockChecksumField>)
    uint32_t BlockAttributeTable::get(const uint64_t index)
    {
        if constexpr (std::is_same_v<Type, BlockStatusField>) {
            return lock(index)->block_status;
        }
        else if constexpr (std::is_same_v<Type, BlockTypeField>) {
            return lock(index)->block_type;
        }
        else if constexpr (std::is_same_v<Type, BlockTypeCowField>) {
            return lock(index)->block_type_cow;
        }
        else if constexpr (std::is_same_v<Type, OomScanCountField>) {
            return lock(index)->allocation_oom_scan_per_refresh_count;
        }
        else if constexpr (std::is_same_v<Type, RefCountField>) {
            return lock(index)->index_node_referencing_number;
        }
        else if constexpr (std::is_same_v<Type, BlockChecksumField>) {
            return lock(index)->block_checksum;
        }
        else {
            // already guarded in requires
            return 0;
        }
    }

    template<typename Type>
    requires (std::is_same_v<Type, BlockStatusField>
    || std::is_same_v<Type, BlockTypeField>
    || std::is_same_v<Type, BlockTypeCowField>
    || std::is_same_v<Type, OomScanCountField>
    || std::is_same_v<Type, RefCountField>
    || std::is_same_v<Type, BlockChecksumField>)
    void BlockAttributeTable::set(const uint64_t index, const uint32_t value)
    {
        auto lock_ = lock(index);
        // if (!lock_->newly_allocated_thus_no_cow) {
            // dirty_ = true;
        // }

        if constexpr (std::is_same_v<Type, BlockStatusField>) {
            lock_->block_status = value;
        }
        else if constexpr (std::is_same_v<Type, BlockTypeField>) {
            if (value == BlockType::CowRedundancy && lock_->block_type != BlockType::CowRedundancy) {
                this->parent_fs_governor_->header.dec<AllocatedNonCowBlocksField>();
            } else if (value != BlockType::CowRedundancy && lock_->block_type == BlockType::CowRedundancy) {
                this->parent_fs_governor_->header.inc<AllocatedNonCowBlocksField>();
            }

            lock_->block_type = value;
        }
        else if constexpr (std::is_same_v<Type, BlockTypeCowField>) {
            lock_->block_type_cow = value;
        }
        else if constexpr (std::is_same_v<Type, OomScanCountField>) {
            lock_->allocation_oom_scan_per_refresh_count = value;
        }
        else if constexpr (std::is_same_v<Type, RefCountField>) {
            lock_->index_node_referencing_number = value;
        }
        else if constexpr (std::is_same_v<Type, BlockChecksumField>) {
            lock_->block_checksum = value;
        }
        else {
            // already guarded in requires
        }
    }

    template<typename Type1, typename Type2>
    requires (
       std::is_same_v<Type1, BlockStatusField>
    || std::is_same_v<Type1, BlockTypeField>
    || std::is_same_v<Type1, BlockTypeCowField>
    || std::is_same_v<Type1, OomScanCountField>
    || std::is_same_v<Type1, RefCountField>
    || std::is_same_v<Type1, BlockChecksumField>
    || std::is_same_v<Type2, BlockStatusField>
    || std::is_same_v<Type2, BlockTypeField>
    || std::is_same_v<Type2, BlockTypeCowField>
    || std::is_same_v<Type2, OomScanCountField>
    || std::is_same_v<Type2, RefCountField>
    || std::is_same_v<Type2, BlockChecksumField>)
    void BlockAttributeTable::move(const uint64_t index)
    {
        auto lock_ = lock(index);
        // if (!lock_->newly_allocated_thus_no_cow) {
            // dirty_ = true;
        // }
        uint32_t val{};
        if constexpr (std::is_same_v<Type1, BlockStatusField>) {
            val = lock_->block_status;
        }
        else if constexpr (std::is_same_v<Type1, BlockTypeField>) {
            val = lock_->block_type;
        }
        else if constexpr (std::is_same_v<Type1, BlockTypeCowField>) {
            val = lock_->block_type_cow;
        }
        else if constexpr (std::is_same_v<Type1, OomScanCountField>) {
            val = lock_->allocation_oom_scan_per_refresh_count;
        }
        else if constexpr (std::is_same_v<Type1, RefCountField>) {
            val = lock_->index_node_referencing_number;
        }
        else if constexpr (std::is_same_v<Type1, BlockChecksumField>) {
            val = lock_->block_checksum;
        }
        else {
            // already guarded in requires
        }

        if constexpr (std::is_same_v<Type2, BlockStatusField>) {
            lock_->block_status = val ;
        }
        else if constexpr (std::is_same_v<Type2, BlockTypeField>) {
            lock_->block_type = val ;
        }
        else if constexpr (std::is_same_v<Type2, BlockTypeCowField>) {
            lock_->block_type_cow = val ;
        }
        else if constexpr (std::is_same_v<Type2, OomScanCountField>) {
            lock_->allocation_oom_scan_per_refresh_count = val ;
        }
        else if constexpr (std::is_same_v<Type2, RefCountField>) {
            lock_->index_node_referencing_number = val ;
        }
        else if constexpr (std::is_same_v<Type2, BlockChecksumField>) {
            lock_->block_checksum = val ;
        }
        else {
            // already guarded in requires
        }
    }

    template<typename Type>
    requires (std::is_same_v<Type, OomScanCountField>
        || std::is_same_v<Type, RefCountField>)
    void BlockAttributeTable::inc(const uint64_t index, const uint32_t value)
    {
        const auto lock_ = lock(index);
        if constexpr (std::is_same_v<Type, OomScanCountField>) {
            if ((lock_->allocation_oom_scan_per_refresh_count + value) <= 0xF) { // only 4 bits
                lock_->allocation_oom_scan_per_refresh_count += value;
            }
        }
        else if constexpr (std::is_same_v<Type, RefCountField>) {
            cfs_assert_simple((lock_->index_node_referencing_number + value) < 0x1FFFF); // 17 bits
            lock_->index_node_referencing_number += value;
        }
        else {
            // already guarded in requires
        }
    }

    template<typename Type>
    requires (std::is_same_v<Type, OomScanCountField>
        || std::is_same_v<Type, RefCountField>)
    void BlockAttributeTable::dec(const uint64_t index, const uint32_t value)
    {
        const auto lock_ = lock(index);
        if constexpr (std::is_same_v<Type, OomScanCountField>) {
            lock_->allocation_oom_scan_per_refresh_count =
                lock_->allocation_oom_scan_per_refresh_count > value
                    ? lock_->allocation_oom_scan_per_refresh_count - value : 0;
        }
        else if constexpr (std::is_same_v<Type, RefCountField>) {
            lock_->index_node_referencing_number =
                lock_->index_node_referencing_number > value
                    ? lock_->index_node_referencing_number - value : 0;
        }
        else {
            // already guarded in requires
        }
    }
}

#endif // CFS_BLOCK_ATTRIBUTE_TABLE_H
