#ifndef CFS_MAINTENANCE_H
#define CFS_MAINTENANCE_H

#include <cstdint>
#include <string>
#include <vector>

#include "error.h"

make_simple_error_class(snapshot_ownership_mismatch)

namespace cfs
{
    class FileSystem;

    /// Result of an ownership/accounting check or repair pass.
    struct MaintenanceReport
    {
        std::uint64_t data_blocks = 0;
        std::uint64_t allocated_blocks = 0;
        std::uint64_t reachable_blocks = 0;
        std::uint64_t unreferenced_blocks = 0;
        std::uint64_t missing_allocations = 0;
        std::uint64_t status_mismatches = 0;
        std::uint64_t repaired_blocks = 0;
        std::uint64_t snapshot_bitmap_mismatches = 0;

        [[nodiscard]] bool ok() const noexcept {
            return unreferenced_blocks == 0 && missing_allocations == 0 && status_mismatches == 0
                && snapshot_bitmap_mismatches == 0;
        }
    };

    /// Offline snapshot maintenance. Normal FileSystem and FUSE/CLI paths do
    /// not expose snapshot deletion; the caller must own the volume exclusively.
    class SnapshotMaintenance
    {
    public:
        explicit SnapshotMaintenance(FileSystem & fs) noexcept : fs_(fs) { }

        /// Read-only ownership verification.
        [[nodiscard]] MaintenanceReport check();

        /// Rebuild allocation and snapshot-status bits from reachability, then
        /// release blocks that no active tree or snapshot owns.
        [[nodiscard]] MaintenanceReport repair();

        /// Release blocks unreachable from the active tree, both valid
        /// superblock fallback roots and every snapshot. Safe during normal
        /// use while the caller holds the filesystem root gate. Work is split
        /// into restartable WAL transactions of at most @p max_batch blocks.
        [[nodiscard]] MaintenanceReport reclaim_unreferenced(std::uint64_t max_batch = 64);

        /// Delete one snapshot. Returns 0 or a negative errno. Only intended for
        /// offline maintenance; the normal FileSystem has no delete operation.
        int delete_snapshot(const std::string & name);

    private:
        struct Analysis
        {
            std::vector<std::uint8_t> active;
            std::vector<std::uint8_t> snapshot_union;
            std::vector<std::uint8_t> snapshot_roots;
            std::uint64_t snapshot_count = 0;
            std::uint64_t snapshot_bitmap_mismatches = 0;
        };

        [[nodiscard]] Analysis analyze(bool strict_ownership = false);

        FileSystem & fs_;
    };
}

#endif // CFS_MAINTENANCE_H
