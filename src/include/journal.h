#ifndef CFS_JOURNAL_H
#define CFS_JOURNAL_H

#include <array>
#include <cstdint>
#include <mutex>
#include <vector>

#include "cfs_format.h"
#include "utils.h"

namespace cfs
{
class Volume;
    class Journal
    {
        cfs::Volume * parent_fs_governor_;
        const uint64_t journal_start_;
        const uint64_t journal_end_;
        const uint64_t block_size_;
        const uint64_t capacity_ = 0;

        char * journal_raw_buffer_;
        char * journal_body_;

        JournalHeader * journal_header_;     // start of the ring
        JournalHeader * journal_header_cow_; // end of the ring
        std::mutex mutex_;

        /// put a 8bit data into the journal
        /// @param c 8bit data
        void putc(char c);

        /// dump all journal data
        [[nodiscard]] std::vector<uint8_t> dump() const;

    public:
        explicit Journal(cfs::Volume * parent_fs_governor);
        ~Journal();

        /// dump all journal actions
        [[nodiscard]] std::vector < JournalRecord > dump_actions();

        /// push an action into the journal
        /// @param action Filesystem action
        /// @param action_param0 Action parameter 0
        /// @param action_param1 Action parameter 1
        /// @param action_param2 Action parameter 2
        /// @param action_param3 Action parameter 3
        /// @param action_param4 Action parameter 4
        void push_action(
            uint64_t action,
            uint64_t action_param0 = 0,
            uint64_t action_param1 = 0,
            uint64_t action_param2 = 0,
            uint64_t action_param3 = 0,
            uint64_t action_param4 = 0);

        NO_COPY_OBJ(Journal);
    };
    /// RAII transaction marker. Writes a begin record on construction and a
    /// completed/failed record on destruction. All transaction actions are
    /// consecutive: <tt>action</tt>, <tt>action + 1</tt> (completed), <tt>action + 2</tt> (failed).
    class JournalTransaction {
        Journal * journal_;
        bool & success_;
        const uint64_t action_;
        std::array<uint64_t, 4> params_{};

    public:
        template <typename... Args>
        JournalTransaction(Journal * journal, bool & success, const uint64_t action, const Args... args)
            : journal_(journal), success_(success), action_(action)
        {
            static_assert(sizeof...(Args) <= 4, "A journal transaction accepts at most four parameters");
            std::size_t i = 0;
            ((params_[i++] = static_cast<uint64_t>(args)), ...);
            journal_->push_action(GlobalTransaction, action_, params_[0], params_[1], params_[2], params_[3]);
        }

        ~JournalTransaction() {
            journal_->push_action(
                GlobalTransaction,
                success_ ? action_ + 1 : action_ + 2,
                params_[0], params_[1], params_[2], params_[3]);
        }

        NO_COPY_OBJ(JournalTransaction)
    };

    /// Begin a scoped journal transaction; the variable named by this macro
    /// must stay alive until the protected operation has completed or failed.
#define CFS_CONCAT_INNER_(a, b) a##b
#define CFS_CONCAT_(a, b) CFS_CONCAT_INNER_(a, b)
#define CFS_TRANSACTION(journal, success, action, ...) \
    ::cfs::JournalTransaction CFS_CONCAT_(cfs_journal_transaction_, __LINE__)( \
        (journal), (success), (action), ##__VA_ARGS__)

    template < typename F> concept Allocator_ = requires(F f, const uint8_t c) { { std::invoke(f, c) } -> std::same_as<uint64_t>; };
    template < typename F> concept Deallocator_ = requires(F f, uint64_t index) {
        { std::invoke(f, index) } -> std::same_as<void>;
    };
}

#endif // CFS_JOURNAL_H
