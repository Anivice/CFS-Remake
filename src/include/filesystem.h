#ifndef CFS_FILESYSTEM_H
#define CFS_FILESYSTEM_H

#include "utils.h"
#include <memory>
#include <utility>
#include <vector>
#include <string>
#include "block_allocator.h"
#include "block_attribute_table.h"
#include "block_bitmap.h"
#include "journal.h"
#include "volume.h"
#include <sys/statvfs.h>
#include <filesystem>
#include "inode.h"

namespace cfs
{
    class SnapshotMaintenance;

    class FileSystem {
        friend class Shell;
        friend class SnapshotMaintenance;

    private:
        std::unique_ptr<Volume> cfs_basic_filesystem_;
        Journal journaling_;
        MirroredBlockBitmap mirrored_bitmap_;
        BlockAttributeTable block_attribute_;
        BlockAllocator block_manager_;

    public:
        /// Build the file system on an already initialized Volume. Ownership of
        /// the Volume is transferred to the FileSystem; the concrete storage is
        /// chosen by the caller (memory, mmap or a custom VolumeStorage).
        explicit FileSystem(std::unique_ptr<Volume> volume) :
            cfs_basic_filesystem_(checked_volume(std::move(volume))),
            journaling_(cfs_basic_filesystem_.get()),
            mirrored_bitmap_(cfs_basic_filesystem_.get(), &journaling_),
            block_attribute_(cfs_basic_filesystem_.get(), &journaling_),
            block_manager_(&mirrored_bitmap_, &cfs_basic_filesystem_->header, &block_attribute_, &journaling_)
        { }

        [[nodiscard]] Volume & volume() noexcept { return *cfs_basic_filesystem_; }
        [[nodiscard]] const Volume & volume() const noexcept { return *cfs_basic_filesystem_; }

        /// True after a block checksum mismatch; all normal operations return -EIO.
        [[nodiscard]] bool is_corrupted() const noexcept { return cfs_basic_filesystem_->is_corrupted(); }

        /// Capacity calculated from the allocation bitmap. @p free_blocks is
        /// what the allocator can actually hand out now. @p reclaimable_blocks
        /// is reported separately only after ownership was independently
        /// validated; it is never folded into free capacity.
        struct SpaceInfo
        {
            std::uint64_t total_blocks = 0;
            std::uint64_t allocated_blocks = 0;
            std::uint64_t free_blocks = 0;
            std::uint64_t reclaimable_blocks = 0;
            bool ownership_verified = false;
        };
        [[nodiscard]] SpaceInfo space_info() noexcept;

    private:
        static std::unique_ptr<Volume> checked_volume(std::unique_ptr<Volume> volume)
        {
            if (!volume) {
                throw error::invalid_argument("FileSystem requires a non-null Volume");
            }
            return volume;
        }

        /// Persist the operation's staged changes and then disarm the rollback
        /// guard. If commit() throws, the guard either restores memory (before
        /// any durable marker) or leaves the volume EIO-unavailable so reopen
        /// can replay the committed record.
        void commit_operation(Volume::Transaction & transaction);

        /// Flush completed read-side seals, then safely release unreachable
        /// blocks before a mutation. Returns zero or a negative errno.
        [[nodiscard]] int reclaim_before_operation(bool force = false) noexcept;

        using deferenced_pairs_t = struct {
            std::shared_ptr < Inode > child;
            std::vector < std::shared_ptr < Directory > > parents;
        };

        using vpath_t = std::vector<std::string>;

        std::shared_ptr<Directory> make_root_inode();

        template < class InodeType >
        requires (std::is_same_v<InodeType, Inode> || std::is_same_v<InodeType, Directory>)
        InodeType make_child_inode(uint64_t index, Inode * parent) {
            return InodeType(index, cfs_basic_filesystem_.get(), &block_manager_, &journaling_, &block_attribute_, parent);
        }

        deferenced_pairs_t deference_inode_from_path(vpath_t);

        bool is_snapshot_root(uint64_t index)
        {
            return block_attribute_.get<BlockStatusField>(index) == BlockStatus::SnapshotEntryPoint;
        }

        template < typename Type >
        bool is_snapshot_entry(const Type & list)
        {
            return std::ranges::any_of(list, [&](const auto & p)
            {
                return p != nullptr && is_snapshot_root(p->get_stat().st_ino);
            });
        }

        template < typename Type1, typename Type2 >
        bool check_entry(const Type1 & list, const Type2 & child)
        {
            std::vector< Inode *> children;
            children.push_back(child.get());
            return is_snapshot_entry(list) || is_snapshot_entry(children); // any_of
        };


    public:
        /// get attributes from an inode by path
        /// @param path Full path
        /// @param stbuf stat buffer
        /// @return 0 means good, negative + errno means error
        int do_getattr(const std::string & path, struct stat *stbuf) noexcept;

        /// read dir
        /// @param path Full path
        /// @param entries path entry, '.' and '..' included
        /// @return 0 means good, negative + errno means error
        int do_readdir(const std::string & path, std::vector < std::string > & entries) noexcept;

        /// make a dir
        /// @param path Full path
        /// @param mode permissions
        /// @return 0 means good, negative + errno means error
        int do_mkdir(const std::string & path, mode_t mode) noexcept;

        /// change ownership info
        /// @param path Full path
        /// @param uid UID
        /// @param gid GID
        /// @return 0 means good, negative + errno means error
        int do_chown(const std::string & path, uid_t uid, gid_t gid) noexcept;

        /// change permission info
        /// @param path Full path
        /// @param mode permissions
        /// @return 0 means good, negative + errno means error
        int do_chmod(const std::string &  path, mode_t mode) noexcept;

        /// Create a non-dir file inode
        /// @param path Full path
        /// @param mode permissions
        /// @return 0 means good, negative + errno means error
        int do_create(const std::string & path, mode_t mode) noexcept;

        /// sync the filesystem
        /// @return 0 means good, negative + errno means error
        int do_flush() noexcept;

        /// release a file. actually it only flush the fs
        int do_release(const std::string &) noexcept { return do_flush(); }

        /// Check for permissions, see if it can be read
        /// @param path Full path
        /// @param mode permissions
        /// @return 0 means good, negative + errno means error
        int do_access(const std::string & path, int mode) noexcept;

        /// open a file, but actually it checks for permissions and existences only
        /// @param path Full path
        /// @return 0 means good, negative + errno means error
        int do_open(const std::string & path) noexcept;

        /// read a file
        /// @param path Full path
        /// @param buffer
        /// @param size
        /// @param offset
        /// @return 0 means good, negative + errno means error
        int do_read(const std::string & path, char * buffer, size_t size, off_t offset) noexcept;

        /// write to a file
        /// @param path Full path
        /// @param buffer
        /// @param size
        /// @param offset
        /// @return 0 means good, negative + errno means error
        int do_write(const std::string &  path, const char * buffer, size_t size, off_t offset) noexcept;

        /// change time
        /// @param path Full path
        /// @param tv [0] => atim, [1] => mtim
        /// @return 0 means good, negative + errno means error
        int do_utimens(const std::string & path, const timespec tv[2]) noexcept;

        /// remove a file
        /// @param path Full path
        /// @return 0 means good, negative + errno means error
        int do_unlink(const std::string & path) noexcept;

        /// remove an empty directory
        /// @param path Full path
        /// @return 0 means good, negative + errno means error
        int do_rmdir(const std::string & path) noexcept;

        /// Sync filesystem
        /// @return 0 means good, negative + errno means error
        int do_fsync(const std::string &, int) noexcept { return do_flush(); }

        /// wrapped to sync
        /// @return 0 means good, negative + errno means error
        int do_releasedir(const std::string & ) noexcept { return do_flush(); }

        /// wrapped to sync
        /// @return 0 means good, negative + errno means error
        int do_fsyncdir(const std::string &, int) noexcept { return do_flush(); }

        /// Resize a file
        /// @param path Full path
        /// @param size new size
        /// @return 0 means good, negative + errno means error
        int do_truncate(const std::string & path, off_t size) noexcept;

        /// Create a symlink from path to target
        /// @param path Src full path
        /// @param target target full path
        /// @return 0 means good, negative + errno means error
        int do_symlink(const std::string & path, const std::string & target) noexcept;

        /// Create a snapshot by name
        /// @param name snapshot name
        /// @return 0 means good, negative + errno means error
        int do_snapshot(const std::string & name) noexcept;

        /// Rollback to a snapshot state
        /// @param name snapshot name
        /// @return 0 means good, negative + errno means error
        int do_rollback(const std::string & name) noexcept;

        /// Relink an inode
        /// @param path Old path
        /// @param new_path New path
        /// @return 0 means good, negative + errno means error
        int do_rename(const std::string & path, const std::string & new_path, int flags) noexcept;

        /// Create an empty file with defined size
        /// @param path full path
        /// @param mode perm
        /// @param offset offset
        /// @param length len
        /// @return 0 means good, negative + errno means error
        int do_fallocate(const std::string & path, int mode, off_t offset, off_t length) noexcept;

        /// wrapped to do_getattr
        int do_fgetattr(const std::string & path, struct stat * statbuf) noexcept { return do_getattr(path, statbuf); }

        /// wrapped to do_truncate
        int do_ftruncate(const std::string & path, off_t length) noexcept { return do_truncate(path, length); }

        /// read link content
        /// @param path full path
        /// @param buffer buffer
        /// @param size buffer size
        /// @return 0 means good, negative + errno means error
        int do_readlink(const std::string & path, char * buffer, size_t size) noexcept;

        /// Make a special file
        /// @param path full path
        /// @param mode perm
        /// @param device st_dev
        /// @return 0 means good, negative + errno means error
        int do_mknod(const std::string &  path, mode_t mode, dev_t device) noexcept;

        /// get file system state
        struct statvfs do_fstat() noexcept;

    };
} // cfs

#endif //CFS_FILESYSTEM_H
