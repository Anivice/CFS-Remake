#ifndef CFS_BITMAP_H
#define CFS_BITMAP_H

#include <cstdint>
#include <functional>

#include "utils.h"

namespace cfs
{
    /// Simple bit vector view.  Callers provide exclusion through the owning
    /// Volume's block locks; there is deliberately no per-bitmap std::mutex.
    class Bitmap
    {
    protected:
        uint8_t * data_array_ = nullptr;
        uint64_t particles_ = 0;
        uint64_t bytes_required_ = 0;

        std::function<bool(uint64_t)> init_data_array = [](const uint64_t) -> bool { return false; };

        void init(uint64_t required_blocks);

    public:
        Bitmap() noexcept = default;
        virtual ~Bitmap() noexcept = default;
        NO_COPY_OBJ(Bitmap);

        bool get_bit(uint64_t index);
        void set_bit(uint64_t index, bool new_bit);

        [[nodiscard]] uint64_t size_bits() const noexcept { return particles_; }
        [[nodiscard]] uint64_t size_bytes() const noexcept { return bytes_required_; }
    };
}

#endif // CFS_BITMAP_H
