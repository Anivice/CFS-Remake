#include "mmap_volume.h"

#include "mapped_file.h"

#include <memory>
#include <string>

namespace cfs
{
    namespace
    {
        class MmapStorage final : public VolumeStorage
        {
            io::MappedFile file_;

        public:
            explicit MmapStorage(const std::string & path): file_(path) { }

            [[nodiscard]] std::uint64_t size() const noexcept override { return file_.size(); }
            [[nodiscard]] char * data() noexcept override { return file_.data(); }

            void sync(const std::uint64_t offset, const std::uint64_t length) override
            {
                file_.sync(offset, length);
            }

            void barrier() override { file_.barrier(); }
        };
    }

    MmapVolume::MmapVolume(const std::string & path_to_block_file)
        : Volume(std::make_unique<MmapStorage>(path_to_block_file))
    { }
}
