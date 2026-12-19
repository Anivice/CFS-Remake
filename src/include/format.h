#ifndef CFS_VOLUME_FORMAT_H
#define CFS_VOLUME_FORMAT_H

#include <cstdint>
#include <string>

#include "cfs_format.h"

namespace cfs
{
    /// Create a new CFS volume image at @p path_to_block_file.
    /// @throws cfs::error::invalid_argument for unsupported geometry
    void make_cfs(const std::string & path_to_block_file, uint64_t block_size, const std::string & label);

    /// Print the superblock regions and parameters.
    void cat_header(const Superblock & head);
}

#endif // CFS_VOLUME_FORMAT_H
