#include "test_framework.h"
#include "test_fixtures.h"

#include <array>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "filesystem.h"
#include "journal.h"
#include "maintenance.h"
#include "memory_volume.h"
#include "volume.h"
#include "utils.h"

using namespace cfs;

namespace
{
    std::vector<char> read_image(const std::string & path)
    {
        std::ifstream stream(path, std::ios::binary | std::ios::ate);
        if (!stream) throw std::runtime_error("cannot open volume image");
        const std::streamsize size = stream.tellg();
        stream.seekg(0);
        std::vector<char> bytes(static_cast<std::size_t>(size));
        if (!stream.read(bytes.data(), size)) throw std::runtime_error("cannot read volume image");
        return bytes;
    }

    struct CrashDisk
    {
        std::vector<char> working;
        std::vector<char> persisted;
        std::size_t sync_calls = 0;
        std::size_t fail_at = 0;
        bool persist_before_failure = false;
        bool dead = false;
        bool tear_write = false;
        std::size_t barriers = 0;
        std::size_t fail_barrier = 0;
        std::vector<char> pending;
        bool fail_on_home = false;
        std::uint64_t journal_start_byte = 0;
        std::uint64_t journal_end_byte = 0;
        std::vector<std::array<std::uint32_t, 2>> header_states;
    };

    /// A storage whose volatile working image only reaches persisted on sync().
    /// Injecting a failure before or after the copy models a power cut at each
    /// durability boundary in the WAL protocol.
    class CrashStorage final : public VolumeStorage
    {
        CrashDisk & disk_;

    public:
        explicit CrashStorage(CrashDisk & disk): disk_(disk) { }

        [[nodiscard]] std::uint64_t size() const noexcept override { return disk_.working.size(); }
        [[nodiscard]] char * data() noexcept override { return disk_.working.data(); }

        // Barrier injection separates issued writes from durable storage.
        // Sync injection below instead models independently durable writes.
        void barrier() override
        {
            ++disk_.barriers;
            if (!disk_.fail_barrier) return;
            const bool fail = disk_.barriers == disk_.fail_barrier;
            if (!fail || disk_.persist_before_failure) disk_.persisted = disk_.pending;
            if (fail) {
                disk_.dead = true;
                throw std::runtime_error("injected barrier failure");
            }
        }

        void sync(const std::uint64_t offset, const std::uint64_t length) override
        {
            if (disk_.dead) throw std::runtime_error("storage is dead");
            if (offset > size() || length > size() - offset) throw std::runtime_error("sync out of range");
            ++disk_.sync_calls;
            if (disk_.fail_barrier) {
                if (disk_.pending.empty()) disk_.pending = disk_.persisted;
                std::memcpy(disk_.pending.data() + offset, disk_.working.data() + offset, length);
                return;
            }
            {
                const auto * block = reinterpret_cast<const Superblock *>(disk_.working.data());
                const auto & geometry = block->static_info;
                const std::uint64_t header_base = geometry.journal_start * geometry.block_size;
                JournalSuperblock first{}, second{};
                std::memcpy(&first, disk_.working.data() + header_base, sizeof(first));
                std::memcpy(&second, disk_.working.data() + header_base + geometry.block_size, sizeof(second));
                disk_.header_states.push_back({ first.state, second.state });
            }
            const bool home_write = offset < disk_.journal_start_byte || offset >= disk_.journal_end_byte;
            if ((disk_.fail_at != 0 && disk_.sync_calls == disk_.fail_at)
                || (disk_.fail_on_home && home_write)) {
                if (disk_.tear_write) {
                    disk_.persisted[offset] ^= 0x55;
                } else if (disk_.persist_before_failure) {
                    std::memcpy(disk_.persisted.data() + offset, disk_.working.data() + offset, length);
                }
                disk_.dead = true;
                throw std::runtime_error("injected power loss");
            }
            std::memcpy(disk_.persisted.data() + offset, disk_.working.data() + offset, length);
        }
    };

    void write_block(Volume & volume, const uint64_t block, const std::string & text)
    {
        auto lock = volume.lock(block);
        std::memset(lock.mutable_data(), 0, lock.size());
        std::memcpy(lock.mutable_data(), text.data(), text.size());
    }

    std::string read_block(Volume & volume, const uint64_t block)
    {
        const auto lock = volume.lock(block);
        std::size_t length = 0;
        while (length < lock.size() && lock.data()[length] != 0) ++length;
        return std::string(lock.data(), length);
    }

    std::vector<char> baseline_with_one_commit(CrashDisk & disk)
    {
        cfs::Volume volume(std::make_unique<CrashStorage>(disk));
        cfs::Journal journal(&volume);
        const auto before = journal.status().sequence;
        CFS_CHECK(journal.status().valid);
        const auto & info = volume.static_info_;
        const auto a = info.data_table_start + 11;
        const auto b = info.data_table_start + 12;
        write_block(volume, a, "baseline-a");
        write_block(volume, b, "baseline-b");
        volume.sync();
        CFS_CHECK(journal.status().valid);
        CFS_CHECK(!journal.status().committed);
        CFS_CHECK_EQ(journal.status().sequence, before + 1);
        return disk.persisted;
    }
}

CFS_TEST(wal_commit_orders_payload_header_and_home_and_clears_checkpoint)
{
    cfs::test::TempVolume seed(1024 * 1024);
    const auto image = read_image(seed.path());
    CrashDisk disk{ image, image };
    {
        cfs::Volume volume(std::make_unique<CrashStorage>(disk));
        cfs::Journal journal(&volume);
        CFS_CHECK_EQ(journal.commit(), uint64_t(0)); // nothing dirty: no transaction id
        CFS_CHECK(disk.sync_calls == 0);

        const auto before = journal.status().sequence;
        const auto & info = volume.static_info_;
        write_block(volume, info.data_table_start + 11, "baseline-a");
        volume.sync();
        CFS_CHECK_EQ(journal.status().sequence, before + 1);
        CFS_CHECK(!journal.status().committed);
        // One image spans two payload blocks. Then two Prepared copies, two
        // Committed copies, one home block, and two Clean copies: 9 sync calls and 8 barriers.
        CFS_CHECK_EQ(disk.sync_calls, 9);
        CFS_CHECK_EQ(disk.header_states.size(), std::size_t(9));
        CFS_CHECK_EQ(disk.header_states[2][0], std::uint32_t(JournalPrepared));
        CFS_CHECK_EQ(disk.header_states[2][1], std::uint32_t(JournalClean));
        CFS_CHECK_EQ(disk.header_states[3][0], std::uint32_t(JournalPrepared));
        CFS_CHECK_EQ(disk.header_states[3][1], std::uint32_t(JournalPrepared));
        CFS_CHECK_EQ(disk.header_states[4][0], std::uint32_t(JournalCommitted));
        CFS_CHECK_EQ(disk.header_states[4][1], std::uint32_t(JournalPrepared));
        CFS_CHECK_EQ(disk.header_states[5][0], std::uint32_t(JournalCommitted));
        CFS_CHECK_EQ(disk.header_states[5][1], std::uint32_t(JournalCommitted));
        CFS_CHECK_EQ(disk.header_states[6][0], std::uint32_t(JournalCommitted));
        CFS_CHECK_EQ(disk.header_states[6][1], std::uint32_t(JournalCommitted));
        CFS_CHECK_EQ(disk.header_states[7][0], std::uint32_t(JournalClean));
        CFS_CHECK_EQ(disk.header_states[7][1], std::uint32_t(JournalCommitted));
        CFS_CHECK_EQ(disk.header_states[8][0], std::uint32_t(JournalClean));
        CFS_CHECK_EQ(disk.header_states[8][1], std::uint32_t(JournalClean));
    }
}

CFS_TEST(wal_recovers_every_durability_boundary)
{
    cfs::test::TempVolume seed(1024 * 1024);
    const auto image = read_image(seed.path());
    CrashDisk baseline_disk{ image, image };
    const auto baseline = baseline_with_one_commit(baseline_disk);
    const auto block_size = std::uint64_t(512);
    const auto * baseline_volume = reinterpret_cast<const Superblock *>(baseline.data());
    const auto & info = baseline_volume->static_info;
    const auto a = info.data_table_start + 11;
    const auto b = info.data_table_start + 12;

    const std::size_t dirty_count = 2;
    const std::size_t payload_bytes = dirty_count * (block_size + sizeof(uint64_t));
    const std::size_t payload_blocks = (payload_bytes + block_size - 1) / block_size;
    const std::size_t prepared_first = payload_blocks + 1;
    const std::size_t committed_first = prepared_first + cfs_journal_header_blocks;
    const std::size_t clean_first = committed_first + cfs_journal_header_blocks + dirty_count;
    const std::size_t clear_call = clean_first + cfs_journal_header_blocks - 1;

    for (std::size_t fail_at = 1; fail_at <= clear_call; ++fail_at) {
        for (const bool persist_before : { false, true }) {
            CrashDisk crash{ baseline, baseline };
            {
                cfs::Volume volume(std::make_unique<CrashStorage>(crash));
                cfs::Journal journal(&volume);
                write_block(volume, a, "new-a");
                write_block(volume, b, "new-b");
                crash.fail_at = fail_at;
                crash.persist_before_failure = persist_before;
                bool threw = false;
                try { volume.sync(); } catch (const std::runtime_error &) { threw = true; }
                CFS_CHECK(threw);
                CFS_CHECK(crash.dead);
                // After failure the in-memory volume is fenced; remount is required.
                bool fenced = false;
                try { volume.sync(); } catch (const std::runtime_error &) { fenced = true; }
                CFS_CHECK(fenced);
            }

            // The next mount replays a committed record or leaves the old home
            // blocks alone if the commit marker never reached durable storage.
            const bool committed = fail_at > committed_first
                || (fail_at == committed_first && persist_before);
            (void)prepared_first;
            (void)clear_call;
            const std::string expected_a = committed ? "new-a" : "baseline-a";
            const std::string expected_b = committed ? "new-b" : "baseline-b";
            cfs::MemoryVolume recovered(crash.persisted);
            CFS_CHECK_EQ(read_block(recovered, a), expected_a);
            CFS_CHECK_EQ(read_block(recovered, b), expected_b);
        }
    }
}

CFS_TEST(wal_mount_replay_applies_committed_record_and_is_idempotent)
{
    cfs::test::TempVolume seed(1024 * 1024);
    const auto image = read_image(seed.path());
    CrashDisk disk{ image, image };
    const auto baseline = baseline_with_one_commit(disk);
    const auto block_size = std::uint64_t(512);
    const auto * header = reinterpret_cast<const Superblock *>(baseline.data());
    const auto & info = header->static_info;
    const auto a = info.data_table_start + 11;

    // Stop after the commit marker is durable but before any home image is written.
    CrashDisk crash{ baseline, baseline };
    const std::size_t payload_blocks = (625 + block_size - 1) / block_size; // one index + 512-byte image
    {
        cfs::Volume volume(std::make_unique<CrashStorage>(crash));
        cfs::Journal journal(&volume);
        write_block(volume, a, "replayed");
        // Payload, Prepared x2, then the second Committed copy is persisted and
        // the injected failure prevents any home checkpoint.
        crash.fail_at = payload_blocks + 1 + 2 + 2;
        crash.persist_before_failure = true;
        bool threw = false;
        try { volume.sync(); } catch (const std::runtime_error &) { threw = true; }
        CFS_CHECK(threw);
    }
    JournalSuperblock on_disk{};
    std::memcpy(&on_disk, crash.persisted.data() + info.journal_start * block_size, sizeof(on_disk));
    CFS_CHECK_EQ(on_disk.magic, cfs_journal_magic);
    CFS_CHECK_EQ(on_disk.state, uint32_t(JournalCommitted));
    CFS_CHECK_EQ(on_disk.header_checksum, journal_header_checksum(on_disk));
    JournalSuperblock second_copy{};
    std::memcpy(&second_copy, crash.persisted.data() + (info.journal_start + 1) * block_size, sizeof(second_copy));
    CFS_CHECK_EQ(second_copy.state, uint32_t(JournalCommitted));
    CFS_CHECK_EQ(second_copy.header_checksum, on_disk.header_checksum);
    CFS_CHECK_EQ(second_copy.sequence, on_disk.sequence);

    // First mount replays and checkpoints. A second mount must see the same
    // result without replaying again.
    CrashDisk verify{ crash.persisted, crash.persisted };
    {
        cfs::Volume recovered(std::make_unique<CrashStorage>(verify));
        CFS_CHECK_EQ(read_block(recovered, a), std::string("replayed"));
        CFS_CHECK(verify.sync_calls > 0); // replay persisted images and the clean marker
        for (uint64_t slot = 0; slot < cfs_journal_header_blocks; ++slot) {
            JournalSuperblock clean{};
            std::memcpy(&clean, verify.persisted.data() + (info.journal_start + slot) * block_size, sizeof(clean));
            CFS_CHECK_EQ(clean.state, uint32_t(JournalClean));
            CFS_CHECK_EQ(clean.sequence, on_disk.sequence);
        }
    }
    CrashDisk again{ verify.persisted, verify.persisted };
    {
        cfs::Volume recovered(std::make_unique<CrashStorage>(again));
        CFS_CHECK_EQ(read_block(recovered, a), std::string("replayed"));
        CFS_CHECK_EQ(again.sync_calls, std::size_t(0)); // clean marker: no replay
    }
}

CFS_TEST(wal_rejects_corrupt_committed_record)
{
    cfs::test::TempVolume seed(1024 * 1024);
    const auto image = read_image(seed.path());
    CrashDisk baseline_disk{ image, image };
    const auto baseline = baseline_with_one_commit(baseline_disk);
    const auto block_size = std::uint64_t(512);
    const auto * base_header = reinterpret_cast<const Superblock *>(baseline.data());
    const auto & info = base_header->static_info;
    const auto a = info.data_table_start + 11;

    CrashDisk crash{ baseline, baseline };
    const std::size_t payload_blocks = (625 + block_size - 1) / block_size;
    {
        cfs::Volume volume(std::make_unique<CrashStorage>(crash));
        cfs::Journal journal(&volume);
        write_block(volume, a, "corrupt-me");
        crash.fail_at = payload_blocks + 1 + 2 + 2;
        crash.persist_before_failure = true;
        try { volume.sync(); } catch (const std::runtime_error &) { }
    }
    auto corrupted = crash.persisted;
    corrupted[(info.journal_start + cfs_journal_header_blocks) * block_size + 3] ^= 0x5a;
    CFS_CHECK_THROWS(cfs::MemoryVolume(corrupted),
                     cfs::error::journal_corrupt_and_unable_to_recover);
}

CFS_TEST(wal_refuses_a_transaction_larger_than_its_redo_region)
{
    cfs::test::TempVolume seed(1024 * 1024);
    const auto image = read_image(seed.path());
    CrashDisk disk{ image, image };
    {
        cfs::Volume volume(std::make_unique<CrashStorage>(disk));
        cfs::Journal journal(&volume);
        const auto & info = volume.static_info_;
        const uint64_t block_size = info.block_size;
        const uint64_t journal_blocks = info.journal_end - info.journal_start;
        const uint64_t capacity = journal_blocks - cfs_journal_header_blocks > 0
            ? (journal_blocks - cfs_journal_header_blocks) * block_size / (block_size + sizeof(uint64_t)) : 0;
        CFS_CHECK(capacity > 0);
        CFS_CHECK_EQ(journal.maximum_dirty_blocks(), capacity);
        const uint64_t data_blocks = info.data_table_end - info.data_table_start;
        CFS_CHECK(capacity + 1 <= data_blocks);
        for (uint64_t i = 0; i <= capacity; ++i) {
            volume.mark_dirty(info.data_table_start + i);
        }
        bool threw = false;
        try { volume.sync(); } catch (const cfs::error::journal_capacity_exceeded &) { threw = true; }
        CFS_CHECK(threw);
        CFS_CHECK_EQ(disk.sync_calls, std::size_t(0));
        CFS_CHECK(journal.status().valid == false || journal.status().committed == false);
    }
    CFS_CHECK(disk.persisted == image);
}

CFS_TEST(wal_replays_a_committed_filesystem_write_after_interrupted_checkpoint)
{
    cfs::test::TempVolume seed(8ull * 1024 * 1024);
    const auto image = read_image(seed.path());
    const auto * base = reinterpret_cast<const Superblock *>(image.data());
    const auto block_size = base->static_info.block_size;
    CrashDisk disk{ image, image };
    disk.journal_start_byte = base->static_info.journal_start * block_size;
    disk.journal_end_byte = base->static_info.journal_end * block_size;

    {
        cfs::FileSystem fs(std::make_unique<cfs::Volume>(std::make_unique<CrashStorage>(disk)));
        CFS_CHECK_EQ(fs.do_create("/file", 0644), 0);
        CFS_CHECK_EQ(fs.do_write("/file", "before", 6, 0), 6);

        // The write redo record reaches disk, but power fails at the first
        // home-block checkpoint. The mounted instance must be fenced.
        disk.fail_on_home = true;
        disk.persist_before_failure = false;
        CFS_CHECK_EQ(fs.do_write("/file", "after!!", 7, 0), -EIO);
        CFS_CHECK(disk.dead);
    }

    // Mounting the durable image replays the committed redo and exposes the
    // complete file data, not a half-checkpointed tree.
    cfs::FileSystem recovered(std::make_unique<cfs::MemoryVolume>(std::move(disk.persisted)));
    cfs::stat metadata{};
    CFS_CHECK_EQ(recovered.do_getattr("/file", &metadata), 0);
    CFS_CHECK_EQ(metadata.st_size, off_t(7));
    char buffer[8]{};
    CFS_CHECK_EQ(recovered.do_read("/file", buffer, 7, 0), 7);
    CFS_CHECK_EQ(std::string(buffer, 7), std::string("after!!"));
}

CFS_TEST(wal_missing_or_unreadable_initialized_header_fails_closed)
{
    cfs::test::TempVolume seed(1024 * 1024);
    const auto image = read_image(seed.path());
    const auto block_size = std::uint64_t(512);
    const auto * header = reinterpret_cast<const Superblock *>(image.data());
    const auto & info = header->static_info;

    auto missing = image;
    for (uint64_t slot = 0; slot < cfs_journal_header_blocks; ++slot) {
        std::memset(missing.data() + (info.journal_start + slot) * block_size, 0, cfs_header_size);
    }
    CFS_CHECK_THROWS(cfs::MemoryVolume(std::move(missing)),
                     cfs::error::journal_corrupt_and_unable_to_recover);

    // One damaged copy of a clean pair is recoverable from the other valid
    // copy and is normalized during mount. This is not permission to treat
    // both-unreadable state as a clean/unused journal.
    auto one_bad = image;
    one_bad[(info.journal_start + 1) * block_size + 5] ^= 0x5a;
    cfs::MemoryVolume repaired(std::move(one_bad));
    CFS_CHECK_EQ(repaired.header.get_info<RootInodePointerField>(), uint64_t(0));
}

CFS_TEST(wal_one_torn_committed_copy_still_replays_partial_checkpoint)
{
    cfs::test::TempVolume seed(1024 * 1024);
    const auto image = read_image(seed.path());
    const auto baseline_disk_image = [&] {
        CrashDisk baseline{ image, image };
        return baseline_with_one_commit(baseline);
    }();
    const auto block_size = std::uint64_t(512);
    const auto * base = reinterpret_cast<const Superblock *>(baseline_disk_image.data());
    const auto & info = base->static_info;
    const std::uint64_t a = info.data_table_start + 11;

    CrashDisk crash{ baseline_disk_image, baseline_disk_image };
    crash.journal_start_byte = info.journal_start * block_size;
    crash.journal_end_byte = info.journal_end * block_size;
    {
        cfs::Volume volume(std::make_unique<CrashStorage>(crash));
        cfs::Journal journal(&volume);
        write_block(volume, a, "partially-checkpointed");
        crash.fail_on_home = true;
        crash.persist_before_failure = true;
        bool threw = false;
        try { volume.sync(); } catch (const std::runtime_error &) { threw = true; }
        CFS_CHECK(threw);
        CFS_CHECK(crash.dead);
    }

    for (uint64_t slot = 0; slot < cfs_journal_header_blocks; ++slot) {
        JournalSuperblock copy{};
        std::memcpy(&copy, crash.persisted.data() + (info.journal_start + slot) * block_size, sizeof(copy));
        CFS_CHECK_EQ(copy.state, std::uint32_t(JournalCommitted));
    }

    // A torn second committed marker must not expose the old Clean state:
    // the old Clean copies were retired by Prepared before checkpointing.
    auto one_torn = crash.persisted;
    one_torn[(info.journal_start + 1) * block_size + 9] ^= 0x5a;
    cfs::MemoryVolume recovered(std::move(one_torn));
    CFS_CHECK_EQ(read_block(recovered, a), std::string("partially-checkpointed"));

    // Losing both redundant markers during a partial checkpoint is an explicit
    // recovery error, never a silent return to the unreplayed home image.
    auto both_torn = crash.persisted;
    both_torn[info.journal_start * block_size + 9] ^= 0x5a;
    both_torn[(info.journal_start + 1) * block_size + 9] ^= 0x5a;
    CFS_CHECK_THROWS(cfs::MemoryVolume(std::move(both_torn)),
                     cfs::error::journal_corrupt_and_unable_to_recover);
}

CFS_TEST(wal_recovery_survives_second_crash)
{
    test::TempVolume seed(1024 * 1024);
    const auto image = read_image(seed.path());
    CrashDisk base{image, image};
    const auto baseline = baseline_with_one_commit(base);
    const auto first = reinterpret_cast<const Superblock *>(baseline.data())->static_info.data_table_start + 11;

    // Cut after both Prepared, the first Committed, and both Committed.
    // Each recovery is itself interrupted at every durability barrier.
    for (const size_t cut : {3, 4, 5}) {
        CrashDisk crash{baseline, baseline};
        {
            Volume volume(std::make_unique<CrashStorage>(crash));
            Journal journal(&volume);
            write_block(volume, first, "new-a");
            write_block(volume, first + 1, "new-b");
            crash.fail_barrier = cut;
            crash.persist_before_failure = true;
            CFS_CHECK_THROWS(volume.sync(), std::runtime_error);
            CFS_CHECK(volume.is_unavailable());
        }
        const bool committed = cut >= 4;
        for (size_t stop = 1; stop <= (committed ? 3 : 2); ++stop) {
            for (bool persist : {false, true}) {
                CrashDisk recovery{crash.persisted, crash.persisted};
                recovery.fail_barrier = stop;
                recovery.persist_before_failure = persist;
                CFS_CHECK_THROWS(Volume(std::make_unique<CrashStorage>(recovery)), std::runtime_error);
                CFS_CHECK(recovery.dead);
                CrashDisk retry{recovery.persisted, recovery.persisted};
                Volume reopened(std::make_unique<CrashStorage>(retry));
                Journal journal(&reopened);
                CFS_CHECK_EQ(read_block(reopened, first), std::string(committed ? "new-a" : "baseline-a"));
                CFS_CHECK_EQ(read_block(reopened, first + 1), std::string(committed ? "new-b" : "baseline-b"));
                CFS_CHECK(journal.status().valid && !journal.status().prepared && !journal.status().committed);
                MemoryVolume again(retry.persisted);
                CFS_CHECK_EQ(read_block(again, first), read_block(reopened, first));
                CFS_CHECK_EQ(read_block(again, first + 1), read_block(reopened, first + 1));
            }
        }
    }
}

CFS_TEST(wal_failed_barrier_fences_and_preserves_atomicity)
{
    test::TempVolume seed(1024 * 1024, 4096);
    const auto image = read_image(seed.path());
    CrashDisk base{image, image};
    const auto baseline = baseline_with_one_commit(base);
    CFS_CHECK_EQ(base.barriers, size_t(8));
    for (size_t cut = 1; cut <= base.barriers; ++cut) {
        for (bool persist : {false, true}) {
            CrashDisk crash{baseline, baseline};
            Volume volume(std::make_unique<CrashStorage>(crash));
            Journal journal(&volume);
            const auto first = volume.static_info_.data_table_start + 11;
            write_block(volume, first, "new-a");
            write_block(volume, first + 1, "new-b");
            crash.fail_barrier = cut;
            crash.persist_before_failure = persist;
            CFS_CHECK_THROWS(volume.sync(), std::runtime_error);
            CFS_CHECK(volume.is_unavailable());
            CFS_CHECK_THROWS(volume.sync(), std::runtime_error);
            const bool committed = cut > 4 || (cut == 4 && persist);
            MemoryVolume recovered(crash.persisted);
            CFS_CHECK_EQ(read_block(recovered, first), std::string(committed ? "new-a" : "baseline-a"));
            CFS_CHECK_EQ(read_block(recovered, first + 1), std::string(committed ? "new-b" : "baseline-b"));
        }
    }
}

CFS_TEST(wal_interrupted_header_repair_preserves_the_only_valid_copy)
{
    test::TempVolume seed(1024 * 1024);
    const auto image = read_image(seed.path());
    const auto info = reinterpret_cast<const Superblock *>(image.data())->static_info;
    for (size_t slot : {0, 1}) {
        CrashDisk disk{image, image};
        const auto offset = (info.journal_start + slot) * info.block_size;
        disk.working[offset] ^= 0x22;
        disk.persisted = disk.working;
        disk.fail_at = 1;
        disk.tear_write = true;
        CFS_CHECK_THROWS(Volume(std::make_unique<CrashStorage>(disk)), std::runtime_error);
        CFS_CHECK(disk.dead);
        MemoryVolume recovered(disk.persisted);
        Journal journal(&recovered);
        CFS_CHECK(journal.status().valid && !journal.status().committed && !journal.status().prepared);
    }
}

CFS_TEST(wal_interrupted_reclamation_resumes_after_durable_batch)
{
    test::TempVolume seed(1024 * 1024);
    const auto image = read_image(seed.path());
    CrashDisk disk{image, image};
    uint64_t candidates = 0;
    {
        FileSystem fs(std::make_unique<Volume>(std::make_unique<CrashStorage>(disk)));
        CFS_CHECK_EQ(fs.do_create("/hot", 0644), 0);
        CFS_CHECK_EQ(fs.do_write("/hot", "old", 3, 0), 3);
        CFS_CHECK_EQ(fs.do_snapshot("before"), 0);
        for (int i = 0; i < 12; ++i) CFS_CHECK_EQ(fs.do_write("/hot", "new", 3, 0), 3);
        candidates = fs.space_info().reclaimable_blocks;
        CFS_CHECK(candidates > 4);
        // One two-block batch completes, then the next reaches its first commit marker.
        disk.fail_barrier = disk.barriers + 8 + 4;
        disk.persist_before_failure = true;
        auto gate = fs.volume().root_guard();
        CFS_CHECK_THROWS(SnapshotMaintenance(fs).reclaim_unreferenced(2), std::runtime_error);
        CFS_CHECK(disk.dead);
    }
    FileSystem recovered(std::make_unique<MemoryVolume>(std::move(disk.persisted)));
    CFS_CHECK_EQ(recovered.space_info().reclaimable_blocks, candidates - 4);
    CFS_CHECK_EQ(recovered.do_flush(), 0);
    CFS_CHECK(SnapshotMaintenance(recovered).check().ok());
    char buf[3]{};
    CFS_CHECK_EQ(recovered.do_read("/hot", buf, 3, 0), 3);
    CFS_CHECK_EQ(std::string(buf, 3), std::string("new"));
    CFS_CHECK_EQ(recovered.do_read("/before/hot", buf, 3, 0), 3);
    CFS_CHECK_EQ(std::string(buf, 3), std::string("old"));
}

CFS_TEST(wal_exhausted_sequence_never_wraps)
{
    test::TempVolume seed(1024 * 1024);
    auto image = read_image(seed.path());
    const auto info = reinterpret_cast<const Superblock *>(image.data())->static_info;
    for (uint64_t slot = 0; slot < cfs_journal_header_blocks; ++slot) {
        auto & header = *reinterpret_cast<JournalSuperblock *>(
            image.data() + (info.journal_start + slot) * info.block_size);
        header.sequence = UINT64_MAX;
        seal_journal_header(header);
    }
    CrashDisk disk{image, image};
    {
        Volume volume(std::make_unique<CrashStorage>(disk));
        Journal journal(&volume);
        write_block(volume, info.data_table_start + 11, "never");
        CFS_CHECK_THROWS(journal.commit(), error::journal_capacity_exceeded);
    }
    CFS_CHECK_EQ(disk.sync_calls, std::size_t(0));
    CFS_CHECK(disk.persisted == image);
}

CFS_TEST(wal_rejects_inconsistent_sealed_records_before_writing_home)
{
    test::TempVolume seed(1024 * 1024);
    const auto image = read_image(seed.path());
    const auto info = reinterpret_cast<const Superblock *>(image.data())->static_info;
    const auto size = info.block_size;
    const auto offset = info.journal_start * size;
    JournalSuperblock record{};
    std::memcpy(&record, image.data() + offset, sizeof(record));
    record.state = JournalCommitted;
    record.block_count = 2;
    record.payload_bytes = 2 * (size + sizeof(uint64_t));

    auto reject = [&](JournalSuperblock first, JournalSuperblock second,
                      uint64_t a, uint64_t b) {
        auto bytes = image;
        auto * payload = bytes.data() + offset + cfs_journal_header_blocks * size;
        const uint64_t indexes[] = {a, b};
        std::memcpy(payload, indexes, sizeof(indexes));
        const auto checksum = utils::arithmetic::hash64(
            reinterpret_cast<const uint8_t *>(payload), record.payload_bytes);
        for (auto * header : {&first, &second}) {
            header->payload_checksum ^= checksum;
            seal_journal_header(*header);
        }
        std::memcpy(bytes.data() + offset, &first, sizeof(first));
        std::memcpy(bytes.data() + offset + size, &second, sizeof(second));
        CrashDisk disk{bytes, bytes};
        CFS_CHECK_THROWS(Volume(std::make_unique<CrashStorage>(disk)),
                         error::journal_corrupt_and_unable_to_recover);
        CFS_CHECK_EQ(disk.sync_calls, std::size_t(0));
    };

    const auto home = info.data_table_start + 11;
    for (auto invalid : {home, info.journal_start, info.journal_end - 1, info.blocks}) {
        reject(record, record, home, invalid);
    }
    auto malformed = record;
    malformed.block_count = 0;
    reject(malformed, malformed, home, home + 1);
    malformed = record;
    --malformed.payload_bytes;
    reject(malformed, malformed, home, home + 1);

    for (auto state : {JournalCommitted, JournalPrepared, JournalClean}) {
        auto first = record;
        first.state = state;
        auto second = first;
        second.payload_checksum ^= 1;
        reject(first, second, home, home + 1);
        if (state == JournalPrepared) {
            reject(record, second, home, home + 1);
            reject(second, record, home, home + 1);
        }
    }
}

CFS_TEST(wal_accepts_exact_capacity)
{
    for (uint64_t size : {512, 4096}) {
        test::TempVolume seed(2048 * size, size, "exact", 64);
        const auto image = read_image(seed.path());
        CrashDisk disk{image, image};
        Volume volume(std::make_unique<CrashStorage>(disk));
        Journal journal(&volume);
        const auto first = volume.static_info_.data_table_start;
        const auto count = journal.maximum_dirty_blocks();
        CFS_CHECK(count > 0);
        for (uint64_t i = 0; i < count; ++i) volume.mark_dirty(first + i);
        const auto before = journal.status().sequence;
        CFS_CHECK_EQ(journal.commit(), before + 1);
        CFS_CHECK(!journal.status().committed);
        MemoryVolume reopened(disk.persisted);
        Journal recovered(&reopened);
        CFS_CHECK_EQ(recovered.status().sequence, before + 1);
    }
}

CFS_TEST_MAIN()
