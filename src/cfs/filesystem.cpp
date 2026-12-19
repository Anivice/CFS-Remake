#include "filesystem.h"

#include "block_allocator.h"
#include "block_attribute_table.h"
#include "block_bitmap.h"
#include "cfs_format.h"
#include "error.h"
#include "inode.h"
#include "journal.h"
#include "maintenance.h"
#include "path.h"
#include "utils.h"
#include "volume.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <memory>
#include <stdexcept>
#include <ranges>
#include <vector>
#include <fcntl.h>
#include <unistd.h>

make_simple_error_class(no_such_file_or_directory)
using namespace cfs::error;

namespace cfs
{
    std::shared_ptr<Directory> FileSystem::make_root_inode() {
        return std::make_shared<Directory>(
            cfs_basic_filesystem_->header.get_info<RootInodePointerField>(),
            cfs_basic_filesystem_.get(), &block_manager_, &journaling_, &block_attribute_, nullptr);
    }

    FileSystem::deferenced_pairs_t FileSystem::deference_inode_from_path(vpath_t path)
    {
        if (!path.empty())
        {
            const auto target_name = path.back();
            path.pop_back();

            std::vector < std::shared_ptr < Directory > > dentries;
            dentries.push_back(make_root_inode());

            auto deference = [&](const std::string & name)
            {
                Directory & parent = *dentries.back();
                const auto list = parent.ls();
                const auto ptr = list.find(name);
                if (ptr == list.end()) {
                    throw no_such_file_or_directory();
                }

                const uint64_t index = ptr->second;
                std::pair < uint64_t, const void * > ret;
                ret.first = index;
                ret.second = &parent;

                return ret;
            };

            for (const auto & entry : path)
            {
                const auto [index, parent] = deference(entry);
                dentries.emplace_back(std::make_shared<Directory>(
                    index, // inode index
                    cfs_basic_filesystem_.get(), &block_manager_, &journaling_, &block_attribute_,
                    (Directory*)parent));
            }

            const auto [index, parent] = deference(target_name);

            // now we made a list of reference table
            // get that last one
            return {
                .child = std::make_shared<Inode>(index,
                    cfs_basic_filesystem_.get(), &block_manager_, &journaling_, &block_attribute_,
                    (Directory*)parent),
                .parents = std::move(dentries)
            };
        }

        /// return root
        return {
            .child = make_root_inode(),
            .parents = { nullptr }
        };
    }

    //           _____                    _____                    _____                    _____
    //          /\    \                  /\    \                  /\    \                  /\    \
    //         /::\    \                /::\____\                /::\    \                /::\    \
    //        /::::\    \              /:::/    /               /::::\    \              /::::\    \
    //       /::::::\    \            /:::/    /               /::::::\    \            /::::::\    \
    //      /:::/\:::\    \          /:::/    /               /:::/\:::\    \          /:::/\:::\    \
    //     /:::/__\:::\    \        /:::/    /               /:::/__\:::\    \        /:::/__\:::\    \
    //    /::::\   \:::\    \      /:::/    /                \:::\   \:::\    \      /::::\   \:::\    \
    //   /::::::\   \:::\    \    /:::/    /      _____    ___\:::\   \:::\    \    /::::::\   \:::\    \
    //  /:::/\:::\   \:::\    \  /:::/____/      /\    \  /\   \:::\   \:::\    \  /:::/\:::\   \:::\    \
    // /:::/  \:::\   \:::\____\|:::|    /      /::\____\/::\   \:::\   \:::\____\/:::/__\:::\   \:::\____\
    // \::/    \:::\   \::/    /|:::|____\     /:::/    /\:::\   \:::\   \::/    /\:::\   \:::\   \::/    /
    //  \/____/ \:::\   \/____/  \:::\    \   /:::/    /  \:::\   \:::\   \/____/  \:::\   \:::\   \/____/
    //           \:::\    \       \:::\    \ /:::/    /    \:::\   \:::\    \       \:::\   \:::\    \
    //            \:::\____\       \:::\    /:::/    /      \:::\   \:::\____\       \:::\   \:::\____\
    //             \::/    /        \:::\__/:::/    /        \:::\  /:::/    /        \:::\   \::/    /
    //              \/____/          \::::::::/    /          \:::\/:::/    /          \:::\   \/____/
    //                                \::::::/    /            \::::::/    /            \:::\    \
    //                                 \::::/    /              \::::/    /              \:::\____\
    //                                  \::/____/                \::/    /                \::/    /
    //                                   ~~                       \/____/                  \/____/
    //

#define GENERAL_TRY() try {
#define GENERAL_CATCH(XX)                       \
    } catch (const std::invalid_argument &) {   \
        return -EINVAL;                         \
    } catch (no_such_file_or_directory &) {     \
        return -ENOENT;                         \
    } catch (no_more_free_spaces &) {           \
        return -ENOSPC;                         \
    } catch (journal_capacity_exceeded &) {     \
        return -ENOSPC;                         \
    } XX catch (std::exception &e) {            \
        elog(e.what(), "\n");                   \
        return -EIO;                            \
    }

    void FileSystem::commit_operation(Volume::Transaction &transaction)
    {
        journaling_.commit();
        transaction.accept_commit();
    }

    int FileSystem::reclaim_before_operation(const bool force) noexcept
    {
        try {
            const uint64_t total = cfs_basic_filesystem_->static_info_.data_table_end
                - cfs_basic_filesystem_->static_info_.data_table_start;
            uint64_t free = 0;
            for (uint64_t i = 0; i < total; ++i) {
                if (!block_manager_.is_allocated(i)) ++free;
            }
            const uint64_t reserve = std::max<uint64_t>(64, total / 4);
            if (!force && free > reserve) return 0;
            // Flush checksum seals and any other completed read-side work so
            // this reclamation batch starts with a known-empty dirty set.
            journaling_.commit();
            if (journaling_.maximum_dirty_blocks() < 4) return 0;
            static_cast<void>(SnapshotMaintenance(*this).reclaim_unreferenced());
            return 0;
        } catch (no_more_free_spaces &) {
            return -ENOSPC;
        } catch (journal_capacity_exceeded &) {
            return -ENOSPC;
        } catch (std::exception & e) {
            elog(e.what(), "\n");
            return -EIO;
        } catch (...) {
            return -EIO;
        }
    }

    FileSystem::SpaceInfo FileSystem::space_info() noexcept
    {
        try {
            const uint64_t total = cfs_basic_filesystem_->static_info_.data_table_end
                - cfs_basic_filesystem_->static_info_.data_table_start;
            uint64_t allocated = 0;
            for (uint64_t i = 0; i < total; ++i) {
                if (block_manager_.is_allocated(i)) ++allocated;
            }
            if (cfs_basic_filesystem_->is_unavailable()) return {};
            const auto report = SnapshotMaintenance(*this).check();
            const bool verified = report.snapshot_bitmap_mismatches == 0
                && report.missing_allocations == 0;
            return {
                .total_blocks = total,
                .allocated_blocks = allocated,
                .free_blocks = total - allocated,
                .reclaimable_blocks = verified ? report.unreferenced_blocks : 0,
                .ownership_verified = verified,
            };
        } catch (...) {
            return {};
        }
    }

    int FileSystem::do_getattr(const std::string & path, struct stat *stbuf) noexcept
    {
        const auto root_serialization_guard = cfs_basic_filesystem_->root_guard();
        (void)root_serialization_guard;
        if (cfs_basic_filesystem_->is_unavailable()) return -EIO;
        GENERAL_TRY() {
            const auto vpath = path::split(path);
            const auto [child, parent]
                = deference_inode_from_path(vpath);
            *stbuf = child->get_stat();
            return 0;
        }
        GENERAL_CATCH()
    }

    int FileSystem::do_readdir(const std::string &path, std::vector<std::string> &entries) noexcept
    {
        const auto root_serialization_guard = cfs_basic_filesystem_->root_guard();
        (void)root_serialization_guard;
        if (cfs_basic_filesystem_->is_unavailable()) return -EIO;
        GENERAL_TRY() {
            const auto vpath = path::split(path);
            auto [child, parents]
                = deference_inode_from_path(vpath);
            const auto child_stat = child->get_stat();
            child.reset(); // release child, its parents are under capture (so is root) so it cannot be tempered
            if ((child_stat.st_mode & S_IFMT) == S_IFDIR) {
                auto dentry = make_child_inode<Directory>(child_stat.st_ino, parents.back().get());
                const auto list = dentry.ls() | std::views::keys;
                entries.reserve(list.size());
                std::ranges::for_each(list, [&](const std::string & p){ entries.push_back(p); });
                return 0;
            }

            return -ENOTDIR;
        }
        GENERAL_CATCH()
    }

    int FileSystem::do_mkdir(const std::string & path, const mode_t mode) noexcept
    {
        const auto root_serialization_guard = cfs_basic_filesystem_->root_guard();
        (void)root_serialization_guard;
        if (cfs_basic_filesystem_->is_unavailable()) return -EIO;
        if (const int reclaim_status = reclaim_before_operation(); reclaim_status != 0) return reclaim_status;
        auto transaction = cfs_basic_filesystem_->begin_transaction();
        GENERAL_TRY() {
            auto vpath = path::split(path);
            if (vpath.empty()) {
                return -EINVAL; // an empty path has no target name
            }

            const auto target = vpath.back();
            vpath.pop_back();

            auto [child, parents]
                = deference_inode_from_path(vpath);

            if (check_entry(parents, child)) { // not normal block
                return -EROFS; // Read-only filesystem (POSIX.1-2001).
            }

            const auto child_stat = child->get_stat();
            child.reset();
            if ((child_stat.st_mode & S_IFMT) == S_IFDIR) {
                auto dentry = make_child_inode<Directory>(child_stat.st_ino, parents.back().get());
                dentry.set_mtime(utils::get_timespec());
                dentry.set_atime(utils::get_timespec());
                dentry.set_ctime(utils::get_timespec());

                // see if target exists
                if (const auto list = dentry.ls(); list.find(target) != list.end()) {
                    return -EEXIST;
                }

                auto new_dentry = dentry.make_inode<Directory>(target);
                new_dentry.chmod(mode | S_IFDIR);
                new_dentry.set_mtime(utils::get_timespec());
                new_dentry.set_atime(utils::get_timespec());
                new_dentry.set_ctime(utils::get_timespec());
                commit_operation(transaction);
                return 0;
            }

            return -ENOTDIR;
        }
        GENERAL_CATCH()
    }

    int FileSystem::do_chown(const std::string &path, const uid_t uid, const gid_t gid) noexcept
    {
        const auto root_serialization_guard = cfs_basic_filesystem_->root_guard();
        (void)root_serialization_guard;
        if (cfs_basic_filesystem_->is_unavailable()) return -EIO;
        if (const int reclaim_status = reclaim_before_operation(); reclaim_status != 0) return reclaim_status;
        auto transaction = cfs_basic_filesystem_->begin_transaction();
        GENERAL_TRY() {
            const auto vpath = path::split(path);
            const auto [child, parent]
                = deference_inode_from_path(vpath);

            if (check_entry(parent, child)) { // not normal block
                return -EROFS; // Read-only filesystem (POSIX.1-2001).
            }

            child->chown(uid, gid);
            child->set_ctime(utils::get_timespec());
            commit_operation(transaction);
            return 0;
        }
        GENERAL_CATCH()
    }

    int FileSystem::do_chmod(const std::string &path, mode_t mode) noexcept
    {
        const auto root_serialization_guard = cfs_basic_filesystem_->root_guard();
        (void)root_serialization_guard;
        if (cfs_basic_filesystem_->is_unavailable()) return -EIO;
        if (const int reclaim_status = reclaim_before_operation(); reclaim_status != 0) return reclaim_status;
        auto transaction = cfs_basic_filesystem_->begin_transaction();
        GENERAL_TRY() {
            const auto vpath = path::split(path);
            const auto [child, parent]
                = deference_inode_from_path(vpath);

            if (check_entry(parent, child)) { // not normal block
                return -EROFS; // Read-only filesystem (POSIX.1-2001).
            }

            child->chmod(mode);
            child->set_ctime(utils::get_timespec());
            commit_operation(transaction);
            return 0;
        }
        GENERAL_CATCH()
    }

    int FileSystem::do_create(const std::string &path, const mode_t mode) noexcept
    {
        const auto root_serialization_guard = cfs_basic_filesystem_->root_guard();
        (void)root_serialization_guard;
        if (cfs_basic_filesystem_->is_unavailable()) return -EIO;
        if (const int reclaim_status = reclaim_before_operation(); reclaim_status != 0) return reclaim_status;
        auto transaction = cfs_basic_filesystem_->begin_transaction();
        GENERAL_TRY() {
            auto vpath = path::split(path);
            if (vpath.empty()) {
                return -EINVAL;
            }

            const auto target = vpath.back();
            vpath.pop_back();

            auto [child, parents]
                = deference_inode_from_path(vpath);

            if (check_entry(parents, child)) { // not normal block
                return -EROFS; // Read-only filesystem (POSIX.1-2001).
            }

            const auto child_stat = child->get_stat();
            child.reset();
            if ((child_stat.st_mode & S_IFMT) == S_IFDIR) {
                auto dentry = make_child_inode<Directory>(child_stat.st_ino, parents.back().get());
                if (const auto list = dentry.ls(); list.find(target) != list.end()) {
                    return -EEXIST;
                }
                auto inode = dentry.make_inode<Inode>(target);
                dentry.set_mtime(utils::get_timespec());
                dentry.set_atime(utils::get_timespec());
                dentry.set_ctime(utils::get_timespec());

                inode.chmod(mode | S_IFREG);
                inode.set_mtime(utils::get_timespec());
                inode.set_atime(utils::get_timespec());
                inode.set_ctime(utils::get_timespec());
                commit_operation(transaction);
                return 0;
            }

            return -ENOTDIR;
        }
        GENERAL_CATCH()
    }

    int FileSystem::do_flush() noexcept
    {
        const auto root_serialization_guard = cfs_basic_filesystem_->root_guard();
        (void)root_serialization_guard;
        if (cfs_basic_filesystem_->is_unavailable()) return -EIO;
        GENERAL_TRY() {
            if (const int reclaim_status = reclaim_before_operation(true); reclaim_status != 0) return reclaim_status;
            auto root = make_root_inode();
            cfs_basic_filesystem_->sync();
            return 0;
        }
        GENERAL_CATCH()
    }

    int FileSystem::do_access(const std::string &path, int mode) noexcept
    {
        const auto root_serialization_guard = cfs_basic_filesystem_->root_guard();
        (void)root_serialization_guard;
        if (cfs_basic_filesystem_->is_unavailable()) return -EIO;
        GENERAL_TRY() {
            const auto vpath = path::split(path);
            const auto [child, parent]
                = deference_inode_from_path(vpath);
            if (mode == F_OK)
            {
                return 0;
            }

            // permission check against the caller's effective uid/gid:
            const auto st = child->get_stat();
            mode_t want = 0;
            if (mode & R_OK) want |= 4;
            if (mode & W_OK) want |= 2;
            if (mode & X_OK) want |= 1;
            const uid_t uid = geteuid();
            const gid_t gid = getegid();
            mode_t granted;
            if (uid == 0) {
                if ((want & 1) != 0 && (st.st_mode & 0111) == 0) return -EACCES;
                granted = want;
            } else if (uid == st.st_uid) {
                granted = (st.st_mode >> 6) & 7;
            } else if (gid == st.st_gid) {
                granted = (st.st_mode >> 3) & 7;
            } else {
                granted = st.st_mode & 7;
            }
            if (check_entry(parent, child)) { // read-only entry: strip write permission
                granted &= ~mode_t(2);
            }
            return (want & ~granted) != 0 ? -EACCES : 0;
        }
        GENERAL_CATCH()
    }

    int FileSystem::do_open(const std::string &path) noexcept
    {
        const auto root_serialization_guard = cfs_basic_filesystem_->root_guard();
        (void)root_serialization_guard;
        if (cfs_basic_filesystem_->is_unavailable()) return -EIO;
        GENERAL_TRY() {
            const auto vpath = path::split(path);
            const auto [child, parent]
                = deference_inode_from_path(vpath);
            return 0;
        }
        GENERAL_CATCH()
    }

    int FileSystem::do_read(const std::string &path, char *buffer, const size_t size, const off_t offset) noexcept
    {
        const auto root_serialization_guard = cfs_basic_filesystem_->root_guard();
        (void)root_serialization_guard;
        if (cfs_basic_filesystem_->is_unavailable()) return -EIO;
        if (offset < 0) return -EINVAL;
        GENERAL_TRY() {
            const auto vpath = path::split(path);
            const auto [child, parent]
                = deference_inode_from_path(vpath);
            return static_cast<int>(child->read(buffer, size, offset));
        }
        GENERAL_CATCH()
    }

    int FileSystem::do_write(const std::string &path, const char * buffer, const size_t size, const off_t offset) noexcept
    {
        const auto root_serialization_guard = cfs_basic_filesystem_->root_guard();
        (void)root_serialization_guard;
        if (cfs_basic_filesystem_->is_unavailable()) return -EIO;
        if (const int reclaim_status = reclaim_before_operation(); reclaim_status != 0) return reclaim_status;
        auto transaction = cfs_basic_filesystem_->begin_transaction();
        if (offset < 0) return -EINVAL;
        if (size > static_cast<uint64_t>(std::numeric_limits<off_t>::max() - offset)) return -EFBIG;
        GENERAL_TRY() {
            const auto vpath = path::split(path);
            const auto [child, parent]
                = deference_inode_from_path(vpath);
            if (check_entry(parent, child)) { // not normal block
                return -EROFS; // Read-only filesystem (POSIX.1-2001).
            }
            if (const auto timestamp = child->get_stat().st_mtim.tv_sec;
                (utils::get_timespec().tv_sec - timestamp) > 30)
            {
                child->set_mtime(utils::get_timespec());
                child->set_atime(utils::get_timespec());
                child->set_ctime(utils::get_timespec());
            }
            const int result = static_cast<int>(child->write(buffer, size, offset));
            commit_operation(transaction);
            return result;
        }
        GENERAL_CATCH()
    }

    int FileSystem::do_utimens(const std::string &path, const timespec tv[2]) noexcept
    {
        const auto root_serialization_guard = cfs_basic_filesystem_->root_guard();
        (void)root_serialization_guard;
        if (cfs_basic_filesystem_->is_unavailable()) return -EIO;
        if (const int reclaim_status = reclaim_before_operation(); reclaim_status != 0) return reclaim_status;
        auto transaction = cfs_basic_filesystem_->begin_transaction();
        GENERAL_TRY() {
            const auto vpath = path::split(path);
            const auto [child, parent]
                = deference_inode_from_path(vpath);
            if (check_entry(parent, child)) { // not normal block
                return -EROFS; // Read-only filesystem (POSIX.1-2001).
            }
            child->set_atime(tv[0]);
            child->set_ctime(utils::get_timespec());
            child->set_mtime(tv[1]);
            commit_operation(transaction);
            return 0;
        }
        GENERAL_CATCH()
    }

    int FileSystem::do_unlink(const std::string &path) noexcept
    {
        const auto root_serialization_guard = cfs_basic_filesystem_->root_guard();
        (void)root_serialization_guard;
        if (cfs_basic_filesystem_->is_unavailable()) return -EIO;
        if (const int reclaim_status = reclaim_before_operation(); reclaim_status != 0) return reclaim_status;
        auto transaction = cfs_basic_filesystem_->begin_transaction();
        GENERAL_TRY() {
            auto vpath = path::split(path);
            if (vpath.empty()) {
                return -EINVAL;
            }

            const auto target = vpath.back();
            vpath.pop_back();

            auto [child, parents]
                = deference_inode_from_path(vpath);
            if (check_entry(parents, child)) { // not normal block
                return -EROFS; // Read-only filesystem (POSIX.1-2001).
            }
            const auto child_stat = child->get_stat();
            child.reset();
            if ((child_stat.st_mode & S_IFMT) == S_IFDIR)
            {
                auto dentry = make_child_inode<Directory>(child_stat.st_ino, parents.back().get());
                const auto entries = dentry.ls();
                const auto it = entries.find(target);
                if (it == entries.end()) return -ENOENT;
                if (is_snapshot_root(it->second)) return -EROFS;
                if (S_ISDIR(make_child_inode<Inode>(it->second, &dentry).get_stat().st_mode)) return -EISDIR;
                dentry.unlink(target);
                dentry.set_mtime(utils::get_timespec());
                dentry.set_atime(utils::get_timespec());
                dentry.set_ctime(utils::get_timespec());
                commit_operation(transaction);
                return 0;
            }

            return -ENOTDIR;
        }
        GENERAL_CATCH()
    }

    int FileSystem::do_rmdir(const std::string &path) noexcept
    {
        const auto root_serialization_guard = cfs_basic_filesystem_->root_guard();
        (void)root_serialization_guard;
        if (cfs_basic_filesystem_->is_unavailable()) return -EIO;
        if (const int reclaim_status = reclaim_before_operation(); reclaim_status != 0) return reclaim_status;
        auto transaction = cfs_basic_filesystem_->begin_transaction();
        GENERAL_TRY() {
            auto vpath = path::split(path);
            if (vpath.empty()) {
                return -EINVAL;
            }

            const auto target = vpath.back();
            vpath.pop_back();

            auto [child, parents]
                = deference_inode_from_path(vpath);
            if (check_entry(parents, child)) { // not normal block
                return -EROFS; // Read-only filesystem (POSIX.1-2001).
            }
            const auto child_stat = child->get_stat();
            child.reset();
            if ((child_stat.st_mode & S_IFMT) == S_IFDIR)
            {
                auto dentry = make_child_inode<Directory>(child_stat.st_ino, parents.back().get());
                const auto list = dentry.ls();
                const auto ptr = list.find(target);
                if (ptr == list.end()) {
                    return -ENOENT;
                }

                if (is_snapshot_root(ptr->second)) return -EROFS;

                // check if dir is empty
                {
                    const auto index = ptr->second;
                    if (!S_ISDIR(make_child_inode<Inode>(index, &dentry).get_stat().st_mode)) return -ENOTDIR;
                    auto tg_inode = make_child_inode<Directory>(index, &dentry);

                    if (!tg_inode.ls().empty()) {
                        return -ENOTEMPTY;
                    }
                }

                // remove when empty
                dentry.unlink(target);
                dentry.set_mtime(utils::get_timespec());
                dentry.set_atime(utils::get_timespec());
                dentry.set_ctime(utils::get_timespec());
                commit_operation(transaction);
                return 0;
            }

            return -ENOTDIR;
        }
        GENERAL_CATCH()
    }

    int FileSystem::do_truncate(const std::string &path, const off_t size) noexcept
    {
        const auto root_serialization_guard = cfs_basic_filesystem_->root_guard();
        (void)root_serialization_guard;
        if (cfs_basic_filesystem_->is_unavailable()) return -EIO;
        if (const int reclaim_status = reclaim_before_operation(); reclaim_status != 0) return reclaim_status;
        auto transaction = cfs_basic_filesystem_->begin_transaction();
        if (size < 0) return -EINVAL;
        GENERAL_TRY() {
            const auto vpath = path::split(path);
            const auto [child, parent]
                = deference_inode_from_path(vpath);
            if (check_entry(parent, child)) { // not normal block
                return -EROFS; // Read-only filesystem (POSIX.1-2001).
            }
            child->set_mtime(utils::get_timespec());
            child->set_atime(utils::get_timespec());
            child->set_ctime(utils::get_timespec());
            child->resize(size);
            commit_operation(transaction);
            return 0;
        }
        GENERAL_CATCH()
    }

    int FileSystem::do_symlink(const std::string & path, const std::string & target) noexcept
    {
        const auto root_serialization_guard = cfs_basic_filesystem_->root_guard();
        (void)root_serialization_guard;
        if (cfs_basic_filesystem_->is_unavailable()) return -EIO;
        if (const int reclaim_status = reclaim_before_operation(); reclaim_status != 0) return reclaim_status;
        auto transaction = cfs_basic_filesystem_->begin_transaction();
        GENERAL_TRY() {
            auto target_vpath = path::split(target);
            if (target_vpath.empty()) {
                return -EINVAL;
            }

            const auto target_ = target_vpath.back();
            target_vpath.pop_back();

            auto [target_parent, target_parent_parents]
                = deference_inode_from_path(target_vpath);

            if (check_entry(target_parent_parents, target_parent)) { // not normal block
                return -EROFS; // Read-only filesystem (POSIX.1-2001).
            }

            const auto target_parent_stat = target_parent->get_stat();;
            target_parent.reset();

            if ((target_parent_stat.st_mode & S_IFMT) == S_IFDIR)
            {
                auto dentry = make_child_inode<Directory>(target_parent_stat.st_ino, target_parent_parents.back().get()); // parent
                if (const auto list = dentry.ls(); list.find(target_) != list.end()) {
                    return -EEXIST;
                }
                dentry.set_mtime(utils::get_timespec());
                dentry.set_atime(utils::get_timespec());
                dentry.set_ctime(utils::get_timespec());

                auto inode = dentry.make_inode<Inode>(target_);
                inode.chmod(S_IFLNK | 0755);
                inode.write(path.c_str(), path.size(), 0);
                inode.set_mtime(utils::get_timespec());
                inode.set_atime(utils::get_timespec());
                inode.set_ctime(utils::get_timespec());
                commit_operation(transaction);
                return 0;
            }

            return -ENOTDIR;
        }
        GENERAL_CATCH()
    }

    int FileSystem::do_snapshot(const std::string & name) noexcept
    {
        const auto root_serialization_guard = cfs_basic_filesystem_->root_guard();
        (void)root_serialization_guard;
        if (cfs_basic_filesystem_->is_unavailable()) return -EIO;
        if (const int reclaim_status = reclaim_before_operation(); reclaim_status != 0) return reclaim_status;
        auto transaction = cfs_basic_filesystem_->begin_transaction();
        GENERAL_TRY() {
            if (name.empty() || name == "." || name == ".." ||
                name.find('/') != std::string::npos || name.find('\0') != std::string::npos) {
                return -EINVAL;
            }
            auto root = make_root_inode();
            if (root->ls().contains(name)) return -EEXIST;
            root->snapshot(name);
            commit_operation(transaction);
            return 0;
        }
        GENERAL_CATCH()
    }

    int FileSystem::do_rollback(const std::string & name) noexcept
    {
        const auto root_serialization_guard = cfs_basic_filesystem_->root_guard();
        (void)root_serialization_guard;
        if (cfs_basic_filesystem_->is_unavailable()) return -EIO;
        if (const int reclaim_status = reclaim_before_operation(); reclaim_status != 0) return reclaim_status;
        auto transaction = cfs_basic_filesystem_->begin_transaction();
        GENERAL_TRY() {
            auto root = make_root_inode();
            const auto entries = root->ls();
            const auto it = entries.find(name);
            if (it == entries.end()) return -ENOENT;
            if (!is_snapshot_root(it->second)) return -EINVAL;
            root->revert(name);
            commit_operation(transaction);
            return 0;
        }
        GENERAL_CATCH()
    }

    int FileSystem::do_rename(const std::string &path, const std::string &new_path, int flags) noexcept
    {
        const auto root_serialization_guard = cfs_basic_filesystem_->root_guard();
        (void)root_serialization_guard;
        if (cfs_basic_filesystem_->is_unavailable()) return -EIO;
        if (const int reclaim_status = reclaim_before_operation(); reclaim_status != 0) return reclaim_status;
        auto transaction = cfs_basic_filesystem_->begin_transaction();
        GENERAL_TRY() {
            auto source_vpath = path::split(path);
            auto target_vpath = path::split(new_path);

            if (target_vpath.empty() || source_vpath.empty()) return -EINVAL;
            if (flags != 0 && flags != 1) return -EINVAL;
            const bool same_path = source_vpath == target_vpath;
            const bool into_descendant = std::ranges::starts_with(target_vpath, source_vpath);

            const auto source = source_vpath.back();
            source_vpath.pop_back();
            const auto target = target_vpath.back();
            target_vpath.pop_back();

            bool source_is_dir;
            // Validate before mutating anything: a failed rename must leave both paths intact.
            {
                auto [source_parent, source_parent_parents] = deference_inode_from_path(source_vpath);
                if (check_entry(source_parent_parents, source_parent)) return -EROFS;
                const auto source_parent_stat = source_parent->get_stat();
                source_parent.reset();
                auto source_parent_inode = make_child_inode<Directory>(source_parent_stat.st_ino, source_parent_parents.back().get());
                const auto entries = source_parent_inode.ls();
                const auto it = entries.find(source);
                if (it == entries.end()) return -ENOENT;
                if (is_snapshot_root(it->second)) return -EROFS;
                if (same_path) return flags == 0 ? -EEXIST : 0;
                source_is_dir = S_ISDIR(make_child_inode<Inode>(it->second, &source_parent_inode).get_stat().st_mode);
                if (into_descendant) return source_is_dir ? -EINVAL : -ENOTDIR;
            }
            {
                auto [target_parent, target_parent_parents] = deference_inode_from_path(target_vpath);
                if (check_entry(target_parent_parents, target_parent)) return -EROFS;
                const auto target_parent_stat = target_parent->get_stat();
                target_parent.reset();
                auto target_parent_inode = make_child_inode<Directory>(target_parent_stat.st_ino, target_parent_parents.back().get());
                const auto target_entries = target_parent_inode.ls();
                if (const auto it = target_entries.find(target); it != target_entries.end()) {
                    if (flags == 0) return -EEXIST;
                    if (is_snapshot_root(it->second)) return -EROFS;
                    const auto mode = make_child_inode<Inode>(it->second, &target_parent_inode).get_stat().st_mode;
                    if (source_is_dir != S_ISDIR(mode)) return source_is_dir ? -ENOTDIR : -EISDIR;
                    if (source_is_dir && !make_child_inode<Directory>(it->second, &target_parent_inode).ls().empty()) {
                        return -ENOTEMPTY;
                    }
                }
            }

            uint64_t source_index = 0;
            {
                auto [source_parent, source_parent_parents] = deference_inode_from_path(source_vpath);
                if (check_entry(source_parent_parents, source_parent)) return -EROFS;
                const auto source_parent_stat = source_parent->get_stat();
                source_parent.reset();
                auto source_parent_inode = make_child_inode<Directory>(source_parent_stat.st_ino, source_parent_parents.back().get());
                source_index = source_parent_inode.erase_entry(source);
                source_parent_inode.set_mtime(utils::get_timespec());
                source_parent_inode.set_atime(utils::get_timespec());
                source_parent_inode.set_ctime(utils::get_timespec());
            }

            {
                auto [target_parent, target_parent_parents] = deference_inode_from_path(target_vpath);
                if (check_entry(target_parent_parents, target_parent)) return -EROFS;
                const auto target_parent_stat = target_parent->get_stat();
                target_parent.reset();
                auto target_parent_inode = make_child_inode<Directory>(target_parent_stat.st_ino, target_parent_parents.back().get());
                const auto target_entries = target_parent_inode.ls();
                if (flags == 0) {
                    // RENAME_NOREPLACE: never overwrite an existing target.
                    if (target_entries.find(target) != target_entries.end()) return -EEXIST;
                } else if (flags == 1) {
                    // Default replace semantics; this is not an atomic exchange despite the old comment.
                    if (target_entries.find(target) != target_entries.end()) {
                        target_parent_inode.unlink(target);
                    }
                }

                target_parent_inode.add_entry(target, source_index);
                target_parent_inode.set_mtime(utils::get_timespec());
                target_parent_inode.set_atime(utils::get_timespec());
                target_parent_inode.set_ctime(utils::get_timespec());
            }

            commit_operation(transaction);
            return 0;
        }
        GENERAL_CATCH()
    }

    int FileSystem::do_fallocate(const std::string & path, const int mode, const off_t offset, const off_t length) noexcept
    {
        const auto root_serialization_guard = cfs_basic_filesystem_->root_guard();
        (void)root_serialization_guard;
        if (cfs_basic_filesystem_->is_unavailable()) return -EIO;
        if (const int reclaim_status = reclaim_before_operation(); reclaim_status != 0) return reclaim_status;
        auto transaction = cfs_basic_filesystem_->begin_transaction();
        (void)mode; // FUSE passes FALLOC_FL_* here; CFS implements plain allocation only.
        if (offset < 0 || length < 0) return -EINVAL;
        if (length > std::numeric_limits<off_t>::max() - offset) return -EFBIG;
        GENERAL_TRY() {
            auto vpath = path::split(path);
            if (vpath.empty()) {
                return -EINVAL;
            }

            const auto target = vpath.back();
            vpath.pop_back();

            auto [child, parents]
                = deference_inode_from_path(vpath);
            if (check_entry(parents, child)) { // not normal block
                return -EROFS; // Read-only filesystem (POSIX.1-2001).
            }
            const auto child_stat = child->get_stat();
            child.reset();
            if ((child_stat.st_mode & S_IFMT) == S_IFDIR)
            {
                auto dentry = make_child_inode<Directory>(child_stat.st_ino, parents.back().get());
                const auto list = dentry.ls();
                const auto ptr = list.find(target);
                if (ptr == list.end()) {
                    return -ENOENT; // fallocate must never create a missing file
                }
                if (is_snapshot_root(ptr->second)) return -EROFS;
                auto inode = make_child_inode<Inode>(ptr->second, &dentry);
                const auto target_mode = inode.get_stat().st_mode;
                if ((target_mode & S_IFMT) == S_IFDIR) return -EISDIR;
                if ((target_mode & S_IFMT) != S_IFREG) return -EINVAL;
                inode.resize(offset + length);

                inode.set_mtime(utils::get_timespec());
                inode.set_atime(utils::get_timespec());
                inode.set_ctime(utils::get_timespec());
                commit_operation(transaction);
                return 0;
            }

            return -ENOTDIR;
        }
        GENERAL_CATCH()
    }

    int FileSystem::do_readlink(const std::string &path, char * buffer, const size_t size) noexcept
    {
        const auto root_serialization_guard = cfs_basic_filesystem_->root_guard();
        (void)root_serialization_guard;
        if (cfs_basic_filesystem_->is_unavailable()) return -EIO;
        GENERAL_TRY() {
            const auto vpath = path::split(path);
            const auto [child, parents]
                = deference_inode_from_path(vpath);
            if ((child->get_stat().st_mode & S_IFMT) == S_IFLNK) {
                if (size == 0) return 0;
                const auto len = child->read(buffer, size, 0);
                buffer[std::min<uint64_t>(len, size - 1)] = '\0';
                return 0;
            }

            return -EIO;
        }
        GENERAL_CATCH()
    }

    int FileSystem::do_mknod(const std::string &path, const mode_t mode, const dev_t device) noexcept
    {
        const auto root_serialization_guard = cfs_basic_filesystem_->root_guard();
        (void)root_serialization_guard;
        if (cfs_basic_filesystem_->is_unavailable()) return -EIO;
        if (const int reclaim_status = reclaim_before_operation(); reclaim_status != 0) return reclaim_status;
        auto transaction = cfs_basic_filesystem_->begin_transaction();
        GENERAL_TRY() {
            auto vpath = path::split(path);
            if (vpath.empty()) {
                return -EINVAL;
            }

            const auto target = vpath.back();
            vpath.pop_back();

            auto [child, parents]
                = deference_inode_from_path(vpath);
            if (check_entry(parents, child)) { // not normal block
                return -EROFS; // Read-only filesystem (POSIX.1-2001).
            }
            const auto child_stat = child->get_stat();
            child.reset(); // release child, its parents are under capture (so is root) so it cannot be tempered
            if ((child_stat.st_mode & S_IFMT) == S_IFDIR)
            {
                auto dentry = make_child_inode<Directory>(child_stat.st_ino, parents.back().get());
                if (const auto list = dentry.ls(); list.find(target) != list.end()) {
                    return -EEXIST;
                }
                dentry.set_mtime(utils::get_timespec());
                dentry.set_atime(utils::get_timespec());
                dentry.set_ctime(utils::get_timespec());

                auto inode = dentry.make_inode<Inode>(target);
                inode.chmod(mode);
                inode.chrdev(device);
                inode.set_mtime(utils::get_timespec());
                inode.set_atime(utils::get_timespec());
                inode.set_ctime(utils::get_timespec());
                commit_operation(transaction);
                return 0;
            }

            return -ENOTDIR;
        }
        GENERAL_CATCH()
    }

    struct statvfs FileSystem::do_fstat() noexcept
    {
        const auto root_serialization_guard = cfs_basic_filesystem_->root_guard();
        (void)root_serialization_guard;
        try {
            // statfs has no errno return channel here; return zeroed statistics
            // on a poisoned volume (FUSE's statfs wrapper returns -EIO).
            if (cfs_basic_filesystem_->is_unavailable()) return {};
            // Opening the active root validates its inode checksum. statfs has
            // no errno channel here; a detected mismatch poisons the volume
            // and is reported as zeroed statistics (FUSE statfs returns EIO).
            auto root = make_root_inode();
            (void)root;
            const uint64_t count = cfs_basic_filesystem_->static_info_.data_table_end
                - cfs_basic_filesystem_->static_info_.data_table_start;
            uint64_t used = 0;
            for (uint64_t i = 0; i < count; ++i) {
                // CowRedundancy is only an allocation-era hint. Until an
                // ownership pass actually clears its bitmap bit it is not
                // free and must not inflate available space.
                if (block_manager_.is_allocated(i)) ++used;
            }
            struct statvfs status{};
            status.f_bsize = cfs_basic_filesystem_->static_info_.block_size;
            status.f_frsize = cfs_basic_filesystem_->static_info_.block_size;
            status.f_blocks = count;
            status.f_bfree = count - used;
            status.f_bavail = count - used;
            status.f_files = 0;
            status.f_ffree = 0;
            status.f_favail = 0;
            status.f_fsid = 0;
            status.f_flag = 0;
            status.f_namemax = 255;
            status.f_type = 0x65735546; // FUSE
            dlog("Used blocks=", used, ", all blocks=", status.f_blocks, "\n");
            return status;
        } catch (...) {
            return {};
        }
    }
} // namespace cfs
