#include "inode.h"
#include "lz4frame.h"

namespace
{
    inline void mark_reachable_bit(std::vector<uint8_t> & bits, const uint64_t block)
    {
        if ((block >> 3) >= bits.size()) return;
        bits[block >> 3] |= static_cast<uint8_t>(1u << (block & 7u));
    }

    inline bool reachable_bit(const std::vector<uint8_t> & bits, const uint64_t block)
    {
        if ((block >> 3) >= bits.size()) return false;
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
        buffer_.push_back(0); // NUL-terminated directory name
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
    if (inode_size < dentry_start_ || inode_size > static_cast<uint64_t>(INT64_MAX)) {
        elog("dentry_start=", dentry_start_, ", but size is ", inode_size, "\n");
        return;
    }

    const int64_t buffer_size = static_cast<int64_t>(inode_size) - static_cast<int64_t>(dentry_start_);
    if (buffer_size == 0) {
        return;
    }

    std::vector<uint8_t> buffer_(buffer_size, 0);
    const auto rSize = referenced_inode_->read(reinterpret_cast<char *>(buffer_.data()), buffer_.size(), dentry_start_);
    cfs_assert_simple(rSize == buffer_.size());

    if (buffer_.size() < sizeof(cfs_magic_number)) {
        elog("dentry payload too short\n");
        return;
    }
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
    // The root has no parent directory to relink it. Allocate a fresh inode
    // block, copy the whole inode record, and publish it through the super-
    // block. Root metadata is ordinary inode data again: no global bitmap or
    // attribute map is embedded in it.
    const auto new_inode_num_ = inode_construct_info_.block_manager->allocate();
    inode_construct_info_.block_attribute->set<BlockTypeField>(new_inode_num_, BlockType::IndexNode);
    {
        const auto new_lock = inode_construct_info_.parent_fs_governor->
                lock(new_inode_num_ + static_info_->data_table_start);
        std::memcpy(new_lock.mutable_data(), referenced_inode_->inode_effective_lock_.data(), static_info_->block_size);
    }

    const auto old_ = current_referenced_inode_;
    current_referenced_inode_ = new_inode_num_;
    referenced_inode_.reset();
    referenced_inode_ = std::make_unique<InodeData>(new_inode_num_,
        inode_construct_info_.parent_fs_governor,
        inode_construct_info_.block_manager,
        inode_construct_info_.journal,
        inode_construct_info_.block_attribute);
    referenced_inode_->metadata->st_ino = new_inode_num_;
    referenced_inode_->mark_inode_dirty();

    if (inode_construct_info_.block_attribute->get<BlockStatusField>(old_) == BlockStatus::Available) {
        inode_construct_info_.block_attribute->set<BlockTypeField>(old_, BlockType::CowRedundancy);
    }

    inode_construct_info_.parent_fs_governor->header.set_info<RootInodePointerField>(new_inode_num_);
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
    copy_on_write(); // relink
    referenced_inode_->resize(size);
}

uint64_t cfs::Inode::read(char *data, const uint64_t size, const uint64_t offset)
{
    return referenced_inode_->read(data, size, offset);
}

uint64_t cfs::Inode::write(const char *data, const uint64_t size, const uint64_t offset)
{
    copy_on_write(); // relink
    return referenced_inode_->write(data, size, offset);
}

void cfs::Inode::chdev(const dev_t dev)
{
    copy_on_write(); // relink
    return referenced_inode_->chdev(dev);
}

void cfs::Inode::chrdev(const dev_t dev)
{
    copy_on_write(); // relink
    return referenced_inode_->chrdev(dev);
}

void cfs::Inode::chmod(const mode_t mode)
{
    copy_on_write(); // relink
    return referenced_inode_->chmod(mode);
}

void cfs::Inode::chown(const uid_t uid, const gid_t gid)
{
    copy_on_write(); // relink
    return referenced_inode_->chown(uid, gid);
}

void cfs::Inode::set_atime(const timespec st_atim)
{
    copy_on_write(); // relink
    return referenced_inode_->set_atime(st_atim);
}

void cfs::Inode::set_ctime(const timespec st_ctim)
{
    copy_on_write(); // relink
    return referenced_inode_->set_ctime(st_ctim);
}

void cfs::Inode::set_mtime(const timespec st_mtim)
{
    copy_on_write(); // relink
    return referenced_inode_->set_mtime(st_mtim);
}

uint64_t cfs::Inode::size()
{
    return size_unblocked();
}

cfs::stat cfs::Inode::get_stat()
{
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
    read_dentry_unblocked();
}

cfs::Directory::dentry_pairs_t cfs::Directory::ls()
{
    // updated from disk and should change sync with the memory so, just read memory
    dentry_pairs_t pairs;
    for (const auto& [name, pointer] : dentry_map_) {
        pairs.emplace(name, pointer);
    }
    return pairs;
}

void cfs::Directory::unlink(const std::string & name)
{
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

void cfs::Directory::refresh_snapshot_statuses()
{
    const uint64_t map_size = static_info_->data_table_end - static_info_->data_table_start;
    const uint64_t map_bytes = (static_info_->data_bitmap_end - static_info_->data_bitmap_start) * static_info_->block_size;
    std::vector<uint8_t> snapshot_union(map_bytes, 0);
    std::vector<uint8_t> snapshot_roots(map_size, 0);

    for (const auto & [entry_name, pointer] : dentry_map_) {
        (void)entry_name;
        if (pointer >= map_size) continue;
        if (inode_construct_info_.block_attribute->get<BlockStatusField>(pointer) != BlockStatus::SnapshotEntryPoint) continue;
        snapshot_roots[pointer] = 1;
        Directory snapshot_root(pointer,
            inode_construct_info_.parent_fs_governor,
            inode_construct_info_.block_manager,
            inode_construct_info_.journal,
            inode_construct_info_.block_attribute,
            this);
        const auto bitmap = snapshot_root.read_snapshot_bitmap(map_bytes);
        for (uint64_t i = 0; i < map_bytes; ++i) snapshot_union[i] |= bitmap[i];
    }

    for (uint64_t i = 0; i < map_size; ++i) {
        const auto expected = snapshot_roots[i]
            ? BlockStatus::SnapshotEntryPoint
            : reachable_bit(snapshot_union, i) ? BlockStatus::SnapshotBlock : BlockStatus::Available;
        if (inode_construct_info_.block_attribute->get<BlockStatusField>(i) != expected) {
            inode_construct_info_.block_attribute->set<BlockStatusField>(i, expected);
        }
    }
}

std::vector<uint8_t> cfs::Directory::read_snapshot_bitmap(const uint64_t bitmap_bytes)
{
    const auto snapshot_stat = referenced_inode_->get_stat();
    cfs_assert_simple(snapshot_stat.st_size >= static_cast<off_t>(
        bitmap_bytes + sizeof(SnapshotBitmapFooter)));
    SnapshotBitmapFooter footer{};
    cfs_assert_simple(referenced_inode_->read(
        reinterpret_cast<char *>(&footer), sizeof(footer),
        static_cast<uint64_t>(snapshot_stat.st_size) - sizeof(footer)) == sizeof(footer));
    cfs_assert_simple(footer.magic == cfs_snapshot_bitmap_magic);
    cfs_assert_simple(footer.bitmap_bytes == bitmap_bytes);

    const uint64_t bitmap_offset = static_cast<uint64_t>(snapshot_stat.st_size) - sizeof(footer) - bitmap_bytes;
    std::vector<uint8_t> bitmap(bitmap_bytes, 0);
    cfs_assert_simple(referenced_inode_->read(
        reinterpret_cast<char *>(bitmap.data()), bitmap_bytes, bitmap_offset) == bitmap_bytes);
    cfs_assert_simple(footer.bitmap_checksum == utils::arithmetic::hash64(bitmap.data(), bitmap.size()));
    return bitmap;
}

void cfs::Directory::snapshot(const std::string &name)
{
    copy_on_write();
    cfs_assert_simple(parent_inode_ == nullptr);

    std::vector<uint8_t> root_raw_dump;
    uint64_t new_inode_index = 0;
    {
        auto new_inode = make_inode_unblocked<Directory>(name);
        const auto root_stat = referenced_inode_->get_stat();
        root_raw_dump.resize(static_cast<std::size_t>(root_stat.st_size));
        if (!root_raw_dump.empty()) {
            referenced_inode_->read(reinterpret_cast<char *>(root_raw_dump.data()), root_raw_dump.size(), 0);
            new_inode.write(reinterpret_cast<char *>(root_raw_dump.data()), root_raw_dump.size(), 0);
        }
        new_inode_index = new_inode.current_referenced_inode_;
    }

    // Freeze every block that is currently live before making the shadow root.
    // CoW paths only reclassify old blocks whose status is Available; this
    // keeps the old snapshot-reachable blocks from being marked redundant.
    for (uint64_t i = 0; i < static_info_->data_table_end - static_info_->data_table_start; i++) {
        if (inode_construct_info_.block_manager->is_allocated(i)
            && inode_construct_info_.block_attribute->get<BlockStatusField>(i) == BlockStatus::Available) {
            inode_construct_info_.block_attribute->set<BlockStatusField>(i, BlockStatus::SnapshotBlock);
        }
    }

    // Remove snapshot links from the snapshot's own root shadow copy.
    {
        Directory new_dentry(new_inode_index,
            inode_construct_info_.parent_fs_governor,
            inode_construct_info_.block_manager,
            inode_construct_info_.journal,
            inode_construct_info_.block_attribute,
            this);

        const auto dentry_map_local = dentry_map_;
        for (const auto & [ptr_name, ptr]: dentry_map_local) {
            if (inode_construct_info_.block_attribute->get<BlockStatusField>(ptr) == BlockStatus::SnapshotEntryPoint
                || !inode_construct_info_.block_manager->is_allocated(ptr)
                || ptr_name == name) {
                new_dentry.erase_entry(ptr_name);
            }
        }
        new_dentry.copy_on_write();
        new_inode_index = new_dentry.current_referenced_inode_;
    }

    // Link the snapshot into the active root.
    dentry_map_.emplace(name, new_inode_index);
    dentry_map_reversed_search_map_.emplace(new_inode_index, name);
    save_dentry_unblocked();

    const uint64_t map_bytes = (static_info_->data_bitmap_end - static_info_->data_bitmap_start) * static_info_->block_size;

    // The snapshot owns a normal inode data stream.  Its ordinary compressed
    // dentry payload is followed by [bitmap][footer]; the footer locates and
    // checks the bitmap.  No part of the allocation bitmap or attribute map is
    // embedded in the inode any more.
    {
    Directory snapshot_root(new_inode_index,
        inode_construct_info_.parent_fs_governor,
        inode_construct_info_.block_manager,
        inode_construct_info_.journal,
        inode_construct_info_.block_attribute,
        this);

    auto & snapshot_data = *snapshot_root.referenced_inode_;
    const uint64_t bitmap_offset = static_cast<uint64_t>(snapshot_data.get_stat().st_size);
    std::vector<uint8_t> reachable_bitmap(map_bytes, 0);
    if (map_bytes != 0) {
        snapshot_data.write(reinterpret_cast<const char *>(reachable_bitmap.data()), map_bytes, bitmap_offset);
    }
    const uint64_t footer_offset = bitmap_offset + map_bytes;
    SnapshotBitmapFooter footer{
        .magic = cfs_snapshot_bitmap_magic,
        .bitmap_bytes = map_bytes,
        .bitmap_checksum = 0,
    };
    snapshot_data.write(reinterpret_cast<const char *>(&footer), sizeof(footer), footer_offset);

    // The bitmap includes the data/pointer blocks that hold the bitmap itself,
    // so collect after the placeholder has allocated all of its storage.
    snapshot_root.collect_reachable_unblocked(reachable_bitmap);

    auto overwrite_in_place = [&](const uint64_t offset, const void * source, const uint64_t bytes) {
        const auto level3 = snapshot_data.linearize_all_blocks().level3_pointers;
        const uint64_t block_size = static_info_->block_size;
        uint64_t done = 0;
        while (done < bytes) {
            const uint64_t position = offset + done;
            const uint64_t data_index = position / block_size;
            const uint64_t in_block = position % block_size;
            const uint64_t chunk = std::min<uint64_t>(bytes - done, block_size - in_block);
            cfs_assert_simple(data_index < level3.size());
            const auto block = snapshot_data.lock_page(level3[data_index]);
            std::memcpy(block->mutable_data() + in_block,
                static_cast<const char *>(source) + done, chunk);
            done += chunk;
        }
    };

    overwrite_in_place(bitmap_offset, reachable_bitmap.data(), map_bytes);
    footer.bitmap_checksum = utils::arithmetic::hash64(reachable_bitmap.data(), reachable_bitmap.size());
    overwrite_in_place(footer_offset, &footer, sizeof(footer));
    }

    // Release snapshot_root's inode lock before status refresh opens it again.
    inode_construct_info_.block_attribute->set<BlockStatusField>(new_inode_index,
        BlockStatus::SnapshotEntryPoint);
    refresh_snapshot_statuses();
}

void cfs::Directory::revert(const std::string &name)
{
    cfs_assert_simple(parent_inode_ == nullptr);

    const auto ptr = dentry_map_.find(name);
    cfs_assert_simple(ptr != dentry_map_.end());

    std::vector < std::pair < std::string, uint64_t > > snapshot_entry_list;
    for (const auto & [pointer_name, pointer] : dentry_map_) {
        if (inode_construct_info_.block_attribute->get<BlockStatusField>(pointer) == BlockStatus::SnapshotEntryPoint) {
            snapshot_entry_list.emplace_back(pointer_name, pointer);
        }
    }

    const uint64_t inode_pointer = ptr->second;
    current_referenced_inode_ = inode_pointer;
    referenced_inode_.reset();
    referenced_inode_ = std::make_unique<InodeData>(inode_pointer,
        inode_construct_info_.parent_fs_governor,
        inode_construct_info_.block_manager,
        inode_construct_info_.journal,
        inode_construct_info_.block_attribute);

    // The snapshot's file data ends with its bitmap footer.  Reading its
    // dentry still works because the dentry frame ends before the footer;
    // root_cow then makes a new active root and save_dentry_unblocked shrinks
    // the active file back to just [dentry_start][magic][compressed dentry].
    dentry_map_.clear();
    dentry_map_reversed_search_map_.clear();
    read_dentry_unblocked();
    root_cow();

    for (const auto & [pointer_name, pointer] : snapshot_entry_list) {
        if (pointer != current_referenced_inode_) {
            dentry_map_.emplace(pointer_name, pointer);
            dentry_map_reversed_search_map_.emplace(pointer, pointer_name);
        }
    }

    save_dentry_unblocked();
    refresh_snapshot_statuses();
}

void cfs::Directory::delete_snapshot(const std::string &name)
{
    copy_on_write();
    cfs_assert_simple(parent_inode_ == nullptr);

    const auto target = dentry_map_.find(name);
    cfs_assert_simple(target != dentry_map_.end());
    const uint64_t target_index = target->second;
    if (inode_construct_info_.block_attribute->get<BlockStatusField>(target_index) != BlockStatus::SnapshotEntryPoint) {
        throw error::invalid_argument("snapshot deletion requires a snapshot entry");
    }

    const uint64_t map_size = static_info_->data_table_end - static_info_->data_table_start;
    const uint64_t map_bytes = (static_info_->data_bitmap_end - static_info_->data_bitmap_start) * static_info_->block_size;

    std::vector<uint8_t> target_bitmap;
    {
        Directory snapshot_root(target_index,
            inode_construct_info_.parent_fs_governor,
            inode_construct_info_.block_manager,
            inode_construct_info_.journal,
            inode_construct_info_.block_attribute,
            this);
        target_bitmap = snapshot_root.read_snapshot_bitmap(map_bytes);
    }

    std::vector<uint8_t> active_bitmap(map_bytes, 0);
    collect_reachable_unblocked(active_bitmap);
    // An older superblock bank still advertises its root as fallback. Keep
    // every block in that tree as well when deciding what is reclaimable.
    for (const uint64_t fallback_root : inode_construct_info_.parent_fs_governor->retained_root_pointers()) {
        if (fallback_root == current_referenced_inode_) continue;
        Directory fallback(fallback_root,
            inode_construct_info_.parent_fs_governor,
            inode_construct_info_.block_manager,
            inode_construct_info_.journal,
            inode_construct_info_.block_attribute,
            nullptr);
        fallback.collect_reachable_unblocked(active_bitmap);
    }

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
        const auto bitmap = snapshot_root.read_snapshot_bitmap(map_bytes);
        for (uint64_t i = 0; i < map_bytes; ++i) remaining_snapshot_union[i] |= bitmap[i];
    }

    for (uint64_t i = 0; i < map_size; ++i) {
        const bool in_target = reachable_bit(target_bitmap, i);
        const bool owned_elsewhere = reachable_bit(active_bitmap, i)
            || reachable_bit(remaining_snapshot_union, i)
            || remaining_snapshot_roots[i];
        if (in_target && !owned_elsewhere) {
            inode_construct_info_.block_attribute->set<BlockTypeField>(i, BlockType::CowRedundancy);
        }
    }

    dentry_map_.erase(name);
    dentry_map_reversed_search_map_.erase(target_index);
    save_dentry_unblocked();
    refresh_snapshot_statuses();
}
