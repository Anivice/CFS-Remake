#include "journal.h"
#include "volume.h"

#include <cstring>

namespace cfs
{

void cfs::Journal::putc(const char c)
{
    const auto body_offset = static_cast<uint64_t>(journal_body_ - journal_raw_buffer_);
    journal_body_[journal_header_->head] = c;
    parent_fs_governor_->mark_dirty(
        journal_start_ + (body_offset + journal_header_->head) / block_size_);
    journal_header_->head = (journal_header_->head + 1) % capacity_;
    if (journal_header_->size < capacity_) {
        ++journal_header_->size;
    } else {
        // buffer full - discard the oldest element
        journal_header_->tail = (journal_header_->tail + 1) % capacity_;
    }
    parent_fs_governor_->mark_dirty(journal_start_);
}

std::vector<uint8_t> cfs::Journal::dump() const
{
    std::vector<uint8_t> out;
    out.reserve(journal_header_->size);
    for (size_t i = 0; i < journal_header_->size; ++i) {
        const size_t index = (journal_header_->tail + i) % capacity_;
        out.push_back(journal_body_[index]);
    }
    return out;
}

cfs::Journal::Journal(cfs::Volume *parent_fs_governor):
    parent_fs_governor_(parent_fs_governor),
    journal_start_(parent_fs_governor->static_info_.journal_start),
    journal_end_(parent_fs_governor->static_info_.journal_end),
    block_size_(parent_fs_governor->static_info_.block_size)
{
    for (auto i = parent_fs_governor->static_info_.journal_start; i < parent_fs_governor->static_info_.journal_end; i++) {
        parent_fs_governor->bitlocker_.lock(i);
    }

    journal_raw_buffer_ = parent_fs_governor->block_address(journal_start_);
    journal_body_ = journal_raw_buffer_ + sizeof(JournalHeader);
    journal_header_ = (JournalHeader*)journal_raw_buffer_;
    journal_header_cow_ = (JournalHeader*)(parent_fs_governor->block_address(journal_end_ - 1)
        + block_size_ - sizeof(JournalHeader));
    *(uint64_t*)&capacity_ = (journal_end_ - journal_start_) * block_size_ - (sizeof(JournalHeader) * 2);
}

cfs::Journal::~Journal()
{
    for (auto i = parent_fs_governor_->static_info_.journal_start;
        i < parent_fs_governor_->static_info_.journal_end; i++)
    {
        parent_fs_governor_->bitlocker_.unlock(i);
    }
}

std::vector<cfs::JournalRecord> cfs::Journal::dump_actions()
{
    std::lock_guard<std::mutex> guard(mutex_);
    std::vector < JournalRecord > actions;
    auto data = dump();
    for (uint64_t i = 0; i < data.size();)
    {
        if (const auto * action = reinterpret_cast<JournalRecord *>(data.data() + i);
            action->cfs_magic == cfs_magic_number)
        {
            actions.push_back(*action);
            i += sizeof(JournalRecord);
        } else {
            i++;
        }
    }

    return actions;
}

void cfs::Journal::push_action(
    const uint64_t action,
    const uint64_t action_param0,
    const uint64_t action_param1,
    const uint64_t action_param2,
    const uint64_t action_param3,
    const uint64_t action_param4)
{
    std::lock_guard<std::mutex> guard(mutex_);
    JournalRecord j_action = { };
    j_action.cfs_magic = cfs_magic_number;
    j_action.action_data.action_plain = {
        .action = action,
        .action_param0 = action_param0,
        .action_param1 = action_param1,
        .action_param2 = action_param2,
        .action_param3 = action_param3,
        .action_param4 = action_param4,
    };
    j_action.action_param_crc64 = cfs::utils::arithmetic::hash64((uint8_t*)&j_action.action_data, sizeof(j_action.action_data));
    parent_fs_governor_->mark_dirty(journal_end_ - 1);
    *journal_header_cow_ = *journal_header_;
    for (int i = 0; i < sizeof(j_action); i++) {
        putc(reinterpret_cast<const char *>(&j_action)[i]);
    }
}
}
