#ifndef CFS_BLOCK_ATTRIBUTE_TABLE_H
#define CFS_BLOCK_ATTRIBUTE_TABLE_H

#include <cstdint>
#include <cstring>
#include <type_traits>
#include <vector>

#include "cfs_format.h"
#include "error.h"
#include "utils.h"
#include "volume.h"

namespace cfs
{
    class Journal;
    class BlockStatusField { };
    class BlockTypeField { };
    class OomScanCountField { };
    class BlockChecksumField { };
    class BlockChecksumSealedField { };

    class BlockAttributeTable
    {
        Volume * parent_fs_governor_;
        // Every logical attribute index has a lock bit; pages themselves are
        // protected by the block lock while a locked entry exists.
        cfs::Volume::BlockLockTable location_lock_;

    public:
        /// Copy the whole attribute table as it is stored on disk.
        std::vector<uint8_t> dump()
        {
            const uint64_t map_len = parent_fs_governor_->static_info_.data_table_end
                - parent_fs_governor_->static_info_.data_table_start;
            std::vector<uint8_t> bytes(map_len * sizeof(uint32_t), 0);
            for (uint64_t i = 0; i < map_len; i++) {
                uint32_t raw = 0;
                const BlockAttribute attr = get(i);
                std::memcpy(&raw, &attr, sizeof(raw));
                std::memcpy(bytes.data() + i * sizeof(uint32_t), &raw, sizeof(raw));
            }
            return bytes;
        }

        explicit BlockAttributeTable(Volume * parent_fs_governor, Journal * journal = nullptr);

        /// Formatter hook: install the independent seals for the initially
        /// zeroed attribute pages. Must run before the first table is opened.
        static void initialize_checksum_seals(Volume & volume);

        class LockedEntry {
            BlockAttribute before_{};
            BlockAttributeTable * parent_;
            BlockAttribute * data_;
            const uint64_t index_;
            uint64_t page_ = 0;

            explicit LockedEntry(BlockAttributeTable * parent, uint64_t index);

        public:
            [[nodiscard]] BlockAttribute * operator->() const { return data_; }
            [[nodiscard]] BlockAttribute & operator*() const { return *data_; }
            ~LockedEntry();

            friend class BlockAttributeTable;
            NO_COPY_OBJ(LockedEntry)
        };

    protected:
        [[nodiscard]] LockedEntry lock(const uint64_t index) { return LockedEntry(this, index); }

    private:
        [[nodiscard]] uint64_t checksum_block(uint64_t attribute_page) const noexcept;
        [[nodiscard]] AttributePageSeal & seal(uint64_t attribute_page) noexcept;
        [[nodiscard]] const AttributePageSeal & seal(uint64_t attribute_page) const noexcept;
        void verify_attribute_page(uint64_t attribute_page);
        void refresh_attribute_page_seal(uint64_t attribute_page);

    public:
        BlockAttribute get(const uint64_t index) { return *lock(index); }

        template < typename Type >
        requires (std::is_same_v<Type, BlockStatusField>
            || std::is_same_v<Type, BlockTypeField>
            || std::is_same_v<Type, OomScanCountField>
            || std::is_same_v<Type, BlockChecksumField>
            || std::is_same_v<Type, BlockChecksumSealedField>)
        uint32_t get(uint64_t index);

        template < typename Type >
        requires (std::is_same_v<Type, BlockStatusField>
            || std::is_same_v<Type, BlockTypeField>
            || std::is_same_v<Type, OomScanCountField>
            || std::is_same_v<Type, BlockChecksumField>
            || std::is_same_v<Type, BlockChecksumSealedField>)
        void set(uint64_t index, uint32_t value);

        template < typename Type >
        requires (std::is_same_v<Type, OomScanCountField>)
        void inc(uint64_t index, uint32_t value = 1);

        template < typename Type >
        requires (std::is_same_v<Type, OomScanCountField>)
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
        || std::is_same_v<Type, OomScanCountField>
        || std::is_same_v<Type, BlockChecksumField>
        || std::is_same_v<Type, BlockChecksumSealedField>)
    uint32_t BlockAttributeTable::get(const uint64_t index)
    {
        if constexpr (std::is_same_v<Type, BlockStatusField>) return lock(index)->block_status;
        else if constexpr (std::is_same_v<Type, BlockTypeField>) return lock(index)->block_type;
        else if constexpr (std::is_same_v<Type, OomScanCountField>) return lock(index)->allocation_oom_scan_per_refresh_count;
        else if constexpr (std::is_same_v<Type, BlockChecksumSealedField>) return lock(index)->checksum_sealed;
        else return lock(index)->block_checksum;
    }

    template<typename Type>
    requires (std::is_same_v<Type, BlockStatusField>
        || std::is_same_v<Type, BlockTypeField>
        || std::is_same_v<Type, OomScanCountField>
        || std::is_same_v<Type, BlockChecksumField>
        || std::is_same_v<Type, BlockChecksumSealedField>)
    void BlockAttributeTable::set(const uint64_t index, const uint32_t value)
    {
        auto lock_ = lock(index);
        if constexpr (std::is_same_v<Type, BlockStatusField>) lock_->block_status = value;
        else if constexpr (std::is_same_v<Type, BlockTypeField>) lock_->block_type = value;
        else if constexpr (std::is_same_v<Type, OomScanCountField>) lock_->allocation_oom_scan_per_refresh_count = value;
        else if constexpr (std::is_same_v<Type, BlockChecksumSealedField>) lock_->checksum_sealed = value != 0;
        else {
            cfs_assert_simple((value & ~0x3FFFFFu) == 0);
            lock_->block_checksum = value;
            lock_->checksum_sealed = 1;
        }
    }

    template<typename Type>
    requires (std::is_same_v<Type, OomScanCountField>)
    void BlockAttributeTable::inc(const uint64_t index, const uint32_t value)
    {
        const auto lock_ = lock(index);
        if ((lock_->allocation_oom_scan_per_refresh_count + value) <= 0xF) {
            lock_->allocation_oom_scan_per_refresh_count += value;
        }
    }

    template<typename Type>
    requires (std::is_same_v<Type, OomScanCountField>)
    void BlockAttributeTable::dec(const uint64_t index, const uint32_t value)
    {
        const auto lock_ = lock(index);
        lock_->allocation_oom_scan_per_refresh_count =
            lock_->allocation_oom_scan_per_refresh_count > value
                ? lock_->allocation_oom_scan_per_refresh_count - value : 0;
    }
}

#endif // CFS_BLOCK_ATTRIBUTE_TABLE_H
