#include "test_framework.h"
#include "test_fixtures.h"

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "filesystem.h"
#include "memory_volume.h"
#include "volume.h"
#include "volume_storage.h"

using namespace cfs;

namespace
{
    struct SyncRange
    {
        std::uint64_t offset;
        std::uint64_t length;
    };

    struct RecordingState
    {
        std::vector<char> working;
        std::vector<char> persisted;
        std::vector<SyncRange> syncs;
        bool fail_next = false;
    };

    /// A memory storage that only copies a byte range to its "disk image" in sync().
    /// This makes unsynced or wrongly scoped writes observable after a reopen.
    class RecordingStorage final : public VolumeStorage
    {
        RecordingState & state_;

    public:
        explicit RecordingStorage(RecordingState & state): state_(state) { }

        [[nodiscard]] std::uint64_t size() const noexcept override { return state_.working.size(); }
        [[nodiscard]] char * data() noexcept override { return state_.working.data(); }

        void sync(const std::uint64_t offset, const std::uint64_t length) override
        {
            if (offset > size() || length > size() - offset) {
                throw std::runtime_error("sync range is outside the storage");
            }
            if (state_.fail_next) {
                state_.fail_next = false;
                throw std::runtime_error("injected sync failure");
            }
            state_.syncs.push_back({ offset, length });
            std::memcpy(state_.persisted.data() + offset, state_.working.data() + offset, length);
        }
    };

    std::vector<char> read_image(const std::string & path)
    {
        std::ifstream stream(path, std::ios::binary | std::ios::ate);
        if (!stream) {
            throw std::runtime_error("cannot open volume image for reading");
        }
        const std::streamsize length = stream.tellg();
        stream.seekg(0);
        std::vector<char> bytes(static_cast<std::size_t>(length));
        if (!stream.read(bytes.data(), length)) {
            throw std::runtime_error("cannot read volume image");
        }
        return bytes;
    }

    RecordingState make_recording_state(const std::string & path)
    {
        std::vector<char> image = read_image(path);
        return { image, image, {} };
    }
}

CFS_TEST(volume_memory_accepts_a_formatted_image)
{
    cfs::test::TempVolume disk(2 * 1024 * 1024);
    cfs::MemoryVolume volume(read_image(disk.path()));

    CFS_CHECK_EQ(volume.static_info_.block_size, std::uint64_t(512));
    CFS_CHECK_EQ(volume.static_info_.blocks, std::uint64_t((2 * 1024 * 1024) / 512));
    CFS_CHECK_EQ(volume.header.get_info<LastAllocatedBlockField>(), std::uint64_t(0));
}

CFS_TEST(volume_sync_is_block_scoped_and_on_demand)
{
    cfs::test::TempVolume disk(2 * 1024 * 1024);
    RecordingState state = make_recording_state(disk.path());
    auto storage = std::make_unique<RecordingStorage>(state);
    cfs::Volume volume(std::move(storage));
    const std::uint64_t block_size = volume.static_info_.block_size;
    const std::uint64_t last_block = volume.static_info_.blocks - 1;

    // Constructing a Volume updates four head and four tail header copies.
    CFS_CHECK(state.syncs.empty());
    volume.sync();
    CFS_CHECK_EQ(state.syncs.size(), cfs_header_copies);
    for (std::uint64_t i = 0; i < cfs_header_copies; ++i) {
        const std::uint64_t block = i < cfs_header_copies_per_side
            ? i
            : last_block + 1 - cfs_header_copies_per_side + (i - cfs_header_copies_per_side);
        CFS_CHECK_EQ(state.syncs[i].offset, block * block_size);
        CFS_CHECK_EQ(state.syncs[i].length, block_size);
    }

    state.syncs.clear();
    {
        const auto read_lock = volume.lock(5);
        (void)read_lock.data()[0];
    }
    volume.sync();
    CFS_CHECK(state.syncs.empty());

    state.syncs.clear();
    volume.mark_dirty(7);
    volume.mark_dirty(3);
    volume.mark_dirty(7);
    volume.sync();
    CFS_CHECK_EQ(state.syncs.size(), std::size_t(2));
    CFS_CHECK_EQ(state.syncs[0].offset, std::uint64_t(3) * block_size);
    CFS_CHECK_EQ(state.syncs[1].offset, std::uint64_t(7) * block_size);

    state.syncs.clear();
    {
        const auto write_lock = volume.lock(5);
        const char value = write_lock.data()[0];
        write_lock.mutable_data()[0] = value;
    }
    volume.sync();
    CFS_CHECK_EQ(state.syncs.size(), std::size_t(1));
    CFS_CHECK_EQ(state.syncs[0].offset, std::uint64_t(5) * block_size);
    CFS_CHECK_EQ(state.syncs[0].length, block_size);
    state.syncs.clear();
    volume.sync();
    CFS_CHECK(state.syncs.empty());

    state.syncs.clear();
    const auto root = volume.header.get_info<RootInodePointerField>();
    volume.header.set_info<RootInodePointerField>(root);
    volume.sync();
    CFS_CHECK_EQ(state.syncs.size(), cfs_header_copies);
    for (std::uint64_t i = 0; i < cfs_header_copies; ++i) {
        const std::uint64_t block = i < cfs_header_copies_per_side
            ? i
            : last_block + 1 - cfs_header_copies_per_side + (i - cfs_header_copies_per_side);
        CFS_CHECK_EQ(state.syncs[i].offset, block * block_size);
    }
}

CFS_TEST(volume_sync_failure_keeps_the_blocks_dirty)
{
    cfs::test::TempVolume disk(1024 * 1024);
    RecordingState state = make_recording_state(disk.path());
    cfs::Volume volume(std::make_unique<RecordingStorage>(state));

    state.fail_next = true;
    bool failed = false;
    try {
        volume.sync();
    } catch (const std::runtime_error &) {
        failed = true;
    }
    CFS_CHECK(failed);
    CFS_CHECK(state.syncs.empty());

    volume.sync();
    CFS_CHECK_EQ(state.syncs.size(), cfs_header_copies);
    CFS_CHECK_EQ(state.syncs.front().offset, std::uint64_t(0));
    CFS_CHECK_EQ(state.syncs.back().offset,
                 (volume.static_info_.blocks - 1) * volume.static_info_.block_size);

    state.syncs.clear();
    volume.sync();
    CFS_CHECK(state.syncs.empty());
}

CFS_TEST(volume_memory_can_back_filesystem_operations)
{
    cfs::test::TempVolume disk(8 * 1024 * 1024);
    std::vector<char> image = read_image(disk.path());
    cfs::FileSystem fs(std::make_unique<cfs::MemoryVolume>(std::move(image)));

    CFS_CHECK_EQ(fs.do_mkdir("/mem", 0755), 0);
    CFS_CHECK_EQ(fs.do_create("/mem/file", 0644), 0);
    CFS_CHECK_EQ(fs.do_write("/mem/file", "memory-backed", 13, 0), 13);
    CFS_CHECK_EQ(fs.do_flush(), 0);
    char buffer[14]{};
    CFS_CHECK_EQ(fs.do_read("/mem/file", buffer, 13, 0), 13);
    CFS_CHECK_EQ(std::string(buffer, 13), std::string("memory-backed"));
}

CFS_TEST(volume_file_system_persists_only_synced_blocks)
{
    cfs::test::TempVolume disk(8 * 1024 * 1024);
    RecordingState state = make_recording_state(disk.path());
    const std::uint64_t block_size = 512;
    const std::string original = "persisted through block sync";
    const std::string updated = "updated after snapshot 12345";

    {
        auto storage = std::make_unique<RecordingStorage>(state);
        cfs::FileSystem fs(std::make_unique<cfs::Volume>(std::move(storage)));
        CFS_CHECK_EQ(fs.do_mkdir("/dir", 0755), 0);
        CFS_CHECK_EQ(fs.do_create("/dir/file", 0644), 0);
        CFS_CHECK_EQ(fs.do_write("/dir/file", original.data(), original.size(), 0),
                     static_cast<int>(original.size()));
        CFS_CHECK_EQ(fs.do_chmod("/dir/file", S_IFREG | 0600), 0);
        CFS_CHECK_EQ(fs.do_snapshot("snap"), 0);
        CFS_CHECK_EQ(fs.do_write("/dir/file", updated.data(), updated.size(), 0),
                     static_cast<int>(updated.size()));
        CFS_CHECK_EQ(fs.do_flush(), 0);
        CFS_CHECK(!state.syncs.empty());
        for (const auto & range : state.syncs) {
            CFS_CHECK_EQ(range.offset % block_size, std::uint64_t(0));
            CFS_CHECK_EQ(range.length, block_size);
            CFS_CHECK(range.offset + range.length <= state.working.size());
        }
        CFS_CHECK(state.syncs.size() < state.working.size() / block_size);
    }

    cfs::FileSystem reopened(std::make_unique<cfs::MemoryVolume>(state.persisted));
    cfs::stat metadata{};
    CFS_CHECK_EQ(reopened.do_getattr("/dir/file", &metadata), 0);
    CFS_CHECK_EQ(metadata.st_size, static_cast<off_t>(updated.size()));
    CFS_CHECK_EQ(metadata.st_mode & 0777, static_cast<mode_t>(0600));
    char buffer[64]{};
    CFS_CHECK_EQ(reopened.do_read("/dir/file", buffer, updated.size(), 0),
                 static_cast<int>(updated.size()));
    CFS_CHECK_EQ(std::string(buffer, updated.size()), updated);

    // A snapshot is durable too: rollback restores the content that existed
    // when sync() persisted the snapshot metadata.
    CFS_CHECK_EQ(reopened.do_rollback("snap"), 0);
    CFS_CHECK_EQ(reopened.do_read("/dir/file", buffer, original.size(), 0),
                 static_cast<int>(original.size()));
    CFS_CHECK_EQ(std::string(buffer, original.size()), original);
}

CFS_TEST_MAIN()
