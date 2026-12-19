#ifndef CFS_INODE_DATA_H
#define CFS_INODE_DATA_H

#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "block_allocator.h"
#include "block_attribute_table.h"
#include "cfs_format.h"
#include "journal.h"
#include "volume.h"

namespace cfs
{
    class Inode;
    class InodeData : protected InodeLayout
    {
        std::vector < uint8_t > before_;
        bool inode_checksum_unsealed_ = false;

    protected:
        Volume::BlockLock inode_effective_lock_;
        Volume * parent_fs_governor_;
        BlockAllocator * block_manager_;
        Journal * journal_;
        BlockAttributeTable * block_attribute_;
        const uint64_t block_size_;
        const uint64_t block_index_;

        struct LinearizedBlocks {
            std::vector < uint64_t > level1_pointers;
            std::vector < uint64_t > level2_pointers;
            std::vector < uint64_t > level3_pointers;
        };

        struct AllocationMap {
            std::vector < std::pair < uint64_t, bool > > level1_pointers;
            std::vector < std::pair < uint64_t, bool > > level2_pointers;
            std::vector < std::pair < uint64_t, bool > > level3_pointers;
        };

        struct BlockLayoutDescriptor {
            uint64_t level1_pointers;
            uint64_t level2_pointers;
            uint64_t level3_pointers;
        };

        class PageLock
        {
            Volume::BlockLock lock_;
            InodeData * parent_;
            std::vector < uint8_t > before_;
            const uint64_t index_;
            bool checksum_unsealed_ = false;

        public:
            const Volume::BlockLock * operator->() const { return &lock_; }

            /**
             * Automatic page lock
             * @param index Page index
             * @param fs Filesystem manager
             * @param parent Service parent
             */
            PageLock(uint64_t index, Volume * fs, InodeData * parent);

            /// page destructor, automatically commit checksum changes
            ~PageLock();
        };

        friend class PageLock;

        /// lock data block ID
        /// @param index data block ID
        /// @param linker Linker statement flag. Set to false and attempt to read a pointer will cause error
        /// @return page lock
        [[nodiscard]] PageLock lock_page(uint64_t index, bool linker = false);

        /// copy-on-write for one block
        /// @param index Block index
        /// @param linker Linker statement flag. Set to false and attempt to read a pointer will cause error
        /// @return Redundancy block index
        uint64_t copy_on_write(uint64_t index, bool linker = false);

        /// Linearize all blocks by st_size
        /// @return linearized pointers in std::vector <uint64_t> * 3 struct
        [[nodiscard]] LinearizedBlocks linearize_all_blocks();

        /// calculate how many pointers for each level
        /// @return pointers required for each level for this particular size
        [[nodiscard]] BlockLayoutDescriptor size_to_linearized_block_descriptor(uint64_t size) const;

        /// Smart allocator and deallocator
        /// @tparam FuncAlloc Allocator
        /// @tparam FuncDealloc Deallocator
        template < Allocator_ FuncAlloc, Deallocator_ FuncDealloc >
        class BlockReallocationGuard {
        public:
            FuncAlloc alloc_; // alloc call back
            FuncDealloc dealloc_; // dealloc call back
            uint64_t block_index_ = UINT64_MAX; // block index, inited or allocated
            bool control_ = true; // is this block under SA's control, if not SA performs nothing
            bool allocated_by_smart_ = false; // is this blocked allocated by SA or inited from external source
            uint8_t block_type_ = BlockType::StorageBlock; // filled info when allocation, not synced from attribute table

            /// Create a smart allocator
            /// @param alloc Allocator
            /// @param dealloc Deallocator
            /// @param block_index initialized block index (for deallocation)
            /// @param control If this block is under smart allocator's control, if not SA does nothing
            /// @param BlockTypeField filled info in attribute table
            explicit BlockReallocationGuard(FuncAlloc alloc, FuncDealloc dealloc, uint64_t block_index, bool control, uint8_t BlockTypeField);

            /// Blank allocator
            /// @param alloc Allocator
            /// @param dealloc Deallocator
            /// @param BlockTypeField filled info in attribute table
            BlockReallocationGuard(FuncAlloc alloc, FuncDealloc dealloc, const uint8_t BlockTypeField)
            : alloc_(alloc), dealloc_(dealloc), block_type_(BlockTypeField) {
                if (control_) { block_index_ = alloc(block_type_); allocated_by_smart_ = true; }
            }

            ~BlockReallocationGuard() {
                if (control_ && block_index_ != 0) { dealloc_(block_index_); }
            }
        };

        /// Reallocate blocks by descriptor table
        /// @param descriptor Descriptor table, generated by size_to_linearized_block_descriptor()
        /// @return Allocation map
        AllocationMap reallocate_linearized_block_by_descriptor(const BlockLayoutDescriptor & descriptor);

        /// Write allocation map to inode indexes
        /// @param descriptor allocation map, generated from reallocate_linearized_block_by_descriptor() or your own
        void commit_from_linearized_block(AllocationMap descriptor);

        /// basically, commit_from_linearized_block(reallocate_linearized_block_by_descriptor(desc))
        /// @param descriptor descriptor table
        void commit_from_block_descriptor(const BlockLayoutDescriptor & descriptor);

        /// resize this inode
        /// @param new_size New size
        void resize_unblocked(uint64_t new_size);

        /// write to inode data
        /// write automatically resizes when offset+size > st_size, but will not shrink
        /// you have to call resize(0) to shrink the inode
        /// @param data src
        /// @param size write size
        /// @param offset write offset
        /// @return size written
        uint64_t write_unblocked(const char * data, uint64_t size, uint64_t offset, bool hole_write = false);

        /// Mark the inode metadata block as modified and refresh its checksum
        /// before returning to the caller. The checksum must be part of the
        /// same WAL transaction as the metadata, not deferred to a destructor
        /// that may run after the operation already committed.
        void mark_inode_dirty()
        {
            inode_effective_lock_.mark_dirty();
            block_attribute_->set<BlockChecksumField>(block_index_,
                utils::arithmetic::hash22(
                    reinterpret_cast<const uint8_t *>(inode_effective_lock_.data()),
                    inode_effective_lock_.size()));
        }

    public:
        /// Create a low level inode service routine
        /// @param index Inode index
        /// @param parent_fs_governor
        /// @param block_manager
        /// @param journal
        /// @param block_attribute
        InodeData(
            uint64_t index,
            Volume * parent_fs_governor,
            BlockAllocator * block_manager,
            Journal * journal,
            BlockAttributeTable * block_attribute);

        ~InodeData();

        /// Read inode data
        /// @param data dest
        /// @param size read size
        /// @param offset read offset
        /// @return size read
        uint64_t read(char * data, uint64_t size, uint64_t offset);

        /// write to inode data
        /// write automatically resizes when offset+size > st_size, but will not shrink
        /// you have to call resize(0) to shrink the inode
        /// @param data src
        /// @param size write size
        /// @param offset write offset
        /// @return size written
        uint64_t write(const char * data, uint64_t size, uint64_t offset) {
            return write_unblocked(data, size, offset);
        }

        // !!! The following are metadata editing functions that should be called from Inode
        // to create copy-on-write redundancies, which, inode service routine is incapable of doing !!!

        /// resize this inode
        /// @param new_size New size
        void resize(uint64_t new_size);

        void chdev(dev_t dev);                // change st_dev
        void chrdev(dev_t dev);             // change st_rdev
        void chmod(mode_t mode);               // change st_mode
        void chown(uid_t uid, gid_t gid);       // change st_uid, st_gid
        void set_atime(timespec st_atim);   // change st_atim
        void set_ctime(timespec st_ctim);   // change st_ctim
        void set_mtime(timespec st_mtim);   // change st_mtim

        /// List every data-region block owned by this inode: the inode block,
        /// pointer blocks and data blocks.  Used by snapshot ownership scans.
        [[nodiscard]] std::vector<uint64_t> referenced_blocks();

        /// get struct stat
        [[nodiscard]] stat get_stat ();

        friend class Inode;
        friend class Directory;
    };

    template<Allocator_ FuncAlloc, Deallocator_ FuncDealloc>
    InodeData::BlockReallocationGuard<FuncAlloc, FuncDealloc>::
    BlockReallocationGuard(FuncAlloc alloc, FuncDealloc dealloc,
        const uint64_t block_index,
        const bool control,
        const uint8_t BlockTypeField)
    : alloc_(alloc), dealloc_(dealloc), block_index_(block_index), control_(control), block_type_(BlockTypeField) { }
}

#endif // CFS_INODE_DATA_H
