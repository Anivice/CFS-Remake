#ifndef CFS_MMAP_VOLUME_H
#define CFS_MMAP_VOLUME_H

#include <string>

#include "volume.h"

namespace cfs
{
    /// A Volume backed by an mmap'ed block file.
    class MmapVolume final : public Volume
    {
    public:
        explicit MmapVolume(const std::string & path_to_block_file);
    };
}

#endif // CFS_MMAP_VOLUME_H
