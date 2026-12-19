#ifndef CFS_VOLUME_FORMAT_H
#define CFS_VOLUME_FORMAT_H

#include <cstdint>
#include <string>

#include "cfs_format.h"

namespace cfs
{
    /// Summary of the geometry actually installed by the formatter.
    struct FormatReport
    {
        uint64_t total_blocks = 0;
        uint64_t data_blocks = 0;
        uint64_t requested_journal_blocks = 0;
        uint64_t journal_blocks = 0;            // includes both header blocks
        uint64_t payload_blocks = 0;
        uint64_t max_transaction_blocks = 0;   // distinct dirty home blocks
    };

    /// Create a new CFS volume image in the caller-provided buffer.
    /// @param buff writable image buffer of @p size bytes.
    /// @param size image size in bytes.
    /// @param block_size filesystem block size in bytes.
    /// @param requested_journal_blocks zero selects the default (20% of the
    /// body, at least 64 blocks). A nonzero value overrides the budget in
    /// blocks and still includes both redundant journal headers.
    /// @throws cfs::error::invalid_argument for unsupported geometry
    [[nodiscard]] FormatReport make_cfs(
        char * buff,
        uint64_t size,
        uint64_t block_size,
        const std::string & label,
        uint64_t requested_journal_blocks = 0);

    /// Print the superblock regions and parameters.
    void cat_header(const Superblock & head);
}

#endif // CFS_VOLUME_FORMAT_H
