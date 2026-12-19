#ifndef CFS_JOURNAL_H
#define CFS_JOURNAL_H

#include <cstdint>
#include <functional>
#include <type_traits>

#include "cfs_format.h"
#include "error.h"

make_simple_error_class(journal_capacity_exceeded)
make_simple_error_class(journal_corrupt_and_unable_to_recover)

namespace cfs
{
    class Volume;

    /// Redo write-ahead log for one committed transaction at a time.
    ///
    /// The log occupies the journal region described by the superblock:
    /// block journal_start is the header/commit marker and the remaining
    /// blocks hold the complete post-images of every dirty home block.
    /// commit() persists the payload first, then the commit header, then the
    /// home blocks, and finally clears the marker (checkpoint).
    class Journal
    {
        Volume * parent_;
        const uint64_t journal_start_;
        const uint64_t journal_end_;
        const uint64_t block_size_;
        uint64_t next_sequence_ = 1;

    public:
        struct Status
        {
            bool valid = false;
            bool committed = false;
            uint64_t sequence = 0;
            uint64_t block_count = 0;
            uint64_t payload_bytes = 0;
        };

        explicit Journal(Volume * parent_fs_governor);
        ~Journal();

        /// Commit and checkpoint all currently dirty home blocks.
        /// @return the committed transaction id, or 0 when nothing was dirty.
        uint64_t commit();

        /// Decode the current journal header without modifying anything.
        [[nodiscard]] Status status() const;

        /// Replay a committed record into memory and to the home blocks.  Used
        /// by Volume construction before any normal operation can run.
        static void replay_pending(Volume & volume);

        NO_COPY_OBJ(Journal);
    };

    template < typename F > concept Allocator_ = requires(F f, const uint8_t c) {
        { std::invoke(f, c) } -> std::same_as<uint64_t>;
    };
    template < typename F > concept Deallocator_ = requires(F f, uint64_t index) {
        { std::invoke(f, index) } -> std::same_as<void>;
    };
}

#endif // CFS_JOURNAL_H
