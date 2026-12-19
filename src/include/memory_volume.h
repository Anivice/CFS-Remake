#ifndef CFS_MEMORY_VOLUME_H
#define CFS_MEMORY_VOLUME_H

#include <vector>

#include "volume.h"

namespace cfs
{
    /// A Volume whose backing storage is one contiguous memory region.
    class MemoryVolume final : public Volume
    {
    public:
        /// Take ownership of an existing CFS image held in memory.
        explicit MemoryVolume(std::vector<char> bytes);
    };
}

#endif // CFS_MEMORY_VOLUME_H
