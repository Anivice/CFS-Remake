#ifndef CFS_INODE_H
#define CFS_INODE_H

#include "inode_data.h"
#include "tsl/hopscotch_map.h"
#include "tsl/bhopscotch_map.h"

make_simple_error_class(cannot_initialize_dentry_on_non_dentry_inodes)
make_simple_error_class(cannot_initialize_non_dentry_on_dentry_inodes)

namespace cfs
{
    class Directory; /// directory entry
    class SnapshotMaintenance;

    /// inode
    class Inode {
        friend class SnapshotMaintenance;
    protected:
        struct {
            Volume * parent_fs_governor;
            BlockAllocator * block_manager;
            Journal * journal;
            BlockAttributeTable * block_attribute;
        } inode_construct_info_ { };

        Inode * parent_inode_; /// parent
        std::unique_ptr < InodeData > referenced_inode_; /// referenced inode
        uint64_t current_referenced_inode_; /// referenced inode number
        const decltype(inode_construct_info_.parent_fs_governor->static_info_) * static_info_; /// static info so I don't have to type
        uint64_t dentry_start_ = 0; /// dentry info offset, for root metadata jump

        std::mutex operation_mutex_;
#if DEBUG
        std::unordered_map <std::string, uint64_t>
#else
        tsl::hopscotch_map <std::string, uint64_t>
#endif
        dentry_map_; /// name -> inode dentry

#if DEBUG
        std::unordered_map <uint64_t, std::string>
#else
        tsl::hopscotch_map <uint64_t, std::string>
#endif
        dentry_map_reversed_search_map_; /// reversed search map, inode -> name

        [[nodiscard]] mode_t inode_type() const { return referenced_inode_->get_stat().st_mode & S_IFMT; } // POSIX types

        // [DENTRY SIGNARURE] -> cfs_magic_number
        // LZ4 Compression size [int]
        // LZ4 Compressed data: [STRING]'0'[64BIT INODE]

        /// save dentry map to disk
        void save_dentry_unblocked();

        /// read dentry from the disk
        void read_dentry_unblocked();

        /// dump raw inode data as std::vector <uint8_t>
        /// @return Raw inode data as std::vector<uint8_t>, size is block size
        std::vector<uint8_t> dump_inode_raw() const;

        /// CoW. if CoW happened, current inode reference will be changed automatically
        void copy_on_write();

        /// CoW on dentry level.
        /// Changes will be reflected from child to parent one by one until it reaches root
        /// where it effectively saves all fs info before any changes occur, thus snapshots can have their
        /// own overview of the whole filesystem.
        /// This is from WAFL (Write Anywhere File Layout), a 90s UNIX NFS (Network File System) where
        /// a concept called "per-snapshot bitmap" was firstly introduced.
        /// More info: Dave Hitz, James Lau, and Michael Malcolm: File System Design for an NFS File Server Appliance, 1994
        /// (https://www.netapp.com/media/23880-file-system-design.pdf)
        void root_cow();

        /// @param cow_index Current child inode index
        /// @param content Inode content for CoW. Parent cannot lock inode when it's in use so
        /// @return New inode index, you should immediately switch your reference if inode index changes
        uint64_t copy_on_write_invoked_from_child(uint64_t cow_index, const std::vector<uint8_t> & content);

        /// get struct stat
        [[nodiscard]] struct stat get_stat_unblocked() const { return this->referenced_inode_->get_stat(); }

        /// Return inode content size
        uint64_t size_unblocked() const { return referenced_inode_->metadata->st_size; }

    public:
        NO_COPY_OBJ(Inode)

        /// Create an inode
        /// @param index Inode index
        /// @param parent_fs_governor
        /// @param block_manager
        /// @param journal
        /// @param block_attribute
        /// @param parent_inode Parent inode, always Directory
        Inode(
            uint64_t index,
            Volume * parent_fs_governor,
            BlockAllocator * block_manager,
            Journal * journal,
            BlockAttributeTable * block_attribute,
            Inode * parent_inode);

        /// Resize inode
        /// @param size New size
        void resize(uint64_t size);

        /// Read inode data
        /// @param data dest
        /// @param size read size
        /// @param offset read offset
        /// @return size read
        uint64_t read(char * data, uint64_t size, uint64_t offset);

        /// write to inode data.
        /// write automatically resizes when offset+size > st_size, but will not shrink.
        /// you have to call resize(0) to shrink the inode
        /// @param data src
        /// @param size write size
        /// @param offset write offset
        /// @return size written
        uint64_t write(const char * data, uint64_t size, uint64_t offset);

        void chdev(dev_t dev);                // change st_dev
        void chrdev(dev_t dev);             // change st_rdev
        void chmod(mode_t mode);               // change st_mode
        void chown(uid_t uid, gid_t gid);       // change st_uid, st_gid
        void set_atime(timespec st_atim);   // change st_atim
        void set_ctime(timespec st_ctim);   // change st_ctim
        void set_mtime(timespec st_mtim);   // change st_mtim

        /// get struct stat
        [[nodiscard]] struct stat get_stat();

        /// Return inode content size
        uint64_t size();

        virtual ~Inode() = default;

        friend class Directory;
    };

    class RegularFile : public Inode {
    public:
        NO_COPY_OBJ(RegularFile)

        /// Create a non-dentry inode
        /// @param index Inode index
        /// @param parent_fs_governor
        /// @param block_manager
        /// @param journal
        /// @param block_attribute
        /// @param parent_inode Parent inode, always Directory
        RegularFile(
            const uint64_t index,
            Volume * parent_fs_governor,
            BlockAllocator * block_manager,
            Journal * journal,
            BlockAttributeTable * block_attribute,
            Inode * parent_inode)
        : Inode(index, parent_fs_governor, block_manager, journal, block_attribute, parent_inode)
        {
            if (inode_type() == S_IFDIR) {
                throw error::cannot_initialize_non_dentry_on_dentry_inodes();
            }
        }
    };

    class Directory : public Inode {
        friend class SnapshotMaintenance;
    private:
        /// Mark every block reachable from this directory tree into @p bits.
        /// Snapshot entries are treated as separate owners and are not entered.
        void collect_reachable_unblocked(std::vector<uint8_t> & bits);

        /// create an inode under current dentry
        /// @param name Inode dentry name
        /// @return New inode
        template < class InodeType > InodeType make_inode_unblocked(const std::string & name);

    public:
        NO_COPY_OBJ(Directory)

        /// Create a non-dentry inode
        /// @param index Inode index
        /// @param parent_fs_governor
        /// @param block_manager
        /// @param journal
        /// @param block_attribute
        /// @param parent_inode Parent inode, always Directory
        Directory(
            uint64_t index,
            Volume * parent_fs_governor,
            BlockAllocator * block_manager,
            Journal * journal,
            BlockAttributeTable * block_attribute,
            Inode * parent_inode);

        using dentry_pairs_t = tsl::hopscotch_map<std::string, uint64_t>;

        /// List all dentries under current Directory
        dentry_pairs_t ls();

        /// unlink one inode
        /// @param name Inode name
        void unlink(const std::string & name);

        uint64_t erase_entry(const std::string & name);
        void add_entry(const std::string & name, uint64_t index);

        /// create an inode under current dentry
        /// @param name Inode dentry name
        /// @return New inode
        template < class InodeType >
        InodeType make_inode(const std::string & name)
        {
            std::lock_guard<std::mutex> lock(operation_mutex_);
            return make_inode_unblocked<InodeType>(name);
        }

        /// Create a snapshot
        /// @param name snapshot name
        void snapshot(const std::string & name);

        /// Revert to a snapshot
        /// @param name snapshot name
        void revert(const std::string & name);

    private:
        /// Offline-only maintenance operation; access is granted to SnapshotMaintenance.
        void delete_snapshot(const std::string & name);
    };

    template<class InodeType>
    InodeType Directory::make_inode_unblocked(const std::string &name)
    {
        const auto ptr = dentry_map_.find(name);
        cfs_assert_simple (ptr == dentry_map_.end());
        copy_on_write(); // relink
        const auto new_index = inode_construct_info_.block_manager->allocate();
        // clear inode data
        {
            inode_construct_info_.block_attribute->clear(new_index, {
                                                             .block_status = BlockStatus::Available,
                                                             .block_type = BlockType::IndexNode,
                                                             .block_type_cow = 0,
                                                             .allocation_oom_scan_per_refresh_count = 0,
                                                             .block_checksum = 0
                                                         });
            const auto new_lock = inode_construct_info_.parent_fs_governor->lock(new_index + static_info_->data_table_start);
            std::memset(new_lock.mutable_data(), 0, new_lock.size());
            const auto now = utils::get_timespec();
            struct stat inode_stat{};
            if constexpr (std::is_same_v<InodeType, Directory>)
            {
                inode_stat = {
                    .st_dev = 0,
                    .st_ino = new_index,
                    .st_mode = S_IFDIR | 0755,
                    .st_nlink = 1,
                    .st_uid = getuid(),
                    .st_gid = getgid(),
                    .st_rdev = 0,
                    .st_size = 0,
                    .st_blksize = static_cast<decltype(inode_stat.st_blksize)>(static_info_->block_size),
                    .st_blocks = 0,
                    .st_atim = now,
                    .st_mtim = now,
                    .st_ctim = now,
                };
            }
            else if constexpr (std::is_same_v<InodeType, RegularFile>) {
                inode_stat = {
                    .st_dev = 0,
                    .st_ino = new_index,
                    .st_mode = S_IFREG | 0755,
                    .st_nlink = 1,
                    .st_uid = getuid(),
                    .st_gid = getgid(),
                    .st_rdev = 0,
                    .st_size = 0,
                    .st_blksize = static_cast<decltype(inode_stat.st_blksize)>(static_info_->block_size),
                    .st_blocks = 0,
                    .st_atim = now,
                    .st_mtim = now,
                    .st_ctim = now,
                };
            }
            else if constexpr (std::is_same_v<InodeType, Inode>) {
                inode_stat = {
                    .st_dev = 0,
                    .st_ino = new_index,
                    .st_mode = S_IFREG | 0755,
                    .st_nlink = 1,
                    .st_uid = getuid(),
                    .st_gid = getgid(),
                    .st_rdev = 0,
                    .st_size = 0,
                    .st_blksize = static_cast<decltype(inode_stat.st_blksize)>(static_info_->block_size),
                    .st_blocks = 0,
                    .st_atim = now,
                    .st_mtim = now,
                    .st_ctim = now,
                };
            }
            std::memcpy(new_lock.mutable_data(), &inode_stat, sizeof(inode_stat)); // new inode struct stat
        }

        this->dentry_map_.emplace(name, new_index);
        this->dentry_map_reversed_search_map_.emplace(new_index, name);
        save_dentry_unblocked();

        return InodeType(new_index,
                         inode_construct_info_.parent_fs_governor, inode_construct_info_.block_manager,
                         inode_construct_info_.journal, inode_construct_info_.block_attribute,
                         this);
    }
}

#endif //CFS_INODE_H