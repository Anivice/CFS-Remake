#include "maintenance.h"

#include "filesystem.h"
#include "inode.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <vector>

namespace cfs
{
    namespace
    {
        inline void set_bit(std::vector<std::uint8_t> & bits, const std::uint64_t index)
        {
            if ((index >> 3) >= bits.size()) return;
            bits[index >> 3] |= static_cast<std::uint8_t>(1u << (index & 7u));
        }

        inline bool get_bit(const std::vector<std::uint8_t> & bits, const std::uint64_t index)
        {
            if ((index >> 3) >= bits.size()) return false;
            return (bits[index >> 3] >> (index & 7u)) & 1u;
        }
    }

    SnapshotMaintenance::Analysis SnapshotMaintenance::analyze(const bool strict_ownership)
    {
        Analysis analysis;
        const auto & info = fs_.cfs_basic_filesystem_->static_info_;
        const std::uint64_t map_size = info.data_table_end - info.data_table_start;
        const std::uint64_t map_bytes = (info.data_bitmap_end - info.data_bitmap_start) * info.block_size;

        analysis.active.assign(map_bytes, 0);
        analysis.snapshot_union.assign(map_bytes, 0);
        analysis.snapshot_roots.assign(map_size, 0);

        auto root = fs_.make_root_inode();
        root->collect_reachable_unblocked(analysis.active);

        // The inactive superblock bank is a fallback only if every block in
        // its tree is still retained. Mark those roots as part of the
        // protected active generation before any destructive pass.
        const std::uint64_t current_root =
            fs_.cfs_basic_filesystem_->header.get_info<RootInodePointerField>();
        for (const std::uint64_t pointer : fs_.cfs_basic_filesystem_->retained_root_pointers()) {
            if (pointer >= map_size || pointer == current_root) continue;
            Directory fallback(pointer,
                fs_.cfs_basic_filesystem_.get(),
                &fs_.block_manager_,
                &fs_.journaling_,
                &fs_.block_attribute_,
                nullptr);
            fallback.collect_reachable_unblocked(analysis.active);
        }

        const auto entries = root->ls();
        for (const auto & [name, pointer] : entries) {
            (void)name;
            if (pointer >= map_size) {
                continue;
            }
            if (fs_.block_attribute_.get<BlockStatusField>(pointer) != BlockStatus::SnapshotEntryPoint) {
                continue;
            }

            ++analysis.snapshot_count;
            analysis.snapshot_roots[pointer] = 1;
            Directory snapshot(pointer,
                fs_.cfs_basic_filesystem_.get(),
                &fs_.block_manager_,
                &fs_.journaling_,
                &fs_.block_attribute_,
                root.get());
            const auto bitmap = snapshot.read_snapshot_bitmap(map_bytes);

            // The bitmap is checksummed, but that only proves the bytes are
            // intact. Independently walk the snapshot tree and require the
            // stored ownership set to equal actual reachability.
            std::vector<std::uint8_t> derived(map_bytes, 0);
            snapshot.collect_reachable_unblocked(derived);
            if (derived != bitmap) {
                ++analysis.snapshot_bitmap_mismatches;
                if (strict_ownership) {
                    throw error::snapshot_ownership_mismatch(
                        "snapshot ", name, " ownership bitmap disagrees with its reachable tree");
                }
            }
            for (std::uint64_t i = 0; i < map_bytes; ++i) {
                analysis.snapshot_union[i] |= bitmap[i];
            }
        }

        return analysis;
    }

    MaintenanceReport SnapshotMaintenance::check()
    {
        const auto analysis = analyze(false);
        const auto & info = fs_.cfs_basic_filesystem_->static_info_;
        const std::uint64_t map_size = info.data_table_end - info.data_table_start;
        MaintenanceReport report;
        report.data_blocks = map_size;
        report.snapshot_bitmap_mismatches = analysis.snapshot_bitmap_mismatches;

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
        // Never turn uncertain ownership into destructive allocation edits.
        // A mismatch throws before any bitmap or attribute is touched.
        const auto analysis = analyze(true);
        const auto & info = fs_.cfs_basic_filesystem_->static_info_;
        const std::uint64_t map_size = info.data_table_end - info.data_table_start;
        MaintenanceReport report;
        report.data_blocks = map_size;

        const std::uint64_t capacity = fs_.journaling_.maximum_dirty_blocks();
        const bool needs_metadata_change = [&] {
            for (std::uint64_t i = 0; i < map_size; ++i) {
                const bool allocated = fs_.block_manager_.is_allocated(i);
                const bool reachable = get_bit(analysis.active, i) || get_bit(analysis.snapshot_union, i);
                const auto expected_status = analysis.snapshot_roots[i]
                    ? BlockStatus::SnapshotEntryPoint
                    : get_bit(analysis.snapshot_union, i) ? BlockStatus::SnapshotBlock : BlockStatus::Available;
                if ((reachable != allocated)
                    || fs_.block_attribute_.get<BlockStatusField>(i) != expected_status) return true;
            }
            return false;
        }();
        if (needs_metadata_change && capacity < 4) {
            throw error::journal_capacity_exceeded("journal too small for an atomic repair batch");
        }
        const std::uint64_t batch = capacity < 4 ? 1
            : std::max<std::uint64_t>(1, std::min<std::uint64_t>(64, capacity / 4));

        std::uint64_t offset = 0;
        while (offset < map_size) {
            const std::uint64_t end = std::min(map_size, offset + batch);
            bool has_changes = false;
            for (std::uint64_t i = offset; i < end && !has_changes; ++i) {
                const bool allocated = fs_.block_manager_.is_allocated(i);
                const bool reachable = get_bit(analysis.active, i) || get_bit(analysis.snapshot_union, i);
                const auto expected_status = analysis.snapshot_roots[i]
                    ? BlockStatus::SnapshotEntryPoint
                    : get_bit(analysis.snapshot_union, i) ? BlockStatus::SnapshotBlock : BlockStatus::Available;
                has_changes = (reachable != allocated)
                    || fs_.block_attribute_.get<BlockStatusField>(i) != expected_status;
            }
            if (!has_changes) {
                offset = end;
                continue;
            }
            auto transaction = fs_.volume().begin_transaction();
            bool touched_batch = false;
            for (std::uint64_t i = offset; i < end; ++i) {
                const bool allocated = fs_.block_manager_.is_allocated(i);
                const bool reachable = get_bit(analysis.active, i) || get_bit(analysis.snapshot_union, i);
                if (reachable && !allocated) {
                    fs_.mirrored_bitmap_.set_bit(i, true);
                    ++report.missing_allocations;
                    ++report.repaired_blocks;
                    touched_batch = true;
                } else if (!reachable && allocated) {
                    fs_.mirrored_bitmap_.set_bit(i, false);
                    ++report.unreferenced_blocks;
                    ++report.repaired_blocks;
                    touched_batch = true;
                }

                const auto expected_status = analysis.snapshot_roots[i]
                    ? BlockStatus::SnapshotEntryPoint
                    : get_bit(analysis.snapshot_union, i) ? BlockStatus::SnapshotBlock : BlockStatus::Available;
                if (fs_.block_attribute_.get<BlockStatusField>(i) != expected_status) {
                    fs_.block_attribute_.set<BlockStatusField>(i, expected_status);
                    ++report.status_mismatches;
                    ++report.repaired_blocks;
                    touched_batch = true;
                }
            }
            if (touched_batch) {
                fs_.journaling_.commit();
                transaction.accept_commit();
            }
            offset = end;
        }

        for (std::uint64_t i = 0; i < map_size; ++i) {
            if (fs_.block_manager_.is_allocated(i)) {
                report.allocated_blocks += 1;
            }
            if (get_bit(analysis.active, i) || get_bit(analysis.snapshot_union, i)) {
                ++report.reachable_blocks;
            }
        }
        if (!needs_metadata_change) return report;
        // Every batch was committed individually. No dirty home block remains
        // for a later operation or destructor to persist accidentally.
        return report;
    }

    MaintenanceReport SnapshotMaintenance::reclaim_unreferenced(const std::uint64_t max_batch)
    {
        if (fs_.volume().is_unavailable()) {
            throw std::runtime_error("cannot reclaim a poisoned or write-failed volume");
        }
        const auto analysis = analyze(true);
        const auto & info = fs_.cfs_basic_filesystem_->static_info_;
        const std::uint64_t map_size = info.data_table_end - info.data_table_start;
        MaintenanceReport report;
        report.data_blocks = map_size;

        std::vector<std::uint64_t> candidates;
        for (std::uint64_t i = 0; i < map_size; ++i) {
            const bool allocated = fs_.block_manager_.is_allocated(i);
            const bool reachable = get_bit(analysis.active, i) || get_bit(analysis.snapshot_union, i);
            report.allocated_blocks += allocated ? 1u : 0u;
            report.reachable_blocks += reachable ? 1u : 0u;
            if (allocated && !reachable) candidates.push_back(i);
        }
        report.unreferenced_blocks = candidates.size();
        if (candidates.empty()) return report;

        // Worst-case metadata for one freed index: two allocation bitmap
        // pages, one attribute page and its independent checksum page. Leave
        // the batch small enough for the configured WAL.
        const std::uint64_t capacity = fs_.journaling_.maximum_dirty_blocks();
        if (capacity < 4) throw error::journal_capacity_exceeded("journal too small for reclamation");
        const std::uint64_t safe_batch = std::max<std::uint64_t>(1, capacity / 4);
        const std::uint64_t batch = std::min(max_batch == 0 ? std::uint64_t(1) : max_batch, safe_batch);

        for (std::size_t offset = 0; offset < candidates.size(); offset += batch) {
            const std::size_t end = std::min(candidates.size(), offset + static_cast<std::size_t>(batch));
            auto transaction = fs_.volume().begin_transaction();
            try {
                for (std::size_t j = offset; j < end; ++j) {
                    const std::uint64_t index = candidates[j];
                    fs_.mirrored_bitmap_.set_bit(index, false);
                    fs_.block_attribute_.clear(index, {
                        .block_status = BlockStatus::Available,
                        .block_type = BlockType::CowRedundancy,
                        .checksum_sealed = 0,
                        .allocation_oom_scan_per_refresh_count = 0,
                        .block_checksum = 0,
                    });
                }
                fs_.journaling_.commit();
                transaction.accept_commit();
            } catch (...) {
                // If commit failed before a durable marker the Transaction
                // guard restores this whole batch. If persistence is now
                // unavailable the volume is EIO-latched and reopen replays.
                throw;
            }
            report.repaired_blocks += end - offset;
        }
        return report;
    }

    int SnapshotMaintenance::delete_snapshot(const std::string & name)
    {
        // Validate before the destructive edit. A corrupt snapshot ownership
        // map is an explicit error, never a reason to free its blocks.
        (void)analyze(true);
        {
            auto transaction = fs_.volume().begin_transaction();
            auto root = fs_.make_root_inode();
            const auto entries = root->ls();
            const auto target = entries.find(name);
            if (target == entries.end()) return -ENOENT;
            if (fs_.block_attribute_.get<BlockStatusField>(target->second) != BlockStatus::SnapshotEntryPoint) {
                return -EINVAL;
            }
            root->delete_snapshot(name);
            fs_.journaling_.commit();
            transaction.accept_commit();
        }
        static_cast<void>(repair());
        return 0;
    }
}
