#include "memory_volume.h"

#include <memory>
#include <utility>
#include <vector>

namespace cfs
{
    namespace
    {
        class MemoryStorage final : public VolumeStorage
        {
            std::vector<char> data_;

        public:
            explicit MemoryStorage(std::vector<char> bytes): data_(std::move(bytes)) { }

            [[nodiscard]] std::uint64_t size() const noexcept override { return data_.size(); }
            [[nodiscard]] char * data() noexcept override { return data_.data(); }

            void sync(std::uint64_t, std::uint64_t) override { }
        };
    }

    MemoryVolume::MemoryVolume(std::vector<char> bytes)
        : Volume(std::make_unique<MemoryStorage>(std::move(bytes)))
    { }
}
