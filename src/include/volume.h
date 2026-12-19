#ifndef CFS_VOLUME_H
#define CFS_VOLUME_H

#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <set>
#include <type_traits>
#include <unordered_map>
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
make_simple_error_class(silent_block_corruption)

namespace cfs
{
    class LastAllocatedBlockField {};
    class RootInodePointerField {};
    class Journal;

    class Volume
    {
    public:
        class BlockLockTable {
        public:
            const uint64_t blocks_ = 0;

        private:
            class LockBitmap : public cfs::Bitmap {
            private:
                std::vector <uint8_t> data;

            public:
                void create(uint64_t size);
            } bitmap;

        public:
            void init() { bitmap.create(blocks_); }

        private:
            // These two are the actual inode/root lock implementation.  They
            // remain thread safe even though the filesystem operations around
            // them are serialised by holding inode block locks.
            std::mutex bitmap_mtx_;
            std::condition_variable cv;

        public:
            void lock(uint64_t index);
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
        Journal * journal_ = nullptr;
        bool sync_poisoned_ = false;
        bool corrupted_ = false;

        // One filesystem operation may stage mutations across many blocks.
        // Before a block first changes, its pre-operation bytes are retained
        // here. A failed operation restores them instead of leaving debris for
        // a later, unrelated operation to commit.
        bool transaction_active_ = false;
        std::set<uint64_t> transaction_dirty_before_;
        std::unordered_map<uint64_t, std::vector<char>> transaction_before_;
        Superblock transaction_header_before_{};
        uint64_t transaction_header_bank_before_ = 0;
        uint64_t transaction_header_pending_before_ = 0;
        bool transaction_header_dirty_before_ = false;

        /// Return the address of one block in the storage mapping.
        [[nodiscard]] char * block_address(uint64_t index) noexcept;

    public:
        /// True after a block checksum mismatch poisoned this mounted volume.
        /// All FileSystem reads and writes then return -EIO until remount.
        [[nodiscard]] bool is_corrupted() const noexcept { return corrupted_; }

        /// True when this instance can no longer accept filesystem work: it
        /// saw silent corruption, or persistence failed and the image must be
        /// reopened so normal construction can replay the WAL.
        [[nodiscard]] bool is_unavailable() const noexcept { return corrupted_ || sync_poisoned_; }

        /// Record a silent metadata/data checksum mismatch, warn once, and
        /// latch the volume-wide EIO poison. This function always throws.
        [[noreturn]] void report_silent_corruption(
            uint64_t block, uint64_t stored_checksum, uint64_t actual_checksum);

        /// Root inode indexes from every valid superblock bank copy. Online
        /// reclamation retains all of these trees so the non-current header
        /// bank remains a real fallback instead of a pointer to freed blocks.
        [[nodiscard]] std::vector<uint64_t> retained_root_pointers() const;

        /// Mark one block as modified. The next sync() checkpoints it through
        /// the write-ahead log when a Journal is attached.
        void mark_dirty(uint64_t index);

        /// Capture original bytes before a raw block mutation. Filesystem
        /// metadata wrappers call this before exposing mutable storage.
        void prepare_block_mutation(uint64_t index);

        /// Scope guard for one filesystem operation. Failure to explicitly
        /// accept the commit rolls staged mutations back to the saved bytes.
        class Transaction {
            Volume *owner_ = nullptr;
            bool active_ = false;
            explicit Transaction(Volume *owner);
        public:
            Transaction(Transaction && other) noexcept;
            Transaction(const Transaction &) = delete;
            Transaction & operator=(Transaction &&) = delete;
            Transaction & operator=(const Transaction &) = delete;
            ~Transaction();
            /// The enclosing WAL commit completed. Discard undo data and stop
            /// treating the operation as in flight.
            void accept_commit() noexcept;
            friend class Volume;
        };

        [[nodiscard]] Transaction begin_transaction();

        /// Commit and checkpoint all dirty blocks.
        void sync();

        const Superblock::StaticInfo static_info_;

        class HeaderAccessor {
        public:
            NO_COPY_OBJ(HeaderAccessor);

        private:
            Volume * parent_ = nullptr;
            Superblock logical_{};
            uint64_t committed_bank_ = 0;
            uint64_t pending_bank_ = 1;
            bool dirty_ = false;

            [[nodiscard]] Superblock::RuntimeInfo load() const { return logical_.runtime_info; }
            void set(const Superblock::RuntimeInfo & info);
            void adopt(const Superblock & record, uint64_t bank);
            void finish_sync() noexcept;

            friend class Volume;

        public:
            [[nodiscard]] Superblock::StaticInfo get_static_info() const noexcept { return parent_->static_info_; }

            template < typename Type >
            requires (std::is_same_v<Type, LastAllocatedBlockField>
                || std::is_same_v<Type, RootInodePointerField>)
            uint64_t get_info();

            /// Return the logical superblock, including pending runtime updates.
            Superblock get_info();

            template < typename Type >
            requires (std::is_same_v<Type, LastAllocatedBlockField>
                || std::is_same_v<Type, RootInodePointerField>)
            void set_info(uint64_t field);

        private:
            HeaderAccessor() noexcept = default;
            ~HeaderAccessor() noexcept = default;

        public:
            friend class Volume;
            friend class Journal;
        } header;

        explicit Volume(std::unique_ptr<VolumeStorage> storage);
        virtual ~Volume() noexcept;

        class BlockLock {
        private:
            Volume * owner_;
            char * data_;
            const uint64_t block_address_;
            const uint64_t block_size_;
            mutable bool dirty_ = false;

            BlockLock(Volume *owner, char *data, const uint64_t block_address, const uint64_t block_size)
                : owner_(owner), data_(data), block_address_(block_address), block_size_(block_size)
            {
                owner_->bitlocker_.lock(block_address_);
            }

        public:
            ~BlockLock() noexcept {
                if (owner_ == nullptr) return;
                try {
                    if (dirty_) owner_->mark_dirty(block_address_);
                } catch (...) {
                }
                owner_->bitlocker_.unlock(block_address_);
            }

            [[nodiscard]] const char * data() const noexcept { return data_; }
            [[nodiscard]] char * mutable_data() const noexcept {
                owner_->prepare_block_mutation(block_address_);
                dirty_ = true;
                return data_;
            }
            void mark_dirty() const noexcept { dirty_ = true; }
            [[nodiscard]] uint64_t size() const noexcept { return block_size_; }

            BlockLock(const BlockLock &) = delete;
            BlockLock & operator=(const BlockLock &) = delete;
            BlockLock(BlockLock && other) noexcept
                : owner_(other.owner_), data_(other.data_), block_address_(other.block_address_),
                  block_size_(other.block_size_), dirty_(other.dirty_) {
                other.owner_ = nullptr;
                other.dirty_ = false;
            }
            BlockLock & operator=(BlockLock &&) = delete;
            friend class Volume;
        };

        [[nodiscard]] BlockLock lock(uint64_t index);

        /// Stable outer operation lock. It uses a reserved slot after the
        /// real block range, so it stays valid while root CoW changes which
        /// inode block is the active root.
        [[nodiscard]] BlockLock root_guard();

        NO_COPY_OBJ(Volume);
        friend class Journal;
        friend class BlockAttributeTable;
        friend class MirroredBlockBitmap;
    };

    template<typename Type> requires (
        std::is_same_v<Type, cfs::LastAllocatedBlockField> ||
        std::is_same_v<Type, cfs::RootInodePointerField>)
    uint64_t Volume::HeaderAccessor::get_info()
    {
        if constexpr (std::is_same_v<Type, cfs::LastAllocatedBlockField>) {
            return load().last_allocated_block;
        } else {
            return load().root_inode_pointer;
        }
    }

    template<typename Type> requires (
        std::is_same_v<Type, cfs::LastAllocatedBlockField> ||
        std::is_same_v<Type, cfs::RootInodePointerField>)
    void Volume::HeaderAccessor::set_info(const uint64_t field)
    {
        auto info = load();
        if constexpr (std::is_same_v<Type, cfs::LastAllocatedBlockField>) {
            info.last_allocated_block = field;
        } else {
            info.root_inode_pointer = field;
        }
        set(info);
    }
}

#endif // CFS_VOLUME_H
