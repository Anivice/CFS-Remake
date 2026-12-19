#include "bitmap.h"
#include "error.h"
#include "utils.h"

#include <mutex>

namespace cfs
{

void cfs::Bitmap::init(const uint64_t required_blocks)
{
    *const_cast<uint64_t *>(&bytes_required_) = utils::arithmetic::count_cell_with_cell_size(8, required_blocks);
    *const_cast<uint64_t *>(&particles_) = required_blocks;
    cfs_assert_simple(init_data_array(bytes_required_));
}

bool cfs::Bitmap::get_bit(const uint64_t index, const bool use_mutex)
{
    cfs_assert_simple(index < particles_);
    const uint64_t q = index >> 3;
    const uint64_t r = index & 7; // div by 8
    uint8_t c = 0;
    if (use_mutex) {
        std::lock_guard<std::mutex> lock(array_mtx_);
        c = data_array_[q];
    }
    else {
        c = data_array_[q];
    }

    c >>= r;
    c &= 0x01;
    return c;
}

void cfs::Bitmap::set_bit(const uint64_t index, const bool new_bit, const bool use_mutex)
{
    cfs_assert_simple(index < particles_);
    const uint64_t q = index >> 3;
    const uint64_t r = index & 7; // div by 8
    uint8_t c = 0x01;
    c <<= r;

    auto set = [&]
    {
        if (new_bit) // set to true
        {
            data_array_[q] |= c;
        }
        else // clear bit
        {
            data_array_[q] &= ~c;
        }
    };

    if (use_mutex)
    {
        std::lock_guard<std::mutex> lock(array_mtx_);
        set();
    } else {
        set();
    }
}
}
