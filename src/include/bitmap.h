#ifndef CFS_BITMAP_H
#define CFS_BITMAP_H

#include <cstdint>
#include <functional>
#include <mutex>

#include "utils.h"

namespace cfs
{
    /// bitmap base class
    class Bitmap
    {
    protected:
        uint8_t * data_array_ = nullptr;
        std::mutex array_mtx_;
        uint64_t particles_ = 0;
        uint64_t bytes_required_ = 0;

        /// Initialize `data_array_`
        /// @param bytes Bytes required
        /// @return If success, return true, else, false. Bitmap() will throw an error if false.
        std::function<bool(uint64_t)> init_data_array = [](const uint64_t bytes) -> bool { return false; };

        /// Create a global bitmap mutex lock state map
        /// @param required_blocks Mutexes required
        /// @throws cfs::error::assertion_failed Init failed
        void init(uint64_t required_blocks);

    public:
        Bitmap() noexcept = default;
        virtual ~Bitmap() noexcept = default;
        NO_COPY_OBJ(Bitmap);

        /// Get bit at the specific location
        /// @param index Bit Index
        /// @return The bit at the specific location
        /// @throws cfs::error::assertion_failed Out of bounds
        bool get_bit(uint64_t index, bool use_mutex = true);

        /// Set the bit at the specific location
        /// @param index Bit Index
        /// @param new_bit The new bit value
        /// @return NONE
        /// @throws cfs::error::assertion_failed Out of bounds
        void set_bit(uint64_t index, bool new_bit, bool use_mutex = true);

        [[nodiscard]] uint64_t size_bits() const noexcept { return particles_; }
        [[nodiscard]] uint64_t size_bytes() const noexcept { return bytes_required_; }
    };
}

#endif // CFS_BITMAP_H
