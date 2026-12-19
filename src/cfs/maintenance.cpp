#include "maintenance.h"

#include "filesystem.h"
#include "inode.h"

#include <cerrno>
#include <cstring>

namespace cfs
{
    namespace
    {
        inline void set_bit(std::vector<std::uint8_t> & bits, const std::uint64_t index)
        {
            bits[index >> 3] |= static_cast<std::uint8_t>(1u << (index & 7u));
        }

        inline bool get_bit(const std::vector<std::uint8_t> & bits, const std::uint64_t index)
        {
            return (bits[index >> 3] >> (index & 7u)) & 1u;
        }
    }

    SnapshotMaintenance::Analysis SnapshotMaintenance::analyze()
    {
        Analysis analysis;
        const auto & info = fs_.cfs_basic_filesystem_->static_info_;
        const std::uint64_t map_size = info.data_table_end - info.data_table_start;
        const std::uint64_t map_bytes = (info.data_bitmap_end - info.data_bitmap_start) * info.block_size;

        analysis.active.assign(map_bytes, 0);
        analysis.snapshot_union.assign(map_bytes, 0);
        analysis.snapshot_roots.assign(map_size, 0);

        auto root = fs_.make_root_inode();
        root.collect_reachable_unblocked(analysis.active);

        const auto entries = root.ls();
        for (const auto & [name, pointer] : entries) {
            (void)name;
            if (fs_.block_attribute_.get<BlockStatusField>(pointer) != BlockStatus::SnapshotEntryPoint) {
                continue;
            }
            if (pointer >= map_size) {
                continue;
            }

            ++analysis.snapshot_count;
            analysis.snapshot_roots[pointer] = 1;
            Directory snapshot(pointer,
                fs_.cfs_basic_filesystem_.get(),
                &fs_.block_manager_,
                &fs_.journaling_,
                &fs_.block_attribute_,
                &root);
            const std::uint64_t bitmap_start = snapshot.dentry_start_ - map_bytes;
            std::vector<std::uint8_t> bitmap(map_bytes, 0);
            snapshot.referenced_inode_->read(reinterpret_cast<char *>(bitmap.data()), map_bytes, bitmap_start);
            for (std::uint64_t i = 0; i < map_bytes; ++i) {
                analysis.snapshot_union[i] |= bitmap[i];
            }
        }

        return analysis;
    }

    MaintenanceReport SnapshotMaintenance::check()
    {
        const auto analysis = analyze();
        const auto & info = fs_.cfs_basic_filesystem_->static_info_;
        const std::uint64_t map_size = info.data_table_end - info.data_table_start;
        MaintenanceReport report;
        report.data_blocks = map_size;

        for (std::uint64_t i = 0; i < map_size; ++i) {
            const bool allocated = fs_.block_manager_.is_allocated(i);
            const bool reachable = get_bit(analysis.active, i) || get_bit(analysis.snapshot_union, i);
            const auto attr = fs_.block_attribute_.get(i);
            const auto expected_status = analysis.snapshot_roots[i]
                ? BlockStatus::SnapshotEntryPoint
                : get_bit(analysis.snapshot_union, i) ? BlockStatus::SnapshotBlock : BlockStatus::Available;

            report.allocated_blocks += allocated ? 1u : 0u;
            report.reachable_blocks += reachable ? 1u : 0u;
            report.unreferenced_blocks += (allocated && !reachable) ? 1u : 0u;
            report.missing_allocations += (!allocated && reachable) ? 1u : 0u;
            report.status_mismatches += attr.block_status != expected_status ? 1u : 0u;
        }
        return report;
    }

    MaintenanceReport SnapshotMaintenance::repair()
    {
        const auto analysis = analyze();
        const auto & info = fs_.cfs_basic_filesystem_->static_info_;
        const std::uint64_t map_size = info.data_table_end - info.data_table_start;
        MaintenanceReport report;
        report.data_blocks = map_size;

        for (std::uint64_t i = 0; i < map_size; ++i) {
            const bool allocated = fs_.block_manager_.is_allocated(i);
            const bool reachable = get_bit(analysis.active, i) || get_bit(analysis.snapshot_union, i);

            if (reachable && !allocated) {
                fs_.mirrored_bitmap_.set_bit(i, true);
                ++report.missing_allocations;
                ++report.repaired_blocks;
            } else if (!reachable && allocated) {
                fs_.mirrored_bitmap_.set_bit(i, false);
                ++report.unreferenced_blocks;
                ++report.repaired_blocks;
            }

            const auto expected_status = analysis.snapshot_roots[i]
                ? BlockStatus::SnapshotEntryPoint
                : get_bit(analysis.snapshot_union, i) ? BlockStatus::SnapshotBlock : BlockStatus::Available;
            const auto attr = fs_.block_attribute_.get(i);
            if (attr.block_status != expected_status) {
                fs_.block_attribute_.set<BlockStatusField>(i, expected_status);
                ++report.status_mismatches;
                ++report.repaired_blocks;
            }
        }

        std::uint64_t non_cow_blocks = 0;
        for (std::uint64_t i = 0; i < map_size; ++i) {
            const auto attr = fs_.block_attribute_.get(i);
            if (fs_.block_manager_.is_allocated(i)) {
                report.allocated_blocks += 1;
                if (attr.block_type != BlockType::CowRedundancy) ++non_cow_blocks;
            }
            if (get_bit(analysis.active, i) || get_bit(analysis.snapshot_union, i)) {
                ++report.reachable_blocks;
            }
        }
        fs_.cfs_basic_filesystem_->header.set_info<AllocatedNonCowBlocksField>(non_cow_blocks);
        fs_.cfs_basic_filesystem_->sync();
        return report;
    }

    int SnapshotMaintenance::delete_snapshot(const std::string & name)
    {
        {
            auto root = fs_.make_root_inode();
            const auto entries = root.ls();
            const auto target = entries.find(name);
            if (target == entries.end()) return -ENOENT;
            if (fs_.block_attribute_.get<BlockStatusField>(target->second) != BlockStatus::SnapshotEntryPoint) {
                return -EINVAL;
            }
            root.delete_snapshot(name);
        }
        static_cast<void>(repair());
        return 0;
    }
}
