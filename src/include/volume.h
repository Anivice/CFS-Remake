#ifndef CFS_VOLUME_H
#define CFS_VOLUME_H

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "bitmap.h"
#include "cfs_format.h"
#include "error.h"
#include "utils.h"
#include "volume_storage.h"

make_simple_error_class(cannot_even_read_cfs_header_in_that_small_tiny_file)
make_simple_error_class(not_even_a_cfs_filesystem)
make_simple_error_class(filesystem_head_corrupt_and_unable_to_recover)
make_simple_error_class(invalid_argument)

namespace cfs
{
    class LastAllocatedBlockField {};
    class AllocatedNonCowBlocksField {};
    class RootInodePointerField {};
    class MountTimestampField {};
    class LastCheckTimestampField {};
    class RuntimeFlagsField {};
    class MirroredBlockBitmap;
    class Journal;

    class Volume
    {
    public:
        struct ControlFlags {
            uint64_t no_pointer_and_storage_cow:1; // disable root CoW, storage CoW, and all kinds of snapshots
            uint64_t _reserved_:63;
        };

        std::atomic < ControlFlags > global_control_flags;
        class BlockLockTable {
        public:
            const uint64_t blocks_ = 0;

        private:
            class LockBitmap : public cfs::Bitmap {
            private:
                std::vector <uint8_t> data;

            public:
                /// init bitmap
                /// @param size bitmap size
                /// @throws cfs::error::assertion_failed (thrown by init())
                void create(uint64_t size);
            } bitmap;

        public:
            /// init bitmap
            /// @throws cfs::error::assertion_failed (thrown by bitmap::init())
            void init() { bitmap.create(blocks_); }

        private:
            std::mutex bitmap_mtx_;
            std::condition_variable cv;

        public:
            /// lock by index
            /// @param index Block ID index
            void lock(uint64_t index);

            /// unlock by index
            /// @param index Block ID index
            void unlock(uint64_t index);

            NO_COPY_OBJ(BlockLockTable);
            BlockLockTable() noexcept = default;
            ~BlockLockTable() noexcept = default;

            friend class Volume;
        };

    private:
        std::unique_ptr<VolumeStorage> storage_;
        BlockLockTable bitlocker_;
        std::set<uint64_t> dirty_blocks_;
        mutable std::mutex dirty_mutex_;

        /// Return the address of one block in the storage mapping.
        /// The pointer is stable until the storage is destroyed.
        [[nodiscard]] char * block_address(uint64_t index) noexcept;

    public:
        /// Mark one block as modified. The next sync() will pass exactly this
        /// block's byte range to the storage backend.
        void mark_dirty(uint64_t index);

        /// Persist all dirty blocks through the storage backend. Each backend
        /// sync call receives one block's byte offset and length.
        void sync();

        const Superblock::StaticInfo static_info_;

        class HeaderAccessor {
        public:
            NO_COPY_OBJ(HeaderAccessor);

        private:
            Volume * parent_ = nullptr;
            const uint64_t tailing_header_blk_id_ = 0;
            Superblock * fs_head = nullptr;
            Superblock * fs_end = nullptr;
            std::mutex mtx_;

            /// get runtime info from header blocks (both tailing and leading)
            /// @return Runtime info
            Superblock::RuntimeInfo load();

            /// set runtime info to header blocks (both tailing and leading)
            /// @param info New runtime info
            void set(const Superblock::RuntimeInfo &info);

        public:

            /// Get static info
            /// @return Static info
            [[nodiscard]] Superblock::StaticInfo get_static_info() const noexcept { return parent_->static_info_; }

            /// get header info (one entry)
            template < typename Type >
            requires
                (std::is_same_v<Type, LastAllocatedBlockField>
                    || std::is_same_v<Type, AllocatedNonCowBlocksField>
                    // || std::is_same_v<Type, allocation_bitmap_checksum>
                    || std::is_same_v<Type, RootInodePointerField>
                    || std::is_same_v<Type, MountTimestampField>
                    || std::is_same_v<Type, LastCheckTimestampField>
                    || std::is_same_v<Type, RuntimeFlagsField>)
            uint64_t get_info();

            /// get header info (full entry)
            Superblock get_info();

            /// set header entry
            template < typename Type >
            requires
                (std::is_same_v<Type, LastAllocatedBlockField>
                    || std::is_same_v<Type, AllocatedNonCowBlocksField>
                    // || std::is_same_v<Type, allocation_bitmap_checksum>
                    || std::is_same_v<Type, RootInodePointerField>
                    || std::is_same_v<Type, MountTimestampField>
                    || std::is_same_v<Type, LastCheckTimestampField>
                    || std::is_same_v<Type, RuntimeFlagsField>)
            void set_info(uint64_t field);

            template < typename Type >
            requires
                (std::is_same_v<Type, LastAllocatedBlockField>
                    || std::is_same_v<Type, AllocatedNonCowBlocksField>)
                    // || std::is_same_v<Type, allocation_bitmap_checksum>
            void inc();

            template < typename Type >
            requires
                (std::is_same_v<Type, LastAllocatedBlockField>
                    || std::is_same_v<Type, AllocatedNonCowBlocksField>)
                    // || std::is_same_v<Type, allocation_bitmap_checksum>
            void dec();

        private:
            HeaderAccessor() noexcept = default;
            ~HeaderAccessor() noexcept = default;

        public:
            friend class Volume;
        } header;

        /// Validate headers, repair them if possible, and create the block lock table.
        /// The caller owns the storage object and hands it over to the Volume.
        /// @param storage Initialized byte storage. Volume does not open files or map memory.
        /// @throws cfs::error::cannot_even_read_cfs_header_in_that_small_tiny_file Too small
        /// @throws cfs::error::not_even_a_cfs_filesystem Not CFS
        /// @throws cfs::error::filesystem_head_corrupt_and_unable_to_recover FS corrupt
        explicit Volume(std::unique_ptr<VolumeStorage> storage);

        /// lock guard
        class BlockLock {
        private:
            Volume * owner_;
            char * data_;
            const uint64_t block_address_;
            const uint64_t block_size_;
            mutable bool dirty_ = false;

            /// make lock guard
            /// @param owner Volume owning the block
            /// @param data block data
            /// @param block_address block ID
            /// @param block_size Block size
            /// @throws cfs::error::assertion_failed out of bounds
            BlockLock(Volume *owner, char *data, const uint64_t block_address, const uint64_t block_size)
                :
                owner_(owner),
                data_(data),
                block_address_(block_address),
                block_size_(block_size) {
                owner_->bitlocker_.lock(block_address_);
            }

        public:
            /// Mark the block dirty before releasing the guard when it was modified.
            ~BlockLock() noexcept {
                try {
                    if (dirty_) owner_->mark_dirty(block_address_);
                } catch (...) {
                }
                owner_->bitlocker_.unlock(block_address_);
            }

            /// Get the read-only view of the currently locked block.
            [[nodiscard]] const char * data() const noexcept { return data_; }

            /// Get a writable view. The block is marked dirty and will be passed
            /// to the storage backend by the next Volume::sync().
            [[nodiscard]] char * mutable_data() const noexcept {
                dirty_ = true;
                return data_;
            }

            /// Mark this block dirty without taking a writable pointer.
            void mark_dirty() const noexcept { dirty_ = true; }

            /// return accessible size
            /// @return accessible size
            [[nodiscard]] uint64_t size() const noexcept { return block_size_; }

            NO_COPY_OBJ(BlockLock);
            friend class Volume;
        };

        /// Lock a certain block
        /// @param index Block ID to lock
        /// @return lock_guard
        /// @throws cfs::error::assertion_failed Invalid arguments
        [[nodiscard]] BlockLock lock(uint64_t index);

        /// Flush dirty blocks and update the clean flag.
        virtual ~Volume() noexcept;

        NO_COPY_OBJ(Volume);

        friend class MirroredBlockBitmap;
        friend class Journal;
    };

    template<typename Type> requires (
        std::is_same_v<Type, cfs::LastAllocatedBlockField> ||
        std::is_same_v<Type, cfs::AllocatedNonCowBlocksField> ||
        // std::is_same_v<Type, cfs::allocation_bitmap_checksum> ||
        std::is_same_v<Type, cfs::RootInodePointerField> ||
        std::is_same_v<Type, cfs::MountTimestampField> ||
        std::is_same_v<Type, cfs::LastCheckTimestampField> ||
        std::is_same_v<Type, cfs::RuntimeFlagsField>)
    uint64_t Volume::HeaderAccessor::get_info()
    {
        std::lock_guard lock(mtx_);
        if constexpr (std::is_same_v<Type, cfs::LastAllocatedBlockField>) {
            return load().last_allocated_block;
        }
        if constexpr (std::is_same_v<Type, cfs::AllocatedNonCowBlocksField>) {
            return load().allocated_non_cow_blocks;
        }
        // if constexpr (std::is_same_v<Type, cfs::allocation_bitmap_checksum>) {
            // return load().allocation_bitmap_checksum;
        // }
        if constexpr (std::is_same_v<Type, cfs::RootInodePointerField>) {
            return load().root_inode_pointer;
        }
        if constexpr (std::is_same_v<Type, cfs::MountTimestampField>) {
            return load().mount_timestamp;
        }
        if constexpr (std::is_same_v<Type, cfs::LastCheckTimestampField>) {
            return load().last_check_timestamp;
        }  // last time check ran
        if constexpr (std::is_same_v<Type, cfs::RuntimeFlagsField>) {
            const auto flags_ = load().flags;
            return *(uint64_t*)&flags_;
        }

        return 0;
    }

    template<typename Type> requires (
        std::is_same_v<Type, cfs::LastAllocatedBlockField> ||
        std::is_same_v<Type, cfs::AllocatedNonCowBlocksField> ||
        // std::is_same_v<Type, cfs::allocation_bitmap_checksum> ||
        std::is_same_v<Type, cfs::RootInodePointerField> ||
        std::is_same_v<Type, cfs::MountTimestampField> ||
        std::is_same_v<Type, cfs::LastCheckTimestampField> ||
        std::is_same_v<Type, cfs::RuntimeFlagsField>)
    void Volume::HeaderAccessor::set_info(const uint64_t field)
    {
        std::lock_guard lock(mtx_);
        auto info = load();
        if constexpr (std::is_same_v<Type, cfs::LastAllocatedBlockField>) {
            info.last_allocated_block = field;
        }
        else if constexpr (std::is_same_v<Type, cfs::AllocatedNonCowBlocksField>) {
            info.allocated_non_cow_blocks = field;
        }
        // else if constexpr (std::is_same_v<Type, cfs::allocation_bitmap_checksum>) {
            // info.allocation_bitmap_checksum = field;
        // }
        else if constexpr (std::is_same_v<Type, cfs::RootInodePointerField>) {
            info.root_inode_pointer = field;
        }
        else if constexpr (std::is_same_v<Type, cfs::MountTimestampField>) {
            info.mount_timestamp = field;
        }
        else if constexpr (std::is_same_v<Type, cfs::LastCheckTimestampField>) {
            info.last_check_timestamp = field;
        }  // last time check ran
        else if constexpr (std::is_same_v<Type, cfs::RuntimeFlagsField>) {
            *(uint64_t*)&info.flags = field;
        }

        set(info);
    }

    template<typename Type> requires (
        std::is_same_v<Type, cfs::LastAllocatedBlockField> ||
        std::is_same_v<Type, cfs::AllocatedNonCowBlocksField>
        // std::is_same_v<Type, cfs::allocation_bitmap_checksum> ||
        )
    void Volume::HeaderAccessor::inc()
    {
        std::lock_guard lock(mtx_);
        auto info = load();
        if constexpr (std::is_same_v<Type, cfs::LastAllocatedBlockField>) {
            info.last_allocated_block++;
        }
        else if constexpr (std::is_same_v<Type, cfs::AllocatedNonCowBlocksField>) {
            info.allocated_non_cow_blocks++;
        }
        // else if constexpr (std::is_same_v<Type, cfs::allocation_bitmap_checksum>) {
            // info.allocation_bitmap_checksum ++;
        // }
        set(info);
    }

    template<typename Type> requires (
        std::is_same_v<Type, cfs::LastAllocatedBlockField> ||
        std::is_same_v<Type, cfs::AllocatedNonCowBlocksField>)
    void Volume::HeaderAccessor::dec()
    {
        std::lock_guard lock(mtx_);
        auto info = load();
        if constexpr (std::is_same_v<Type, cfs::LastAllocatedBlockField>) {
            if (info.last_allocated_block > 0)
                info.last_allocated_block--;
        }
        else if constexpr (std::is_same_v<Type, cfs::AllocatedNonCowBlocksField>) {
            if (info.allocated_non_cow_blocks > 0)
                info.allocated_non_cow_blocks--;
        }
        set(info);
    }
}


#endif // CFS_VOLUME_H
