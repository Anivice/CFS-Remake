#include "inode.h"
#include "lz4frame.h"

namespace
{
    inline void mark_reachable_bit(std::vector<uint8_t> & bits, const uint64_t block)
    {
        bits[block >> 3] |= static_cast<uint8_t>(1u << (block & 7u));
    }

    inline bool reachable_bit(const std::vector<uint8_t> & bits, const uint64_t block)
    {
        return (bits[block >> 3] >> (block & 7u)) & 1u;
    }
}

void cfs::Inode::save_dentry_unblocked()
{
    if (dentry_map_.empty()) {
        referenced_inode_->resize(dentry_start_);
        return;
    }
    std::vector<uint8_t> buffer_;
    buffer_.clear();
    buffer_.reserve(dentry_map_.size() * 32);

    auto save_bytes = [&](const auto data_type) {
        for (int i = 0; i < sizeof(data_type); i++) { // dentry start signature
            buffer_.push_back(((char*)&data_type)[i]);
        }
    };

    for (const auto & [string, inode] : dentry_map_)
    {
        for (const auto c : string) { buffer_.push_back(c); }
        buffer_.push_back(0); // null terminated string TODO: DO NOT ALLOW ANY CREATION OF NULL TERMINATED DENTRY NAME
        save_bytes(inode);
    }

    const auto compressed = utils::arithmetic::compress(buffer_);
    if (dentry_start_ != 0) {
        referenced_inode_->resize(dentry_start_ + compressed.size() + sizeof(cfs_magic_number));
        referenced_inode_->write(reinterpret_cast<const char *>(&cfs_magic_number), sizeof(cfs_magic_number), dentry_start_);
        referenced_inode_->write(reinterpret_cast<const char *>(compressed.data()), compressed.size(), dentry_start_ + sizeof(cfs_magic_number));
    } else {
        uint64_t offset = 0;
        referenced_inode_->resize(sizeof(dentry_start_) + compressed.size() + sizeof(cfs_magic_number));
        dentry_start_ = sizeof(dentry_start_); // write dentry_start first

        offset += referenced_inode_->write(reinterpret_cast<const char *>(&dentry_start_), sizeof(dentry_start_), 0);
        offset += referenced_inode_->write(reinterpret_cast<const char *>(&cfs_magic_number), sizeof(cfs_magic_number), offset);
        referenced_inode_->write(reinterpret_cast<const char *>(compressed.data()), compressed.size(), offset);
    }
}

void cfs::Inode::read_dentry_unblocked()
{
    if (size_unblocked() < sizeof(uint64_t)) {
        return;
    }

    referenced_inode_->read(reinterpret_cast<char *>(&dentry_start_), sizeof(dentry_start_), 0);
    dentry_map_.clear();
    dentry_map_reversed_search_map_.clear();
    const auto inode_size = size_unblocked();
    const int64_t buffer_size = static_cast<int64_t>(inode_size) - static_cast<int64_t>(dentry_start_);

    if (buffer_size == 0) {
        return;
    }

    if (inode_size < dentry_start_) {
        elog("dentry_start=", dentry_start_, ", but size is ", inode_size, "\n");
        return;
    }

    std::vector<uint8_t> buffer_(buffer_size, 0);
    const auto rSize = referenced_inode_->read(reinterpret_cast<char *>(buffer_.data()), buffer_.size(), dentry_start_);
    cfs_assert_simple(rSize == buffer_.size());

    if (const char * magic = reinterpret_cast<char *>(buffer_.data());
        !!std::memcmp(magic, &cfs_magic_number, sizeof(cfs_magic_number)))
    {
        elog("Designated signature missing!\n");
        return;
    }

    std::vector dentry_data_(buffer_.begin() + sizeof(cfs_magic_number), buffer_.end());
    // decompress data
    const auto decompressed = utils::arithmetic::decompress(dentry_data_);

    std::string name;
    uint64_t ptr;
    int offset = 0;
    bool name_is_true_ptr_is_false = true;
    std::ranges::for_each(decompressed, [&](const char c)
    {
        if (name_is_true_ptr_is_false)
        {
            if (c == 0) {
                offset = 0;
                name_is_true_ptr_is_false = false;
                return;
            }

            name += c;
        }
        else
        {
            reinterpret_cast<char *>(&ptr)[offset++] = c;
            if (offset == sizeof(uint64_t))
            {
                dentry_map_.emplace(name, ptr);
                dentry_map_reversed_search_map_.emplace(ptr, name);
                name_is_true_ptr_is_false = true;
                offset = 0;
                name.clear();
            }
        }
    });
}

std::vector<uint8_t> cfs::Inode::dump_inode_raw() const
{
    std::vector<uint8_t> my_data;
    my_data.resize(static_info_->block_size); // inode metadata size
    std::memcpy(my_data.data(), referenced_inode_->inode_effective_lock_.data(), my_data.size());
    return my_data;
}

void cfs::Inode::copy_on_write() // CoW entry
{
    // check if we are a snapshot entry
    cfs_assert_simple(inode_construct_info_.block_attribute->get<BlockStatusField>(current_referenced_inode_)
        != BlockStatus::SnapshotEntryPoint);

    const std::vector<uint8_t> my_data = dump_inode_raw();
    if (parent_inode_ != nullptr)
    {
        const auto new_inode_num_ = parent_inode_->copy_on_write_invoked_from_child(current_referenced_inode_, my_data); // upload
        // dlog("copy-on-write, block=", current_referenced_inode_, ", redirect=", new_inode_num_, ", parent=", parent_inode_->current_referenced_inode_, "\n");
        if (new_inode_num_ != current_referenced_inode_) // I got referenced
        {
            const auto old_ = current_referenced_inode_;
            current_referenced_inode_ = new_inode_num_; // get new inode
            referenced_inode_.reset();
            referenced_inode_ = std::make_unique<InodeData>(new_inode_num_,
                                                                      inode_construct_info_.parent_fs_governor,
                                                                      inode_construct_info_.block_manager,
                                                                      inode_construct_info_.journal,
                                                                      inode_construct_info_.block_attribute); // relocate reference
            referenced_inode_->metadata->st_ino = current_referenced_inode_;
            referenced_inode_->mark_inode_dirty();

            if (inode_construct_info_.block_attribute->get<BlockStatusField>(old_) == BlockStatus::Available) {
                inode_construct_info_.block_attribute->move<BlockTypeField, BlockTypeCowField>(old_);
                inode_construct_info_.block_attribute->set<BlockTypeField>(old_, BlockType::CowRedundancy);
            }
        }
    }
    else
    {
        // dlog("/: copy-on-write, block=", current_referenced_inode_);
        root_cow();
        // dlog(", redirect=", current_referenced_inode_, "\n");
    }
}

void cfs::Inode::root_cow()
{
    std::vector<uint8_t> data_;
    // create a new block
    const auto new_inode_num_ = inode_construct_info_.block_manager->allocate();
    // set attributes
    inode_construct_info_.block_attribute->set<BlockTypeField>(new_inode_num_, BlockType::IndexNode);

    /// dump my own data to new inode
    {
        const auto new_lock = inode_construct_info_.parent_fs_governor->
                lock(new_inode_num_ + static_info_->data_table_start);
        std::memcpy(new_lock.mutable_data(), referenced_inode_->inode_effective_lock_.data(), static_info_->block_size);
    }

    const auto old_ = current_referenced_inode_;
    current_referenced_inode_ = new_inode_num_; // get new inode
    referenced_inode_.reset();
    referenced_inode_ = std::make_unique<InodeData>(new_inode_num_,
                                                              inode_construct_info_.parent_fs_governor,
                                                              inode_construct_info_.block_manager,
                                                              inode_construct_info_.journal,
                                                              inode_construct_info_.block_attribute); // relocate

    ////////////////////////////////////////////////////////////////////////////////////////////////////////
    /////////////  _    _______ _____ _____ _____  ______ _____   _____ _   _ ______ _____    //////////////
    ///////////// | |  | | ___ \_   _|_   _|  ___| |  ___/  ___| |_   _| \ | ||  ___|  _  |   //////////////
    ///////////// | |  | | |_/ / | |   | | | |__   | |_  \ `--.    | | |  \| || |_  | | | |   //////////////
    ///////////// | |/\| |    /  | |   | | |  __|  |  _|  `--. \   | | | . ` ||  _| | | | |   //////////////
    ///////////// \  /\  / |\ \ _| |_  | | | |___  | |   /\__/ /  _| |_| |\  || |   \ \_/ /   //////////////
    /////////////  \/  \/\_| \_|\___/  \_/ \____/  \_|   \____/   \___/\_| \_/\_|    \___/    //////////////
    ////////////////////////////////////////////////////////////////////////////////////////////////////////

    // [DENTRY ENTRY POINTER] -> 8 bytes, 64bit pointer
    // [BITMAP]             -> Compressed
    // [INODE]              -> Compressed
    // [STATIC DATA]        -> Uncompressed, placeholder
    // [DENTRY ENTRY]

    const auto bitmap_dump = referenced_inode_->block_manager_->dump_bitmap();
    // const auto attribute_dump = referenced_inode_->block_attribute_->dump();
    std::vector<uint8_t> inode_metadata(referenced_inode_->block_size_);
    std::memcpy(inode_metadata.data(), referenced_inode_->inode_effective_lock_.data(),
                referenced_inode_->inode_effective_lock_.size());

    data_.resize(bitmap_dump.size() /* + attribute_dump.size() */ + inode_metadata.size()); // we keep this buffer
    /// so that less malloc is called
    /// data will be overwritten anyway so

    uint64_t offset = 0;
    auto write_to_buffer = [&](const std::vector<uint8_t> & buffer) {
        std::memcpy(data_.data() + offset, buffer.data(), buffer.size());
        offset += buffer.size();
    };

    write_to_buffer(bitmap_dump);
    // write_to_buffer(attribute_dump);
    write_to_buffer(inode_metadata);
    const auto empty_size =
        (static_info_->data_block_attribute_table_end - static_info_->data_block_attribute_table_start) * static_info_->block_size + /* attribute map */
        (static_info_->data_bitmap_end - static_info_->data_bitmap_start) * static_info_->block_size /* bitmap */;

    const auto data_compressed = utils::arithmetic::compress(data_);
    dentry_start_ = data_compressed.size() + sizeof(dentry_start_) + empty_size; // so save_dentry_unblocked() knows where to continue

    offset = 0;

    referenced_inode_->resize(dentry_start_);
    offset += referenced_inode_->write(reinterpret_cast<char *>(&dentry_start_), sizeof(uint64_t), offset);
    offset += referenced_inode_->write(reinterpret_cast<const char *>(data_compressed.data()), data_compressed.size(), offset);
    /// Now, we have written all the metadata:
    save_dentry_unblocked();

    // relink root
    inode_construct_info_.parent_fs_governor->header.set_info<RootInodePointerField>(new_inode_num_);
    referenced_inode_->metadata->st_ino = new_inode_num_;
    referenced_inode_->mark_inode_dirty();

    // change old to redundancy
    if (inode_construct_info_.block_attribute->get<BlockStatusField>(old_) == BlockStatus::Available) {
        inode_construct_info_.block_attribute->move<BlockTypeField, BlockTypeCowField>(old_);
        inode_construct_info_.block_attribute->set<BlockTypeField>(old_, BlockType::CowRedundancy);
    }
}

uint64_t cfs::Inode::copy_on_write_invoked_from_child(const uint64_t cow_index, const std::vector<uint8_t> &content)
{
    // check if we are a snapshot entry
    cfs_assert_simple(inode_construct_info_.block_attribute->get<BlockStatusField>(current_referenced_inode_)
        != BlockStatus::SnapshotEntryPoint);
    // const auto old_ = current_referenced_inode_;
    copy_on_write();

    // now, we start to change current dentry reference
    const auto ptr = dentry_map_reversed_search_map_.find(cow_index);
    cfs_assert_simple(ptr != dentry_map_reversed_search_map_.end());
    const auto name = ptr->second;
    dentry_map_reversed_search_map_.erase(ptr);
    const auto ptr_ = dentry_map_.find(name);
    cfs_assert_simple(ptr_ != dentry_map_.end());
    dentry_map_.erase(ptr_);

    // copy over
    const auto new_block = inode_construct_info_.block_manager->allocate();
    inode_construct_info_.block_attribute->set<BlockTypeField>(new_block, BlockType::IndexNode);
    const auto new_lock = referenced_inode_->lock_page(new_block);
    cfs_assert_simple(content.size() == static_info_->block_size);
    std::memcpy(new_lock->mutable_data(), content.data(), content.size());
    // child old block redefined as cow by themselves

    // new pair: name, new_block, relink here
    dentry_map_.emplace(name, new_block);
    dentry_map_reversed_search_map_.emplace(new_block, name);

    // write to dentry
    referenced_inode_->resize(dentry_start_); // clear old data
    save_dentry_unblocked(); // write

    // dlog("copy-on-write child-relink, child block=", cow_index, ", child redirect=", new_block,
        // ", parent (me)=", current_referenced_inode_, " (from=", old_, ", name=", name, ")\n");
    // return the new block to child
    return new_block;
}

cfs::Inode::Inode(
    const uint64_t index,
    Volume *parent_fs_governor,
    BlockAllocator *block_manager,
    Journal *journal,
    BlockAttributeTable *block_attribute,
    Inode *parent_inode)
:
    parent_inode_(parent_inode),
    static_info_(&parent_fs_governor->static_info_)
{
    current_referenced_inode_ = index;
    referenced_inode_ = std::make_unique<InodeData>(index, parent_fs_governor, block_manager, journal, block_attribute);
    inode_construct_info_ = {
        .parent_fs_governor = parent_fs_governor,
        .block_manager = block_manager,
        .journal = journal,
        .block_attribute = block_attribute,
    };
}

void cfs::Inode::resize(const uint64_t size)
{
    std::lock_guard lock(operation_mutex_);
    copy_on_write(); // relink
    referenced_inode_->resize(size);
}

uint64_t cfs::Inode::read(char *data, const uint64_t size, const uint64_t offset)
{
    std::lock_guard lock(operation_mutex_);
    return referenced_inode_->read(data, size, offset);
}

uint64_t cfs::Inode::write(const char *data, const uint64_t size, const uint64_t offset)
{
    std::lock_guard lock(operation_mutex_);
    copy_on_write(); // relink
    return referenced_inode_->write(data, size, offset);
}

void cfs::Inode::chdev(const dev_t dev)
{
    std::lock_guard lock(operation_mutex_);
    copy_on_write(); // relink
    return referenced_inode_->chdev(dev);
}

void cfs::Inode::chrdev(const dev_t dev)
{
    std::lock_guard lock(operation_mutex_);
    copy_on_write(); // relink
    return referenced_inode_->chrdev(dev);
}

void cfs::Inode::chmod(const mode_t mode)
{
    std::lock_guard lock(operation_mutex_);
    copy_on_write(); // relink
    return referenced_inode_->chmod(mode);
}

void cfs::Inode::chown(const uid_t uid, const gid_t gid)
{
    std::lock_guard lock(operation_mutex_);
    copy_on_write(); // relink
    return referenced_inode_->chown(uid, gid);
}

void cfs::Inode::set_atime(const timespec st_atim)
{
    std::lock_guard lock(operation_mutex_);
    copy_on_write(); // relink
    return referenced_inode_->set_atime(st_atim);
}

void cfs::Inode::set_ctime(const timespec st_ctim)
{
    std::lock_guard lock(operation_mutex_);
    copy_on_write(); // relink
    return referenced_inode_->set_ctime(st_ctim);
}

void cfs::Inode::set_mtime(const timespec st_mtim)
{
    std::lock_guard lock(operation_mutex_);
    copy_on_write(); // relink
    return referenced_inode_->set_mtime(st_mtim);
}

uint64_t cfs::Inode::size()
{
    std::lock_guard lock(operation_mutex_);
    return size_unblocked();
}

cfs::stat cfs::Inode::get_stat()
{
    std::lock_guard lock(operation_mutex_);
    return get_stat_unblocked();
}

cfs::Directory::Directory(
    const uint64_t index,
    Volume *parent_fs_governor,
    BlockAllocator *block_manager,
    Journal *journal,
    BlockAttributeTable *block_attribute,
    Inode *parent_inode)
: Inode(index, parent_fs_governor, block_manager, journal, block_attribute, parent_inode)
{
    if (inode_type() != S_IFDIR) {
        throw error::cannot_initialize_dentry_on_non_dentry_inodes();
    }
    std::lock_guard lock(operation_mutex_);
    read_dentry_unblocked();
}

cfs::Directory::dentry_pairs_t cfs::Directory::ls()
{
    // updated from disk and should change sync with the memory so, just read memory
    dentry_pairs_t pairs;
    std::lock_guard lock(operation_mutex_);
    for (const auto& [name, pointer] : dentry_map_) {
        pairs.emplace(name, pointer);
    }
    return pairs;
}

void cfs::Directory::unlink(const std::string & name)
{
    std::lock_guard lock(operation_mutex_);
    copy_on_write(); // relink
    const auto it = dentry_map_.find(name);
    cfs_assert_simple(it != dentry_map_.end());
    const uint64_t inode_pointer = it->second;

    if (inode_construct_info_.block_attribute->get<BlockStatusField>(inode_pointer) == BlockStatus::Available)
    {
        /// create child inode
        Inode target(inode_pointer,
                inode_construct_info_.parent_fs_governor,
                inode_construct_info_.block_manager,
                inode_construct_info_.journal,
                inode_construct_info_.block_attribute,
                this);
        target.copy_on_write();
        target.resize(0); // remove all data in inode pointers
        inode_construct_info_.block_manager->deallocate(target.current_referenced_inode_); // remove child inode
    }
    else {
        // The inode is frozen by snapshot ownership; removing the dentry only
        // drops the active reference. Snapshot reachability decides reclamation.
    }

    // remove child from dentry
    dentry_map_.erase(name);
    dentry_map_reversed_search_map_.erase(inode_pointer);
    save_dentry_unblocked();
}

uint64_t cfs::Directory::erase_entry(const std::string &name)
{
    std::lock_guard lock(operation_mutex_);
    copy_on_write();
    const auto ptr = dentry_map_.find(name);
    cfs_assert_simple (ptr != dentry_map_.end());
    const auto inode = ptr->second;
    dentry_map_.erase(name);
    dentry_map_reversed_search_map_.erase(inode);
    save_dentry_unblocked();
    return inode;
}

void cfs::Directory::add_entry(const std::string &name, const uint64_t index)
{
    std::lock_guard lock(operation_mutex_);
    copy_on_write();
    const auto ptr = dentry_map_.find(name);
    cfs_assert_simple (ptr == dentry_map_.end());
    dentry_map_.emplace(name, index);
    dentry_map_reversed_search_map_.emplace(index, name);
    save_dentry_unblocked();
}

void cfs::Directory::collect_reachable_unblocked(std::vector<uint8_t> &bits)
{
    for (const auto block : referenced_inode_->referenced_blocks()) {
        mark_reachable_bit(bits, block);
    }

    for (const auto &entry : dentry_map_) {
        const auto child = entry.second;
        if (inode_construct_info_.block_attribute->get<BlockStatusField>(child)
            == BlockStatus::SnapshotEntryPoint) {
            continue; // a snapshot owns its own subtree
        }

        struct stat child_stat{};
        std::vector<uint64_t> child_blocks;
        {
            InodeData child_data(child,
                inode_construct_info_.parent_fs_governor,
                inode_construct_info_.block_manager,
                inode_construct_info_.journal,
                inode_construct_info_.block_attribute);
            child_stat = child_data.get_stat();
            child_blocks = child_data.referenced_blocks();
        }

        for (const auto block : child_blocks) {
            mark_reachable_bit(bits, block);
        }

        if ((child_stat.st_mode & S_IFMT) == S_IFDIR) {
            Directory child_directory(child,
                inode_construct_info_.parent_fs_governor,
                inode_construct_info_.block_manager,
                inode_construct_info_.journal,
                inode_construct_info_.block_attribute,
                this);
            child_directory.collect_reachable_unblocked(bits);
        }
    }
}

void cfs::Directory::snapshot(const std::string &name)
{
    std::lock_guard<std::mutex> lock(operation_mutex_);
    copy_on_write();
    cfs_assert_simple(parent_inode_ == nullptr);
    bool success = false;
    CFS_TRANSACTION(inode_construct_info_.journal, success, GlobalTransaction_Major_SnapshotCreation);
    std::vector<uint8_t> root_raw_dump;
    uint64_t old_dentry_start_ = 0;
    std::vector<uint64_t> level3s;

    uint64_t new_inode_index = 0;
    {
        auto new_inode = make_inode_unblocked<Directory>(name);
        root_raw_dump.resize(referenced_inode_->get_stat().st_size);
        referenced_inode_->read(reinterpret_cast<char *>(root_raw_dump.data()), root_raw_dump.size(), 0);
        new_inode.write(reinterpret_cast<char *>(root_raw_dump.data()), root_raw_dump.size(), 0);
        new_inode_index = new_inode.current_referenced_inode_;
    }

    // force CoW updates from now on
    for (uint64_t i = 0; i < static_info_->data_table_end - static_info_->data_table_start; i++)
    {
        const auto attr = inode_construct_info_.block_attribute->get(i);
        if (inode_construct_info_.block_manager->is_allocated(i) && attr.block_status == BlockStatus::Available) {
            inode_construct_info_.block_attribute->set<BlockStatusField>(i, BlockStatus::SnapshotBlock);
        }
    }

    // remove all snapshot links in new root shadow copy
    {
        Directory new_dentry = Directory(new_inode_index,
            inode_construct_info_.parent_fs_governor,
            inode_construct_info_.block_manager,
            inode_construct_info_.journal,
            inode_construct_info_.block_attribute,
            this);

        const auto dentry_map_local = dentry_map_; // erase_entry will cause a CoW that will, in turn, modify dentry_map_
        // that means for loop will be reference an object that no longer exists, thus we use a local copy instead of direct global
        // object
        for (const auto & [ptr_name, ptr]: dentry_map_local)
        {
            if (inode_construct_info_.block_attribute->get<BlockStatusField>(ptr) == BlockStatus::SnapshotEntryPoint
                || !inode_construct_info_.block_manager->is_allocated(ptr) /* CoW refresh happened, and this inode was not notified */
                || ptr_name == name) // me
            {
                new_dentry.erase_entry(ptr_name); // CoW is enforced, so any updates should not temper the root
            }
        }

        new_dentry.copy_on_write(); // force at least one copy of CoW

        // update reference
        new_inode_index = new_dentry.current_referenced_inode_;
    }

    // under current root, add snapshot entry link
    dentry_map_.emplace(name, new_inode_index);
    dentry_map_reversed_search_map_.emplace(new_inode_index, name);
    save_dentry_unblocked();

    const auto map_size = static_info_->data_table_end - static_info_->data_table_start;
    const auto map_bytes = (static_info_->data_bitmap_end - static_info_->data_bitmap_start) * static_info_->block_size;

    // A snapshot entry owns exactly the blocks reachable from its root tree.
    // This reachability bitmap, not a per-block reference counter, is the
    // authoritative record used by offline deletion and fsck.
    std::vector<uint8_t> reachable_bitmap(map_bytes, 0);
    {
        Directory snapshot_root(new_inode_index,
            inode_construct_info_.parent_fs_governor,
            inode_construct_info_.block_manager,
            inode_construct_info_.journal,
            inode_construct_info_.block_attribute,
            this);
        snapshot_root.collect_reachable_unblocked(reachable_bitmap);
        old_dentry_start_ = snapshot_root.dentry_start_;
        level3s = snapshot_root.referenced_inode_->linearize_all_blocks().level3_pointers;
    }

    auto replace_write = [this, &level3s](const std::vector<uint8_t> & data, const uint64_t offset)
    {
        const uint64_t bytes = data.size();
        const uint64_t start = offset;
        const uint64_t start_block = start / static_info_->block_size;
        const uint64_t first_block_skip = start % static_info_->block_size;
        const uint64_t first_block_write = bytes > (static_info_->block_size - first_block_skip)
            ? (static_info_->block_size - first_block_skip)
            : (bytes - first_block_skip);
        const uint64_t rest_of_the_bytes = bytes - first_block_write;
        const uint64_t rest_continuous = rest_of_the_bytes / static_info_->block_size;
        const uint64_t last_block_write = rest_of_the_bytes % static_info_->block_size;

        uint64_t src_offset = 0;
        auto replace_write_sig = [&](const uint64_t block, const uint64_t size, const uint64_t w_off) {
            const auto blk_lock = inode_construct_info_.parent_fs_governor->lock(level3s[block] + static_info_->data_table_start);
            std::memcpy(blk_lock.mutable_data() + w_off, data.data() + src_offset, size);
            src_offset += size;
        };

        // without CoW, in place replace
        replace_write_sig(start_block, first_block_write, first_block_skip);
        for (uint64_t i = 1; i <= rest_continuous; i++) {
            replace_write_sig(start_block + i, static_info_->block_size, 0);
        }
        if (last_block_write != 0) {
            replace_write_sig(start_block + rest_continuous + 1, last_block_write, 0);
        }
    };

    /// [dentry_start_]
    /// [Compressed Metadata]
    /// [Attribute Map, size=(data_block_attribute_table_end - data_block_attribute_table_start) * block_size]
    /// [Bitmap, size=(data_bitmap_end - data_bitmap_start) * block_size]
    /// -> dentry_start_
    /// [Dentry, compressed]

    // Write the snapshot's reachability bitmap into its reserved metadata area.
    replace_write(reachable_bitmap, old_dentry_start_ - map_bytes);

    // then we mark again to mask any missing ones during CoW
    for (uint64_t i = 0; i < static_info_->data_table_end - static_info_->data_table_start; i++)
    {
        const auto attr = inode_construct_info_.block_attribute->get(i);
        if (inode_construct_info_.block_manager->is_allocated(i))
        {
            if (attr.block_status == BlockStatus::Available) {
                inode_construct_info_.block_attribute->set<BlockStatusField>(i, BlockStatus::SnapshotBlock);
            }

        }
    }

    // set new inode as snapshot entry point
    inode_construct_info_.block_attribute->set<BlockStatusField>(new_inode_index,
                                                             BlockStatus::SnapshotEntryPoint);

    inode_construct_info_.parent_fs_governor->sync(); // sync when snapshot
    success = true;
}

void cfs::Directory::revert(const std::string &name)
{
    std::lock_guard<std::mutex> lock(operation_mutex_);
    cfs_assert_simple(parent_inode_ == nullptr); // force root
    bool success = false;
    CFS_TRANSACTION(inode_construct_info_.journal, success, GlobalTransaction_Major_SnapshotCreation);

    const auto ptr = dentry_map_.find(name);
    cfs_assert_simple(ptr != dentry_map_.end());

    // remove all post snapshot changes
    for (uint64_t i = 0; i < static_info_->data_table_end - static_info_->data_table_start; i++)
    {
        if (inode_construct_info_.block_manager->is_allocated(i))
        {
            if (inode_construct_info_.block_attribute->get<BlockStatusField>(i) == BlockStatus::Available) {
                inode_construct_info_.block_attribute->move<BlockTypeField, BlockTypeCowField>(i);
                inode_construct_info_.block_attribute->set<BlockTypeField>(i, BlockType::CowRedundancy);
            }
        }
    }

    // backup snapshot entries
    std::vector < std::pair < std::string, uint64_t > > snapshot_entry_list;
    for (const auto & [pointer_name, pointer] : dentry_map_) {
        if (inode_construct_info_.block_attribute->get<BlockStatusField>(pointer) == BlockStatus::SnapshotEntryPoint) {
            snapshot_entry_list.emplace_back(pointer_name, pointer);
        }
    }

    // get inode
    const uint64_t inode_pointer = ptr->second;
    // make a dentry from that
    current_referenced_inode_ = inode_pointer;
    referenced_inode_.reset();
    referenced_inode_ = std::make_unique<InodeData>(inode_pointer,
        inode_construct_info_.parent_fs_governor,
        inode_construct_info_.block_manager,
        inode_construct_info_.journal,
        inode_construct_info_.block_attribute);

    // reinit dentry
    dentry_map_.clear();
    dentry_map_reversed_search_map_.clear();
    read_dentry_unblocked();
    root_cow(); // force a CoW to redirect root, skip check (we will discard)

    // add missing snapshot entry link
    for (const auto & [pointer_name, pointer] : snapshot_entry_list)
    {
        if (pointer != current_referenced_inode_) {
            dentry_map_.emplace(pointer_name, pointer);
            dentry_map_reversed_search_map_.emplace(pointer, pointer_name);
        }
    }

    save_dentry_unblocked(); // save on disk

    // reset reference state
    for (uint64_t i = 0; i < static_info_->data_table_end - static_info_->data_table_start; i++)
    {
        const auto attr = inode_construct_info_.block_attribute->get(i);
        if (inode_construct_info_.block_manager->is_allocated(i))
        {
            if (attr.block_status == BlockStatus::Available) {
                inode_construct_info_.block_attribute->set<BlockStatusField>(i, BlockStatus::SnapshotBlock);
            }

        }
    }

    uint64_t non_cow_blocks = 0;
    for (uint64_t i = 0; i < static_info_->data_table_end - static_info_->data_table_start; i++)
    {
        const auto attr = inode_construct_info_.block_attribute->get(i);
        if (inode_construct_info_.block_manager->is_allocated(i)) {
            non_cow_blocks += (attr.block_type != 0x00) ? 1 : 0;
        }
    }

    inode_construct_info_.parent_fs_governor->header.set_info<AllocatedNonCowBlocksField>(non_cow_blocks);
    inode_construct_info_.parent_fs_governor->sync(); // sync when snapshot
    success = true;
}

void cfs::Directory::delete_snapshot(const std::string &name)
{
    std::lock_guard<std::mutex> lock(operation_mutex_);
    copy_on_write();
    cfs_assert_simple(parent_inode_ == nullptr);

    const auto target = dentry_map_.find(name);
    cfs_assert_simple(target != dentry_map_.end());
    const uint64_t target_index = target->second;
    if (inode_construct_info_.block_attribute->get<BlockStatusField>(target_index) != BlockStatus::SnapshotEntryPoint) {
        throw error::invalid_argument("snapshot deletion requires a snapshot entry");
    }

    bool success = false;
    CFS_TRANSACTION(inode_construct_info_.journal, success, GlobalTransaction_Major_SnapshotDeletion);

    const uint64_t map_size = static_info_->data_table_end - static_info_->data_table_start;
    const uint64_t map_bytes = (static_info_->data_bitmap_end - static_info_->data_bitmap_start) * static_info_->block_size;

    auto read_snapshot_bitmap = [&](Directory &snapshot) {
        std::vector<uint8_t> bitmap(map_bytes, 0);
        const uint64_t bitmap_start = snapshot.dentry_start_ - map_bytes;
        snapshot.referenced_inode_->read(reinterpret_cast<char *>(bitmap.data()), map_bytes, bitmap_start);
        return bitmap;
    };

    std::vector<uint8_t> target_bitmap;
    {
        Directory snapshot_root(target_index,
            inode_construct_info_.parent_fs_governor,
            inode_construct_info_.block_manager,
            inode_construct_info_.journal,
            inode_construct_info_.block_attribute,
            this);
        target_bitmap = read_snapshot_bitmap(snapshot_root);
    }

    // The active tree does not own snapshot subtrees. Snapshot entries are
    // skipped by collect_reachable_unblocked; their bitmaps are independent
    // ownership records.
    std::vector<uint8_t> active_bitmap(map_bytes, 0);
    collect_reachable_unblocked(active_bitmap);

    std::vector<uint8_t> remaining_snapshot_union(map_bytes, 0);
    std::vector<uint8_t> remaining_snapshot_roots(map_size, 0);
    for (const auto & [entry_name, pointer] : dentry_map_) {
        if (entry_name == name) continue;
        if (inode_construct_info_.block_attribute->get<BlockStatusField>(pointer) != BlockStatus::SnapshotEntryPoint) continue;

        remaining_snapshot_roots[pointer] = 1;
        Directory snapshot_root(pointer,
            inode_construct_info_.parent_fs_governor,
            inode_construct_info_.block_manager,
            inode_construct_info_.journal,
            inode_construct_info_.block_attribute,
            this);
        const auto bitmap = read_snapshot_bitmap(snapshot_root);
        for (uint64_t i = 0; i < map_bytes; ++i) {
            remaining_snapshot_union[i] |= bitmap[i];
        }
    }

    // Recompute ownership after removing this snapshot. A block may be
    // reclaimed only when the target snapshot is its sole owner.
    for (uint64_t i = 0; i < map_size; ++i) {
        const bool in_target = reachable_bit(target_bitmap, i);
        const bool owned_elsewhere = reachable_bit(active_bitmap, i)
            || reachable_bit(remaining_snapshot_union, i)
            || remaining_snapshot_roots[i];
        if (in_target && !owned_elsewhere) {
            inode_construct_info_.block_attribute->move<BlockTypeField, BlockTypeCowField>(i);
            inode_construct_info_.block_attribute->set<BlockTypeField>(i, BlockType::CowRedundancy);
        }
    }

    // SnapshotBlock/SnapshotEntryPoint are a rebuildable shorthand for the
    // union of snapshot ownership bitmaps.
    for (uint64_t i = 0; i < map_size; ++i) {
        const auto attr = inode_construct_info_.block_attribute->get(i);
        if (remaining_snapshot_roots[i]) {
            if (attr.block_status != BlockStatus::SnapshotEntryPoint) {
                inode_construct_info_.block_attribute->set<BlockStatusField>(i, BlockStatus::SnapshotEntryPoint);
            }
        } else if (reachable_bit(remaining_snapshot_union, i)) {
            if (attr.block_status != BlockStatus::SnapshotBlock) {
                inode_construct_info_.block_attribute->set<BlockStatusField>(i, BlockStatus::SnapshotBlock);
            }
        } else if (attr.block_status != BlockStatus::Available) {
            inode_construct_info_.block_attribute->set<BlockStatusField>(i, BlockStatus::Available);
        }
    }

    dentry_map_.erase(name);
    dentry_map_reversed_search_map_.erase(target_index);
    save_dentry_unblocked();

    uint64_t non_cow_blocks = 0;
    for (uint64_t i = 0; i < map_size; ++i) {
        const auto attr = inode_construct_info_.block_attribute->get(i);
        if (inode_construct_info_.block_manager->is_allocated(i)) {
            non_cow_blocks += (attr.block_type != 0x00) ? 1 : 0;
        }
    }
    inode_construct_info_.parent_fs_governor->header.set_info<AllocatedNonCowBlocksField>(non_cow_blocks);
    inode_construct_info_.parent_fs_governor->sync();
    success = true;
}
