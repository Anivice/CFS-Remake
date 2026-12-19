#include "inode_data.h"
#include "volume.h"
#include "block_allocator.h"
#include "block_attribute_table.h"
#include "block_bitmap.h"
#include "journal.h"
#include "error.h"
#include "utils.h"

#include <cstring>
#include <ranges>
#include <iostream>
#include <limits>
#include <tsl/hopscotch_map.h>

namespace cfs
{

cfs::InodeData::PageLock::PageLock(const uint64_t index, Volume *fs,
    InodeData *parent): lock_(fs->lock(index + fs->static_info_.data_table_start)), parent_(parent), index_(index)
{
    before_.resize(lock_.size());
    std::memcpy(before_.data(), lock_.data(), lock_.size());

    // Sealing is explicit. A sealed block whose 22-bit hash happens to be
    // zero must still be verified; a cleared checksum cannot opt out of the
    // check because the attribute page itself is sealed independently.
    const BlockAttribute attr = parent_->block_attribute_->get(index_);
    if (!attr.checksum_sealed) {
        checksum_unsealed_ = true;
    } else {
        const uint32_t actual = utils::arithmetic::hash22(
            reinterpret_cast<const uint8_t *>(lock_.data()), lock_.size());
        if (attr.block_checksum != actual) fs->report_silent_corruption(index_, attr.block_checksum, actual);
    }
}

cfs::InodeData::PageLock::~PageLock()
{
    const bool changed = std::memcmp(before_.data(), lock_.data(), lock_.size()) != 0;
    if (changed || checksum_unsealed_)
    {
        parent_->block_attribute_->set<BlockChecksumField>(index_,
            utils::arithmetic::hash22(reinterpret_cast<const uint8_t *>(lock_.data()), lock_.size())
        );
    }
}

cfs::InodeData::PageLock cfs::InodeData::lock_page(const uint64_t index, const bool linker)
{
    cfs_assert_simple(index != block_index_
        && index < (parent_fs_governor_->static_info_.data_table_end - parent_fs_governor_->static_info_.data_table_start));
    if (!linker && block_attribute_->get<BlockTypeField>(index) == BlockType::PointerBlock) {
        throw cfs::error::assertion_failed("Attempt to read pointer without stating as linker");
    }
    return {index, parent_fs_governor_, this};
}

uint64_t cfs::InodeData::copy_on_write(const uint64_t index, const bool linker)
{
    cfs_assert_simple(index != block_index_); // can't CoW on my own. this should be done by dentry
    const auto new_block = block_manager_->allocate();
    block_attribute_->set<BlockTypeField>(new_block, BlockType::StorageBlock);
    const auto new_ = lock_page(new_block, linker);
    const auto old_ = lock_page(index, linker);
    std::memcpy(new_->mutable_data(), old_->data(), block_size_);

    if (block_attribute_->get<BlockStatusField>(index) == BlockStatus::Available) {
        block_attribute_->set<BlockTypeField>(index, BlockType::CowRedundancy);
    }
    return new_block;
}

cfs::InodeData::LinearizedBlocks cfs::InodeData::linearize_all_blocks()
{
    const auto descriptor = size_to_linearized_block_descriptor(this->metadata->st_size);
    std::vector < uint64_t > level1_pointers;

    for (uint64_t i = 0; i < descriptor.level1_pointers; i++) {
        level1_pointers.push_back(this->level1_indexes[i]);
    }

    auto read_lower_by_upper_w_size = [this](
        const uint64_t pointers,
        const std::vector < uint64_t > & upper)->std::vector < uint64_t >
    {
        std::vector < uint64_t > ret;
        uint64_t index = 0;
        std::ranges::for_each(upper, [&](const uint64_t pointer)
        {
            const auto lock = lock_page(pointer, true);
            const auto length = std::min(lock->size(), (pointers - ret.size()) * sizeof(uint64_t));
            std::vector < uint64_t > new_data;
            new_data.resize(length / sizeof(uint64_t), 0);
            std::memcpy(new_data.data(), lock->data(), length);
            ret.insert_range(ret.end(), new_data);
            index++;
        });

        return ret;
    };

    const std::vector<uint64_t> level2_pointers = read_lower_by_upper_w_size(descriptor.level2_pointers, level1_pointers);
    const std::vector<uint64_t> level3_pointers = read_lower_by_upper_w_size(descriptor.level3_pointers, level2_pointers);

    return {
        .level1_pointers = level1_pointers,
        .level2_pointers = level2_pointers,
        .level3_pointers = level3_pointers
    };
}

cfs::InodeData::BlockLayoutDescriptor
cfs::InodeData::size_to_linearized_block_descriptor(const uint64_t size) const
{
    auto blocks_requires_for_this_many_pointers = [&](const uint64_t pointers)->uint64_t {
        return cfs::utils::arithmetic::count_cell_with_cell_size(
            block_size_ / sizeof(uint64_t), // how many pointers can a storage hold?
            pointers); // this many pointers
    };
    LinearizedBlocks linearized_block;
    /// basically, how many storage blocks, i.e., level 3 blocks
    const uint64_t required_level3_blocks = cfs::utils::arithmetic::count_cell_with_cell_size(block_size_, size);
    const uint64_t required_level2_blocks = blocks_requires_for_this_many_pointers(required_level3_blocks);
    const uint64_t required_level1_blocks = blocks_requires_for_this_many_pointers(required_level2_blocks);
    if (required_level1_blocks > level1_capacity) {
        std::cerr << "File size overload!" << std::endl;
        throw error::no_more_free_spaces("Max file size more than inode can hold");
    }

    return {
        .level1_pointers = required_level1_blocks,
        .level2_pointers = required_level2_blocks,
        .level3_pointers = required_level3_blocks
    };
}

cfs::InodeData::AllocationMap
cfs::InodeData::reallocate_linearized_block_by_descriptor(const BlockLayoutDescriptor &descriptor)
{
    auto alloc = [&](const uint8_t blk_type)->uint64_t
    {
        const auto blk = block_manager_->allocate();
        block_attribute_->set<BlockTypeField>(blk, blk_type);
        return blk;
    };

    auto dealloc = [&](const uint64_t index)
    {
        return block_manager_->deallocate(index);
    };

    using smart_reallocate_func_t = BlockReallocationGuard<decltype(alloc), decltype(dealloc)>;

    auto set_control = [](std::vector<std::unique_ptr<smart_reallocate_func_t>> & ctrl, const bool control)
    {
        std::ranges::for_each(ctrl, [&](const std::unique_ptr<smart_reallocate_func_t> & relc) {
            relc->control_ = control;
        });
    };

    auto register_into_list = [&](const std::vector < uint64_t > & list, const uint8_t type)->
    std::vector<std::unique_ptr<smart_reallocate_func_t>>
    {
        std::vector<std::unique_ptr<smart_reallocate_func_t>> ret;
        std::ranges::for_each(list, [&](const uint64_t blk) {
            ret.emplace_back(std::make_unique<smart_reallocate_func_t>(alloc, dealloc, blk, true, type));
        });

        return ret;
    };

    auto allocate_automatically = [&](std::vector<std::unique_ptr<smart_reallocate_func_t>> & list, const uint8_t type)->void
    {
        std::ranges::for_each(list, [&](std::unique_ptr<smart_reallocate_func_t> & relc) {
            if (relc == nullptr) {
                relc = std::make_unique<smart_reallocate_func_t>(alloc, dealloc, type);
            }
        });
    };

    auto make_return = [](const std::vector<std::unique_ptr<smart_reallocate_func_t>> & lv)->std::vector<std::pair<uint64_t, bool>>
    {
        std::vector<std::pair<uint64_t, bool>> ret;
        ret.reserve(lv.size());
        std::ranges::for_each(lv, [&](const std::unique_ptr<smart_reallocate_func_t> & blk) {
            ret.emplace_back(blk->block_index_, blk->allocated_by_smart_);
        });
        return ret;
    };

    auto [level1_vec, level2_vec, level3_vec] = linearize_all_blocks();

    std::vector<std::unique_ptr<smart_reallocate_func_t>> level1 = register_into_list(level1_vec, BlockType::PointerBlock);
    std::vector<std::unique_ptr<smart_reallocate_func_t>> level2 = register_into_list(level2_vec, BlockType::PointerBlock);
    std::vector<std::unique_ptr<smart_reallocate_func_t>> level3 = register_into_list(level3_vec, BlockType::StorageBlock);

    level1.resize(descriptor.level1_pointers);
    level2.resize(descriptor.level2_pointers);
    level3.resize(descriptor.level3_pointers);

    allocate_automatically(level1, BlockType::PointerBlock);
    allocate_automatically(level2, BlockType::PointerBlock);
    allocate_automatically(level3, BlockType::StorageBlock);

    set_control(level1, false);
    set_control(level2, false);
    set_control(level3, false);

    const std::vector<std::pair<uint64_t, bool>>
        level1_ret = make_return(level1),
        level2_ret = make_return(level2),
        level3_ret = make_return(level3);

    return { .level1_pointers = level1_ret, .level2_pointers = level2_ret, .level3_pointers = level3_ret };
}

void cfs::InodeData::commit_from_linearized_block(AllocationMap descriptor)
{
    auto record_from_lower_to_upper = [&](
        std::vector<std::pair<uint64_t, bool>> & upper,
        const std::vector<std::pair<uint64_t, bool>> & lower)
    {
        std::vector<uint64_t> block_data; // upper level block data
        block_data.reserve(block_size_ / sizeof(uint64_t));
        uint64_t block_offset = 0; // upper level offset
        bool found_allocator = false;

        auto save = [&]
        {
            const auto parent_blk = upper[block_offset].first;
            if (found_allocator)
            {
                // A pointer block allocated by this reallocation has no snapshots referencing it,
                // so it can be filled in place. Copy-on-write is only needed for existing blocks.
                const bool parent_is_fresh = upper[block_offset].second;
                uint64_t new_parent = parent_blk;
                if (!parent_is_fresh) {
                    new_parent = copy_on_write(parent_blk, true);
                    if (new_parent != parent_blk) {
                        block_attribute_->set<BlockTypeField>(new_parent, BlockType::PointerBlock);
                        upper[block_offset].second = true;
                        upper[block_offset].first = new_parent;
                    }
                }
                {
                    const auto parent_blk_lock = lock_page(new_parent, true);
                    std::memcpy(parent_blk_lock->mutable_data(), block_data.data(), block_data.size() * sizeof(uint64_t));
                }
                if (new_parent != parent_blk)
                {
                    if (block_attribute_->get<BlockStatusField>(parent_blk) == BlockStatus::Available) {
                        block_attribute_->set<BlockTypeField>(parent_blk, BlockType::CowRedundancy); // mark the old one as freeable CoW redundancy
                    }
                }
            }

            block_data.clear();
            found_allocator = false;
            block_offset++;
        };

        std::ranges::for_each(lower, [&](const std::pair<uint64_t, bool> & relc)
        {
            block_data.push_back(relc.first);
            if (relc.second) found_allocator = true;

            // block data full
            if (block_data.size() == (block_size_ / sizeof(uint64_t))) {
                save();
            }
        });

        if (!block_data.empty()) {
            save();
        }
    };

    record_from_lower_to_upper(descriptor.level2_pointers, descriptor.level3_pointers);
    record_from_lower_to_upper(descriptor.level1_pointers, descriptor.level2_pointers);

    // record level 1 -> inode
    {
        int offset = 0;
        std::ranges::for_each(descriptor.level1_pointers, [&](const std::pair<uint64_t, bool> & relc) {
            this->level1_indexes[offset++] = relc.first;
        });
        if (!descriptor.level1_pointers.empty()) {
            mark_inode_dirty();
        }
    }
}

void cfs::InodeData::resize_unblocked(const uint64_t new_size, const bool zero_growth)
{
    const uint64_t old_size = metadata->st_size;
    if (new_size == old_size) return;
    auto blocks = reallocate_linearized_block_by_descriptor(size_to_linearized_block_descriptor(new_size));
    if (zero_growth && new_size > old_size) {
        // Only the first page can be shared with a snapshot. Fresh allocations
        // can contain reclaimed data, so clear them before publishing the tree.
        for (uint64_t i = old_size / block_size_; i < blocks.level3_pointers.size(); ++i) {
            auto & [index, fresh] = blocks.level3_pointers[i];
            const auto start = fresh ? 0 : old_size % block_size_;
            if (!fresh) {
                index = copy_on_write(index);
                fresh = true;
            }
            const auto page = lock_page(index);
            std::memset(page->mutable_data() + start, 0, block_size_ - start);
        }
    }
    commit_from_linearized_block(std::move(blocks));
    this->metadata->st_size = static_cast<decltype(this->metadata->st_size)>(new_size);
    mark_inode_dirty();
}

cfs::InodeData::InodeData(
    const uint64_t index,
    Volume *parent_fs_governor,
    BlockAllocator *block_manager,
    Journal *journal,
    BlockAttributeTable *block_attribute)
:
    inode_effective_lock_(parent_fs_governor->lock(index + parent_fs_governor->static_info_.data_table_start)),
    parent_fs_governor_(parent_fs_governor),
    block_manager_(block_manager),
    journal_(journal),
    block_attribute_(block_attribute),
    block_size_(parent_fs_governor->static_info_.block_size),
    block_index_(index)
{
    const BlockAttribute attr = block_attribute_->get(block_index_);
    if (!attr.checksum_sealed) {
        inode_checksum_unsealed_ = true;
    } else {
        const uint32_t actual = utils::arithmetic::hash22(
            reinterpret_cast<const uint8_t *>(inode_effective_lock_.data()), inode_effective_lock_.size());
        if (attr.block_checksum != actual) {
            parent_fs_governor_->report_silent_corruption(block_index_, attr.block_checksum, actual);
        }
    }
    // Inode metadata is edited through this view rather than through
    // mutable_data(). Capture its original bytes now, before any caller can
    // change it, so a failed operation can restore the whole inode block.
    parent_fs_governor_->prepare_block_mutation(
        index + parent_fs_governor->static_info_.data_table_start);
    convert(const_cast<char *>(inode_effective_lock_.data()), parent_fs_governor->static_info_.block_size);
    before_.resize(inode_effective_lock_.size());
    std::memcpy(before_.data(), inode_effective_lock_.data(), inode_effective_lock_.size());
}

cfs::InodeData::~InodeData()
{
    const bool changed = std::memcmp(before_.data(), inode_effective_lock_.data(), inode_effective_lock_.size()) != 0;
    if (changed || inode_checksum_unsealed_) {
        block_attribute_->set<BlockChecksumField>(block_index_,
            utils::arithmetic::hash22(reinterpret_cast<const uint8_t *>(inode_effective_lock_.data()), inode_effective_lock_.size())
        );
    }
}

uint64_t cfs::InodeData::read(char * data, uint64_t size, const uint64_t offset)
{
    if (size == 0 || this->metadata->st_size == 0) return 0;
    if (this->metadata->st_size <= offset) return 0;
    if (offset > UINT64_MAX - size) size = this->metadata->st_size - offset;
    if (this->metadata->st_size < (offset + size)) {
        size = this->metadata->st_size - offset; // resize when short read
    }

    const auto [level1, level2, level3] = linearize_all_blocks();
    const auto skipped_blocks = offset / block_size_;
    const auto skipped_bytes = offset % block_size_;
    const auto bytes_to_read_in_the_first_block = std::min(size, block_size_ - skipped_bytes);
    const auto bytes_to_read_in_the_following_blocks = size - bytes_to_read_in_the_first_block;
    const auto adjacent_full_blocks = bytes_to_read_in_the_following_blocks / block_size_;
    const auto bytes_to_read_in_the_last_block = bytes_to_read_in_the_following_blocks % block_size_;
    uint64_t global_read_offset = 0;
    auto copy_to_buffer = [&](const void * ptr, const uint64_t r_size)
    {
        std::memcpy(data + global_read_offset, ptr, r_size);
        global_read_offset += r_size;
    };

    // read first page
    {
        const auto lock1 = lock_page(level3[skipped_blocks]);
        copy_to_buffer(lock1->data() + skipped_bytes, bytes_to_read_in_the_first_block);
    }

    // read continuous
    for (uint64_t i = 1; i <= adjacent_full_blocks; i++) {
        const auto lock = lock_page(level3[skipped_blocks + i]);
        copy_to_buffer(lock->data(), block_size_);
    }

    // read tail
    if (bytes_to_read_in_the_last_block != 0) {
        const auto lock = lock_page(level3[skipped_blocks + adjacent_full_blocks + 1]);
        copy_to_buffer(lock->data(), bytes_to_read_in_the_last_block);
    }

    return global_read_offset;
}

uint64_t cfs::InodeData::write_unblocked(const char *data, const uint64_t size, const uint64_t offset, const bool hole_write)
{
    if (size == 0) return 0;
    constexpr auto max_size = static_cast<uint64_t>(std::numeric_limits<off_t>::max());
    if (offset > max_size || size > max_size - offset) {
        throw error::no_more_free_spaces("Write exceeds maximum file size");
    }
    if (this->metadata->st_size < (size + offset)) {
        const auto old_ = this->metadata->st_size;
        resize_unblocked(size + offset, false); // The write and its hole fill cover all new bytes.
        // check how much need to we append
        if (offset > old_) {
            // we have holes
            const uint64_t hole_size = offset - old_; // skipped and not written size
            const uint64_t hole_offset = old_; // starts from old end
            write_unblocked(nullptr, hole_size, hole_offset, true);
        }
    }

    const auto [level1, level2, level3] = linearize_all_blocks();
    AllocationMap allocation_descriptor;
    tsl::hopscotch_map<uint64_t, uint64_t> relink_map;
    const auto skipped_blocks = offset / block_size_;
    const auto skipped_bytes = offset % block_size_;
    const auto bytes_to_write_in_the_first_block = std::min(size, block_size_ - skipped_bytes);
    const auto bytes_to_write_in_the_following_blocks = size - bytes_to_write_in_the_first_block;
    const auto adjacent_full_blocks = bytes_to_write_in_the_following_blocks / block_size_;
    const auto bytes_to_write_in_the_last_block = bytes_to_write_in_the_following_blocks % block_size_;
    uint64_t global_write_offset = 0;
    auto copy_to_buffer = [&](void * ptr, const uint64_t r_size)
    {
        if (hole_write) {
            std::memset(ptr, 0, r_size);
        } else {
            std::memcpy(ptr, data + global_write_offset, r_size);
        }
        global_write_offset += r_size;
    };

    auto cow_write = [&](const uint64_t index, const uint64_t w_size, const uint64_t w_off)
    {
        const auto new_blk = copy_on_write(index);
        if (new_blk != index) {
            // relink
            relink_map.emplace(index, new_blk);
        }

        const auto lock = lock_page(new_blk);
        copy_to_buffer(lock->mutable_data() + w_off, w_size);
        if (new_blk != index)
        {
            if (block_attribute_->get<BlockStatusField>(index) == BlockStatus::Available) {
                block_attribute_->set<BlockTypeField>(index, BlockType::CowRedundancy); // mark the old one as freeable CoW redundancy
            }
        }
    };

    auto init_alloc_map_from_vec = [&](const std::vector<uint64_t> & list,
        decltype(AllocationMap::level1_pointers) & pointer_list)
    {
        std::ranges::for_each(list, [&](const uint64_t ptr) {
            pointer_list.emplace_back(ptr, false);
        });
    };

    // init allocation map
    init_alloc_map_from_vec(level1, allocation_descriptor.level1_pointers);
    init_alloc_map_from_vec(level2, allocation_descriptor.level2_pointers);
    init_alloc_map_from_vec(level3, allocation_descriptor.level3_pointers);

    // write first page
    {
        const auto target_blk = level3[skipped_blocks];
        cow_write(target_blk, bytes_to_write_in_the_first_block, skipped_bytes);
    }

    // write continuous
    for (uint64_t i = 1; i <= adjacent_full_blocks; i++) {
        const auto target_blk = level3[skipped_blocks + i];
        cow_write(target_blk, block_size_, 0);
    }

    // write tail
    if (bytes_to_write_in_the_last_block != 0) {
        const auto target_blk = level3[skipped_blocks + adjacent_full_blocks + 1];
        cow_write(target_blk, bytes_to_write_in_the_last_block, 0);
    }

    if (!relink_map.empty())
    {
        // decltype(allocation_descriptor.level3_pointers) level3_pointers = allocation_descriptor.level3_pointers;

        // relink all level 3 blocks
        std::ranges::for_each(allocation_descriptor.level3_pointers, [&](std::pair <uint64_t, bool> & ptr)
        {
            if (const auto it = relink_map.find(ptr.first); it != relink_map.end()) {
                ptr.first = it->second; // replace parent
                ptr.second = true; // mark as reallocated
            }
        });

        // commit changes
        commit_from_linearized_block(allocation_descriptor);
    }

    return global_write_offset;
}

void cfs::InodeData::resize(const uint64_t new_size)
{
    resize_unblocked(new_size, true);
}

void cfs::InodeData::chdev(const dev_t dev)
{
    this->metadata->st_dev = dev;
    mark_inode_dirty();
}

void cfs::InodeData::chrdev(const dev_t dev)
{
    this->metadata->st_rdev = dev;
    mark_inode_dirty();
}

void cfs::InodeData::chmod(const mode_t mode)
{
    this->metadata->st_mode = mode;
    mark_inode_dirty();
}

void cfs::InodeData::chown(const uid_t uid, const gid_t gid)
{
    this->metadata->st_uid = uid;
    this->metadata->st_gid = gid;
    mark_inode_dirty();
}

void cfs::InodeData::set_atime(const timespec st_atim)
{
    this->metadata->st_atim = st_atim;
    mark_inode_dirty();
}

void cfs::InodeData::set_ctime(const timespec st_ctim)
{
    this->metadata->st_ctim = st_ctim;
    mark_inode_dirty();
}

void cfs::InodeData::set_mtime(const timespec st_mtim)
{
    this->metadata->st_mtim = st_mtim;
    mark_inode_dirty();
}

std::vector<uint64_t> cfs::InodeData::referenced_blocks()
{
    const auto [level1, level2, level3] = linearize_all_blocks();
    std::vector<uint64_t> blocks;
    blocks.reserve(1 + level1.size() + level2.size() + level3.size());
    blocks.push_back(block_index_);
    blocks.insert(blocks.end(), level1.begin(), level1.end());
    blocks.insert(blocks.end(), level2.begin(), level2.end());
    blocks.insert(blocks.end(), level3.begin(), level3.end());
    return blocks;
}

cfs::stat cfs::InodeData::get_stat()
{
    return *metadata;
}
}
