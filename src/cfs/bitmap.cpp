#include "bitmap.h"
#include "error.h"
#include "utils.h"

namespace cfs
{

void cfs::Bitmap::init(const uint64_t required_blocks)
{
    *const_cast<uint64_t *>(&bytes_required_) = utils::arithmetic::count_cell_with_cell_size(8, required_blocks);
    *const_cast<uint64_t *>(&particles_) = required_blocks;
    cfs_assert_simple(init_data_array(bytes_required_));
}

bool cfs::Bitmap::get_bit(const uint64_t index)
{
    cfs_assert_simple(index < particles_);
    const uint64_t q = index >> 3;
    const uint64_t r = index & 7;
    return ((data_array_[q] >> r) & 1u) != 0;
}

void cfs::Bitmap::set_bit(const uint64_t index, const bool new_bit)
{
    cfs_assert_simple(index < particles_);
    const uint64_t q = index >> 3;
    const uint64_t r = index & 7;
    const uint8_t mask = static_cast<uint8_t>(1u << r);
    if (new_bit) data_array_[q] |= mask;
    else data_array_[q] &= static_cast<uint8_t>(~mask);
}
}
