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
    /// The journal region starts with two independent checksummed header
    /// copies. Payload starts after both copies and holds a dense index array
    /// followed by the complete post-image of every dirty home block.
    /// Commit writes payload + barrier, Prepared to both copies, Committed to
    /// both copies, then checkpoints home blocks, and finally writes Clean to
    /// both copies. A crash therefore leaves either a committed record that can
    /// be replayed, or a provably uncommitted record that can be discarded.
    class Journal
    {
        Volume * parent_;
        const uint64_t journal_start_;
        const uint64_t journal_end_;
        const uint64_t block_size_;
        uint64_t next_sequence_ = 1;

        struct EffectiveHeader
        {
            bool valid = false;
            bool conflict = false;
            bool normalized = false;
            JournalSuperblock header{};
        };

        static EffectiveHeader inspect_headers(Volume & volume);
        static void write_header(Volume & volume, uint64_t slot, const JournalSuperblock & header);
        static void write_clean_pair(Volume & volume, uint64_t sequence);

    public:
        struct Status
        {
            bool valid = false;
            bool committed = false;
            bool prepared = false;
            uint64_t sequence = 0;
            uint64_t block_count = 0;
            uint64_t payload_bytes = 0;
        };

        explicit Journal(Volume * parent_fs_governor);
        ~Journal();

        /// Commit and checkpoint all currently dirty home blocks.
        /// @return the committed transaction id, or 0 when nothing was dirty.
        uint64_t commit();

        /// Decode the current journal header pair without modifying anything.
        [[nodiscard]] Status status() const;

        /// Maximum distinct dirty home blocks one transaction can carry.
        [[nodiscard]] uint64_t maximum_dirty_blocks() const noexcept;

        /// Inspect, replay or discard the journal state. Used by Volume
        /// construction before any normal operation can run.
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
