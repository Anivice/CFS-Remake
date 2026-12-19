#include "format.h"
#include "cfs_format.h"
#include "mapped_file.h"
#include "mmap_volume.h"
#include "volume.h"
#include "journal.h"
#include "block_bitmap.h"
#include "block_attribute_table.h"
#include "utils.h"
#include "error.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <map>
#include <vector>


namespace solver
{
    namespace arith = cfs::utils::arithmetic;
    uint64_t solve(const uint64_t total, const uint64_t bsize, const uint64_t journal)
    {
        const uint64_t available_blocks = total - journal;
        const uint64_t bits_per_block = bsize << 3;  // bsize*8
        const uint64_t attributes_per_block = bsize >> 2;  // bsize/4

        // total blocks implied by data block number
        auto f_all_blocks = [&](const uint64_t data_blocks)->uint64_t {
            return 2 * arith::count_cell_with_cell_size(bits_per_block, data_blocks)
                + arith::count_cell_with_cell_size(attributes_per_block, data_blocks)
                + data_blocks;
        };

        auto lower_bound_f_ge = [&f_all_blocks](const uint64_t T, uint64_t hi)->uint64_t
        {
            uint64_t lo = 0;
            while (lo < hi)
            {
                const uint64_t mid = lo + (hi - lo) / 2;
                const uint64_t all = f_all_blocks(mid);
                if (all > T || lo == mid) break;
                lo = mid;
            }
            return lo;
        };

        const uint64_t ub = available_blocks;
        const uint64_t lo = lower_bound_f_ge(available_blocks, ub);
        return lo;
    }

}

static bool is_2_power_of(unsigned long long x)
{
    for (unsigned long long i = 1; i <= sizeof(x) * 8; i++)
    {
        if (x & 0x01)
        {
            x >>= 1;
            return !x;
        }

        x >>= 1;
    }

    return false;
}

#define gen_info(a, b) region_gen(a, b), blk_gen(a, b)

void cfs::cat_header(const Superblock & head)
{
    auto region_gen = [](const uint64_t start, const uint64_t end) {
        return "[" + std::to_string(start) + ", " + std::to_string(end) + ")";
    };

    auto blk_gen = [](const uint64_t start, const uint64_t end) {
        return std::to_string(end - start) + " block" + (end - start > 1 ? "s" : "");
    };

    std::vector < std::vector < std::string > > lines;
    std::vector<std::pair < std::string, int > > title = { { "Entry", 3 }, { "Region", 2 }, { "Block count", 2 } };
    auto printLine = [&](const std::string & name, const std::string & line, const std::string & line2) {
        lines.emplace_back(std::vector {name, line, line2});
    };

    printLine("Block size", std::to_string(head.static_info.block_size), "/");
    printLine("Addressable region", gen_info(0, head.static_info.blocks));
    printLine("FILE SYSTEM HEAD", gen_info(0, cfs_header_copies_per_side));
    printLine("DATA REGION BITMAP", gen_info(head.static_info.data_bitmap_start, head.static_info.data_bitmap_end));
    printLine("DATA BITMAP BACKUP", gen_info(head.static_info.data_bitmap_backup_start, head.static_info.data_bitmap_backup_end));
    printLine("DATA BLOCK ATTRIBUTE", gen_info(head.static_info.data_block_attribute_table_start, head.static_info.data_block_attribute_table_end));
    printLine("DATA BLOCK", gen_info(head.static_info.data_table_start, head.static_info.data_table_end));
    printLine("JOURNAL REGION", gen_info(head.static_info.journal_start, head.static_info.journal_end));
    printLine("FILE SYSTEM HEAD BACKUP", gen_info(head.static_info.blocks - cfs_header_copies_per_side, head.static_info.blocks));
    cfs::utils::print_table(title, lines, "Disk Overview");
}

/// Make a superblock
/// @param file_size Total disk size
/// @param block_size Block size
/// @param label FS label
/// @return header
/// @throws cfs::error::invalid_argument
[[nodiscard]] static
cfs::Superblock make_head(const uint64_t file_size, const uint64_t block_size, const std::string & label)
{
    using namespace cfs;
    Superblock head{};
    head.magic = cfs_magic_number;
    head.format_version = cfs_disk_format_version;
    head.header_size = cfs_header_size;
    head.generation = 0;

    // ────── basic sanity checks ──────
    if (constexpr int SECTOR_SIZE = 512;
        !(block_size >= SECTOR_SIZE && block_size % SECTOR_SIZE == 0 && is_2_power_of(block_size / SECTOR_SIZE)))
    {
        throw error::invalid_argument("Block size not aligned");
    }

    head.static_info.block_size        = block_size;
    head.static_info.blocks            = file_size / block_size;
    std::strncpy(head.static_info.label, label.c_str(), sizeof(head.static_info.label));
    if (head.static_info.blocks <= cfs_header_copies) {
        throw error::invalid_argument("Not enough space");
    }
    const uint64_t body_size           = head.static_info.blocks - cfs_header_copies; // four head and four tail copies
    // The redo log has to hold every dirty home block of one transaction
    // (indexes plus full images), so keep a bounded but useful 20% region.
    const uint64_t journaling_section_size = std::max<uint64_t>(body_size / 5, 64);
    if (body_size <= journaling_section_size) {
        throw error::invalid_argument("Not enough space");
    }
    const uint64_t data_blocks = solver::solve(body_size, block_size, journaling_section_size);
    if (data_blocks == UINT64_MAX) throw cfs::error::invalid_argument("Disk too small");

    // ────── compute bitmap & attribute sizes with correct precedence ──────
    const uint64_t bytes_per_block = block_size;
    const uint64_t bits_per_block  = bytes_per_block * 8ULL;

    const uint64_t data_block_bitmap = utils::arithmetic::count_cell_with_cell_size(bits_per_block, data_blocks);
    const uint64_t data_block_attribute_region = utils::arithmetic::count_cell_with_cell_size(bytes_per_block, data_blocks * 4ULL);

    // ────── carve the regions ──────
    uint64_t block_offset = cfs_header_copies_per_side; // four head and four tail header copies

    head.static_info.data_bitmap_start = block_offset;
    head.static_info.data_bitmap_end   = block_offset + data_block_bitmap;
    block_offset += data_block_bitmap;

    head.static_info.data_bitmap_backup_start = block_offset;
    head.static_info.data_bitmap_backup_end   = block_offset + data_block_bitmap;
    block_offset += data_block_bitmap;

    head.static_info.data_block_attribute_table_start = block_offset;
    head.static_info.data_block_attribute_table_end   = block_offset + data_block_attribute_region;
    block_offset += data_block_attribute_region;

    head.static_info.data_table_start = block_offset;
    head.static_info.data_table_end   = block_offset + data_blocks;
    block_offset += data_blocks;

    head.static_info.journal_start = block_offset;
    head.static_info.journal_end   = head.static_info.blocks - cfs_header_copies_per_side;

    // ────── checksum ──────
    head.runtime_info.last_allocated_block = 0;
    head.runtime_info.root_inode_pointer = 0;

    seal_superblock(head);
    cat_header(head);
    return head;
}

#undef gen_info

void cfs::make_cfs(const std::string &path_to_block_file, const uint64_t block_size, const std::string & label)
{
    namespace fs = std::filesystem;
    io::MappedFile file(path_to_block_file);
    assert_throw(file.size() >= cfs_minimum_size, "Disk too small");
    ilog("Creating a Cow File System, path=", path_to_block_file, ", size=", file.size(), "\n");

    ilog("Calculating CFS info...\n");
    Superblock head = make_head(file.size(), block_size, label);
    ilog("Calculating CFS info done.\n");

    ilog("Discarding blocks...\n");
    ilog("Using mmap + memset, size=",
        cfs::utils::value_to_size(head.static_info.block_size * head.static_info.data_bitmap_backup_end
        + head.static_info.block_size * 2), "\n");

    auto zero_out = [&](const uint64_t start, const uint64_t end) {
        std::memset(file.data() + start * head.static_info.block_size, 0, (end - start) * head.static_info.block_size);
    };
    zero_out(0, head.static_info.data_bitmap_backup_end);
    zero_out(head.static_info.journal_start, head.static_info.journal_start + 1);
    zero_out(head.static_info.journal_end - 1, head.static_info.journal_end);
    zero_out(head.static_info.blocks - cfs_header_copies_per_side, head.static_info.blocks);
    ilog("Discarding finished\n");

    ilog("Writing header copies to file...");
    for (uint64_t i = 0; i < cfs_header_copies_per_side; ++i) {
        std::memcpy(file.data() + i * head.static_info.block_size, &head, sizeof(head));
        std::memcpy(file.data() + (head.static_info.blocks - cfs_header_copies_per_side + i)
                * head.static_info.block_size, &head, sizeof(head));
    }
    ilog("done.\n");

    // The formatter writes the raw image before a Volume exists, so it must
    // explicitly persist the ranges it changed. Runtime writes go through
    // Volume's dirty tracking instead.
    file.sync(0, head.static_info.data_bitmap_backup_end * head.static_info.block_size);
    file.sync(head.static_info.journal_start * head.static_info.block_size,
              head.static_info.block_size);
    file.sync((head.static_info.journal_end - 1) * head.static_info.block_size,
              head.static_info.block_size);
    file.sync((head.static_info.blocks - cfs_header_copies_per_side) * head.static_info.block_size,
              cfs_header_copies_per_side * head.static_info.block_size);
    file.close();

    ilog("Set up root and bitmap..");
    cfs::MmapVolume disk_file(path_to_block_file);
    cfs::Journal journal(&disk_file);
    cfs::MirroredBlockBitmap raid1_bitmap(&disk_file, &journal);
    cfs::BlockAttributeTable attribute(&disk_file, &journal);
    raid1_bitmap.set_bit(0, true);
    const auto root = disk_file.lock(head.static_info.data_table_start);
    const auto now = utils::get_timespec();
    stat root_stat = {
        .st_dev = 0,
        .st_ino = 0,
        .st_mode = S_IFDIR | 0755,
        .st_nlink = 1,
        .st_uid = getuid(),
        .st_gid = getgid(),
        .st_rdev = 0,
        .st_size = 0,
        .st_blksize = static_cast<decltype(root_stat.st_blksize)>(head.static_info.block_size),
        .st_blocks = 0,
        .st_atim = now,
        .st_mtim = now,
        .st_ctim = now,
    };
    std::memcpy(root.mutable_data(), &root_stat, sizeof(root_stat));
    attribute.clear(0,
    {
        .block_status = BlockStatus::Available,
        .block_type = BlockType::IndexNode,
        .allocation_oom_scan_per_refresh_count = 0,
        .block_checksum = utils::arithmetic::hash22(reinterpret_cast<const uint8_t *>(root.data()), root.size()),
    });
    ilog("done.\n");
    ilog("CFS format complete\n");
    ilog("Sync data...\n");
}
