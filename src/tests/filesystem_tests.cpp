#include "test_framework.h"
#include "test_fixtures.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <thread>
#include <cstring>
#include <string>
#include <vector>

#include "filesystem.h"
#include "maintenance.h"
#include "utils.h"

using namespace cfs;

namespace
{
    std::string read_file(FileSystem & fs, const std::string & path)
    {
        cfs::stat metadata{};
        if (fs.do_getattr(path, &metadata) != 0) return {};
        std::vector<char> buffer(static_cast<std::size_t>(metadata.st_size));
        if (buffer.empty()) return {};
        const int bytes = fs.do_read(path, buffer.data(), buffer.size(), 0);
        if (bytes < 0) return {};
        return std::string(buffer.data(), static_cast<std::size_t>(bytes));
    }

    bool contains(const std::vector<std::string> & values, const std::string & value)
    {
        return std::find(values.begin(), values.end(), value) != values.end();
    }
}

CFS_TEST(filesystem_create_read_write_and_layout)
{
    cfs::test::TempVolume disk(8 * 1024 * 1024);
    FileSystem fs(std::make_unique<cfs::MmapVolume>(disk.path()));

    std::vector<std::string> entries;
    CFS_CHECK_EQ(fs.do_readdir("/", entries), 0);
    CFS_CHECK(entries.empty());

    CFS_CHECK_EQ(fs.do_mkdir("/dir", 0755), 0);
    cfs::stat metadata{};
    CFS_CHECK_EQ(fs.do_getattr("/dir", &metadata), 0);
    CFS_CHECK(S_ISDIR(metadata.st_mode));

    CFS_CHECK_EQ(fs.do_readdir("/", entries), 0);
    CFS_CHECK(contains(entries, "dir"));

    CFS_CHECK_EQ(fs.do_create("/dir/file", 0640), 0);
    CFS_CHECK_EQ(fs.do_create("/dir/file", 0640), -EEXIST);
    CFS_CHECK_EQ(fs.do_getattr("/dir/file", &metadata), 0);
    CFS_CHECK(S_ISREG(metadata.st_mode));
    CFS_CHECK_EQ(metadata.st_size, off_t(0));
    CFS_CHECK_EQ(metadata.st_mode & 0777, mode_t(0640));

    CFS_CHECK_EQ(fs.do_write("/dir/file", "hello", 5, 0), 5);
    CFS_CHECK_EQ(fs.do_getattr("/dir/file", &metadata), 0);
    CFS_CHECK_EQ(metadata.st_size, off_t(5));
    char buffer[32]{};
    CFS_CHECK_EQ(fs.do_read("/dir/file", buffer, 5, 0), 5);
    CFS_CHECK_EQ(std::string(buffer, 5), std::string("hello"));
    CFS_CHECK_EQ(fs.do_read("/dir/file", buffer, 10, 5), 0);
    CFS_CHECK_EQ(fs.do_getattr("/missing", &metadata), -ENOENT);
    CFS_CHECK_EQ(fs.do_getattr("/dir/./file", &metadata), 0);
    CFS_CHECK_EQ(fs.do_getattr("/dir/../dir/file", &metadata), 0);
}

CFS_TEST(filesystem_write_and_truncate)
{
    cfs::test::TempVolume disk(8 * 1024 * 1024);
    FileSystem fs(std::make_unique<cfs::MmapVolume>(disk.path()));
    CFS_CHECK_EQ(fs.do_create("/file", 0644), 0);

    std::string payload(3000, '\0');
    for (std::size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<char>(i % 251 + 1);
    CFS_CHECK_EQ(fs.do_write("/file", payload.data(), payload.size(), 0), int(payload.size()));
    CFS_CHECK_EQ(read_file(fs, "/file"), payload);

    CFS_CHECK_EQ(fs.do_truncate("/file", 100), 0);
    cfs::stat metadata{};
    CFS_CHECK_EQ(fs.do_getattr("/file", &metadata), 0);
    CFS_CHECK_EQ(metadata.st_size, off_t(100));
    CFS_CHECK_EQ(read_file(fs, "/file"), payload.substr(0, 100));

    CFS_CHECK_EQ(fs.do_truncate("/file", 0), 0);
    CFS_CHECK_EQ(fs.do_getattr("/file", &metadata), 0);
    CFS_CHECK_EQ(metadata.st_size, off_t(0));
    CFS_CHECK_EQ(fs.do_truncate("/file", 512), 0);
    const std::string zeroes = read_file(fs, "/file");
    CFS_CHECK_EQ(zeroes.size(), std::size_t(512));
    CFS_CHECK(std::all_of(zeroes.begin(), zeroes.end(), [](const char c) { return c == 0; }));
    char probe = 'X';
    CFS_CHECK_EQ(fs.do_read("/file", &probe, 1, 512), 0);
    CFS_CHECK_EQ(fs.do_write("/file", &probe, 0, 512), 0);
    CFS_CHECK_EQ(fs.do_getattr("/file", &metadata), 0);
    CFS_CHECK_EQ(metadata.st_size, off_t(512));
}

CFS_TEST(filesystem_rename_and_unlink)
{
    cfs::test::TempVolume disk(8 * 1024 * 1024);
    FileSystem fs(std::make_unique<cfs::MmapVolume>(disk.path()));
    CFS_CHECK_EQ(fs.do_mkdir("/a", 0755), 0);
    CFS_CHECK_EQ(fs.do_mkdir("/b", 0755), 0);
    CFS_CHECK_EQ(fs.do_create("/a/file", 0644), 0);
    CFS_CHECK_EQ(fs.do_write("/a/file", "payload", 7, 0), 7);
    CFS_CHECK_EQ(fs.do_create("/b/existing", 0644), 0);

    CFS_CHECK_EQ(fs.do_rename("/a/file", "/b/moved", 0), 0);
    cfs::stat metadata{};
    CFS_CHECK_EQ(fs.do_getattr("/a/file", &metadata), -ENOENT);
    CFS_CHECK_EQ(fs.do_getattr("/b/moved", &metadata), 0);
    CFS_CHECK_EQ(read_file(fs, "/b/moved"), std::string("payload"));
    CFS_CHECK_EQ(fs.do_rename("/b/moved", "/b/existing", 0), -EEXIST);

    CFS_CHECK_EQ(fs.do_unlink("/b/moved"), 0);
    CFS_CHECK_EQ(fs.do_getattr("/b/moved", &metadata), -ENOENT);
    CFS_CHECK_EQ(fs.do_unlink("/b/moved"), -ENOENT);
}

CFS_TEST(filesystem_rmdir_requires_an_empty_directory)
{
    cfs::test::TempVolume disk(8 * 1024 * 1024);
    FileSystem fs(std::make_unique<cfs::MmapVolume>(disk.path()));
    CFS_CHECK_EQ(fs.do_mkdir("/dir", 0755), 0);
    CFS_CHECK_EQ(fs.do_create("/dir/file", 0644), 0);
    CFS_CHECK_EQ(fs.do_rmdir("/dir"), -ENOTEMPTY);
    CFS_CHECK_EQ(fs.do_rmdir("/dir/file"), -ENOTDIR);
    CFS_CHECK_EQ(fs.do_rename("/dir/file", "/dir", 1), -EISDIR);
    CFS_CHECK_EQ(fs.do_rename("/dir/file", "/dir/file/sub", 1), -ENOTDIR);
    CFS_CHECK_EQ(fs.do_unlink("/dir/file"), 0);
    CFS_CHECK_EQ(fs.do_rmdir("/dir"), 0);
    cfs::stat metadata{};
    CFS_CHECK_EQ(fs.do_getattr("/dir", &metadata), -ENOENT);
    std::vector<std::string> entries;
    CFS_CHECK_EQ(fs.do_readdir("/", entries), 0);
    CFS_CHECK(!contains(entries, "dir"));
}

CFS_TEST(filesystem_chmod_chown_and_times)
{
    cfs::test::TempVolume disk(8 * 1024 * 1024);
    FileSystem fs(std::make_unique<cfs::MmapVolume>(disk.path()));
    CFS_CHECK_EQ(fs.do_create("/file", 0644), 0);

    CFS_CHECK_EQ(fs.do_chmod("/file", S_IFREG | 0600), 0);
    CFS_CHECK_EQ(fs.do_chown("/file", 1234, 5678), 0);
    timespec times[2]{};
    times[0] = { .tv_sec = 111111, .tv_nsec = 11 };
    times[1] = { .tv_sec = 222222, .tv_nsec = 22 };
    CFS_CHECK_EQ(fs.do_utimens("/file", times), 0);

    cfs::stat metadata{};
    CFS_CHECK_EQ(fs.do_getattr("/file", &metadata), 0);
    CFS_CHECK(S_ISREG(metadata.st_mode));
    CFS_CHECK_EQ(metadata.st_mode & 0777, mode_t(0600));
    CFS_CHECK_EQ(metadata.st_uid, uid_t(1234));
    CFS_CHECK_EQ(metadata.st_gid, gid_t(5678));
    CFS_CHECK_EQ(metadata.st_atim.tv_sec, time_t(111111));
    CFS_CHECK_EQ(metadata.st_atim.tv_nsec, long(11));
    CFS_CHECK_EQ(metadata.st_mtim.tv_sec, time_t(222222));
    CFS_CHECK_EQ(metadata.st_mtim.tv_nsec, long(22));
    CFS_CHECK(metadata.st_ctim.tv_sec > 0);
}

CFS_TEST(filesystem_fallocate_symlink_and_statfs)
{
    cfs::test::TempVolume disk(8 * 1024 * 1024);
    FileSystem fs(std::make_unique<cfs::MmapVolume>(disk.path()));

    CFS_CHECK_EQ(fs.do_access("/missing", F_OK), -ENOENT);
    CFS_CHECK_EQ(fs.do_create("/sparse", 0644), 0);
    CFS_CHECK_EQ(fs.do_fallocate("/sparse", 0, 0, 4096), 0);
    cfs::stat metadata{};
    CFS_CHECK_EQ(fs.do_getattr("/sparse", &metadata), 0);
    CFS_CHECK(S_ISREG(metadata.st_mode));
    CFS_CHECK_EQ(metadata.st_size, off_t(4096));
    CFS_CHECK_EQ(fs.do_access("/sparse", F_OK), 0);
    CFS_CHECK_EQ(fs.do_open("/sparse"), 0);
    CFS_CHECK_EQ(fs.do_open("/missing"), -ENOENT);

    CFS_CHECK_EQ(fs.do_symlink("some/target", "/link"), 0);
    CFS_CHECK_EQ(fs.do_getattr("/link", &metadata), 0);
    CFS_CHECK(S_ISLNK(metadata.st_mode));
    char target[64]{};
    CFS_CHECK_EQ(fs.do_readlink("/link", target, sizeof(target)), 0);
    CFS_CHECK_EQ(std::string(target), std::string("some/target"));
    CFS_CHECK_EQ(fs.do_readlink("/sparse", target, sizeof(target)), -EIO);

    const struct statvfs status = fs.do_fstat();
    CFS_CHECK_EQ(status.f_bsize, uint64_t(512));
    CFS_CHECK(status.f_blocks > 0);
    CFS_CHECK(status.f_bfree <= status.f_blocks);
    CFS_CHECK_EQ(fs.do_flush(), 0);
    std::vector<std::string> entries;
    CFS_CHECK_EQ(fs.do_readdir("/sparse", entries), -ENOTDIR);
}

CFS_TEST(filesystem_snapshot_creation_and_rollback_errors)
{
    cfs::test::TempVolume disk(8 * 1024 * 1024);
    FileSystem fs(std::make_unique<cfs::MmapVolume>(disk.path()));
    CFS_CHECK_EQ(fs.do_rollback("missing"), -ENOENT);
    CFS_CHECK_EQ(SnapshotMaintenance(fs).delete_snapshot("missing"), -ENOENT);
    CFS_CHECK_EQ(fs.do_snapshot("s1"), 0);
    CFS_CHECK_EQ(fs.do_snapshot("s1"), -EEXIST);
    std::vector<std::string> entries;
    CFS_CHECK_EQ(fs.do_readdir("/", entries), 0);
    CFS_CHECK(contains(entries, "s1"));
}

CFS_TEST(filesystem_snapshot_preserves_content_and_rolls_back)
{
    cfs::test::TempVolume disk(8 * 1024 * 1024);
    FileSystem fs(std::make_unique<cfs::MmapVolume>(disk.path()));
    CFS_CHECK_EQ(fs.do_create("/file", 0644), 0);
    CFS_CHECK_EQ(fs.do_write("/file", "version one", 11, 0), 11);
    CFS_CHECK_EQ(fs.do_snapshot("snap"), 0);
    CFS_CHECK_EQ(read_file(fs, "/file"), std::string("version one"));

    CFS_CHECK_EQ(fs.do_write("/file", "version two", 11, 0), 11);
    CFS_CHECK_EQ(fs.do_create("/after", 0644), 0);
    CFS_CHECK_EQ(read_file(fs, "/file"), std::string("version two"));

    CFS_CHECK_EQ(fs.do_rollback("snap"), 0);
    CFS_CHECK_EQ(read_file(fs, "/file"), std::string("version one"));
    cfs::stat metadata{};
    CFS_CHECK_EQ(fs.do_getattr("/after", &metadata), -ENOENT);
    CFS_CHECK_EQ(fs.do_write("/file", "new content", 11, 0), 11);
    CFS_CHECK_EQ(read_file(fs, "/file"), std::string("new content"));
}

CFS_TEST(filesystem_snapshot_cleanup)
{
    cfs::test::TempVolume disk(8 * 1024 * 1024);
    FileSystem fs(std::make_unique<cfs::MmapVolume>(disk.path()));
    CFS_CHECK_EQ(fs.do_create("/file", 0644), 0);
    CFS_CHECK_EQ(fs.do_write("/file", "data", 4, 0), 4);
    CFS_CHECK_EQ(fs.do_snapshot("snap"), 0);
    CFS_CHECK_EQ(SnapshotMaintenance(fs).delete_snapshot("snap"), 0);
    cfs::stat metadata{};
    CFS_CHECK_EQ(fs.do_getattr("/snap", &metadata), -ENOENT);
    CFS_CHECK_EQ(read_file(fs, "/file"), std::string("data"));
}


CFS_TEST(filesystem_state_survives_reopen)
{
    cfs::test::TempVolume disk(8 * 1024 * 1024);
    {
        FileSystem fs(std::make_unique<cfs::MmapVolume>(disk.path()));
        CFS_CHECK_EQ(fs.do_mkdir("/dir", 0755), 0);
        CFS_CHECK_EQ(fs.do_create("/dir/file", 0644), 0);
        CFS_CHECK_EQ(fs.do_write("/dir/file", "persisted", 9, 0), 9);
        CFS_CHECK_EQ(fs.do_flush(), 0);
    }
    {
        FileSystem fs(std::make_unique<cfs::MmapVolume>(disk.path()));
        cfs::stat metadata{};
        CFS_CHECK_EQ(fs.do_getattr("/dir/file", &metadata), 0);
        CFS_CHECK_EQ(metadata.st_size, off_t(9));
        CFS_CHECK_EQ(read_file(fs, "/dir/file"), std::string("persisted"));
        std::vector<std::string> entries;
        CFS_CHECK_EQ(fs.do_readdir("/dir", entries), 0);
        CFS_CHECK(contains(entries, "file"));
    }
}

CFS_TEST(filesystem_snapshot_protection_survives_reopen)
{
    for (int operation = 0; operation < 5; ++operation) {
        cfs::test::TempVolume disk(8 * 1024 * 1024);
        {
            FileSystem fs(std::make_unique<MmapVolume>(disk.path()));
            CFS_CHECK_EQ(fs.do_snapshot("saved"), 0);
            CFS_CHECK_EQ(fs.do_mkdir("/live", 0755), 0);
            switch (operation) {
            case 0: fs.do_unlink("/saved"); break;
            case 1: fs.do_rmdir("/saved"); break;
            case 2: fs.do_rename("/saved", "/live/sub", 0); break;
            case 3: fs.do_rename("/live", "/saved", 1); break;
            case 4: fs.do_rollback("live"); break;
            }
        }
        FileSystem reopened(std::make_unique<MmapVolume>(disk.path()));
        cfs::stat st{};
        CFS_CHECK_EQ(reopened.do_getattr("/live", &st), 0);
        CFS_CHECK_EQ(reopened.do_getattr("/live/sub", &st), -ENOENT);
        CFS_CHECK_EQ(SnapshotMaintenance(reopened).delete_snapshot("saved"), 0);
    }
}

CFS_TEST(filesystem_names_round_trip)
{
    cfs::test::TempVolume disk(8 * 1024 * 1024);
    {
        FileSystem fs(std::make_unique<MmapVolume>(disk.path()));
        CFS_CHECK_EQ(fs.do_create("/a b", 0644), 0);
        CFS_CHECK_EQ(fs.do_write("/a b", "x", 1, 0), 1);
        CFS_CHECK_EQ(fs.do_create("/ab", 0644), 0);
        CFS_CHECK_EQ(fs.do_snapshot("my copy"), 0);
        fs.do_snapshot("bad/name");
    }
    FileSystem fs(std::make_unique<MmapVolume>(disk.path()));
    CFS_CHECK_EQ(read_file(fs, "/my copy/a b"), std::string("x"));
    CFS_CHECK_EQ(read_file(fs, "/ab"), std::string());
    std::vector<std::string> entries;
    CFS_CHECK_EQ(fs.do_readdir("/", entries), 0);
    CFS_CHECK(!contains(entries, "bad/name"));
}

CFS_TEST(filesystem_rename_into_descendant_preserves_tree)
{
    cfs::test::TempVolume disk(8 * 1024 * 1024);
    {
        FileSystem fs(std::make_unique<MmapVolume>(disk.path()));
        CFS_CHECK_EQ(fs.do_mkdir("/a", 0755), 0);
        CFS_CHECK_EQ(fs.do_mkdir("/a/b", 0755), 0);
        CFS_CHECK_EQ(fs.do_rename("/a", "/a/b/c", 1), -EINVAL);
    }
    FileSystem fs(std::make_unique<MmapVolume>(disk.path()));
    cfs::stat st{};
    CFS_CHECK_EQ(fs.do_getattr("/a/b", &st), 0);
}

CFS_TEST(filesystem_nonempty_directories_cannot_be_discarded)
{
    for (bool rename : {false, true}) {
        cfs::test::TempVolume disk(8 * 1024 * 1024);
        {
            FileSystem fs(std::make_unique<MmapVolume>(disk.path()));
            CFS_CHECK_EQ(fs.do_mkdir("/src", 0755), 0);
            CFS_CHECK_EQ(fs.do_mkdir("/dst", 0755), 0);
            CFS_CHECK_EQ(fs.do_create("/dst/file", 0644), 0);
            CFS_CHECK_EQ(fs.do_write("/dst/file", "keep", 4, 0), 4);
            if (rename) {
                CFS_CHECK_EQ(fs.do_rename("/src", "/dst", 1), -ENOTEMPTY);
            } else {
                CFS_CHECK_EQ(fs.do_unlink("/dst"), -EISDIR);
            }
        }
        FileSystem fs(std::make_unique<MmapVolume>(disk.path()));
        CFS_CHECK_EQ(read_file(fs, "/dst/file"), std::string("keep"));
        cfs::stat st{};
        CFS_CHECK_EQ(fs.do_getattr("/src", &st), 0);
    }
}

CFS_TEST(filesystem_replace_reclaims_old_file)
{
    cfs::test::TempVolume disk(8 * 1024 * 1024);
    FileSystem fs(std::make_unique<MmapVolume>(disk.path()));
    CFS_CHECK_EQ(fs.do_create("/src", 0644), 0);
    CFS_CHECK_EQ(fs.do_create("/dst", 0644), 0);
    CFS_CHECK_EQ(fs.do_write("/dst", "old", 3, 0), 3);
    CFS_CHECK_EQ(fs.do_write("/src", "new", 3, 0), 3);
    const auto before = fs.do_fstat();
    CFS_CHECK_EQ(fs.do_rename("/src", "/dst", 1), 0);
    CFS_CHECK_EQ(read_file(fs, "/dst"), std::string("new"));
    CFS_CHECK_EQ(fs.do_flush(), 0);
    const auto after = fs.do_fstat();
    CFS_CHECK(after.f_bfree > before.f_bfree);
    // Recount from reachability independently of the live allocation counter.
    const auto report = SnapshotMaintenance(fs).repair();
    CFS_CHECK_EQ(report.missing_allocations, std::uint64_t(0));
    CFS_CHECK_EQ(fs.do_fstat().f_bfree, after.f_bfree);
}

CFS_TEST(filesystem_public_operations_are_serialised_by_the_root_lock)
{
    cfs::test::TempVolume disk(8 * 1024 * 1024);
    FileSystem fs(std::make_unique<MmapVolume>(disk.path()));
    constexpr int thread_count = 4;
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < thread_count; ++t) {
        threads.emplace_back([&fs, &failures, t] {
            const std::string directory = "/thread-" + std::to_string(t);
            const std::string file = directory + "/file";
            if (fs.do_mkdir(directory, 0755) != 0) ++failures;
            if (fs.do_create(file, 0644) != 0) ++failures;
            for (int i = 0; i < 8; ++i) {
                const std::string payload(64, static_cast<char>('a' + t));
                if (fs.do_write(file, payload.data(), payload.size(), 0)
                    != static_cast<int>(payload.size())) ++failures;
                char actual[64]{};
                if (fs.do_read(file, actual, sizeof(actual), 0)
                    != static_cast<int>(payload.size())) ++failures;
                if (std::string(actual, sizeof(actual)) != payload) ++failures;
            }
        });
    }
    for (auto & thread : threads) thread.join();
    CFS_CHECK_EQ(failures.load(), 0);
    for (int t = 0; t < thread_count; ++t) {
        CFS_CHECK_EQ(read_file(fs, "/thread-" + std::to_string(t) + "/file"),
            std::string(64, static_cast<char>('a' + t)));
    }
}

CFS_TEST(filesystem_regrowth_survives_reopen_and_preserves_snapshot)
{
    cfs::test::TempVolume disk(8 * 1024 * 1024);
    {
        FileSystem fs(std::make_unique<MmapVolume>(disk.path()));
        CFS_CHECK_EQ(fs.do_create("/file", 0644), 0);
        CFS_CHECK_EQ(fs.do_write("/file", "old secret", 10, 0), 10);
        CFS_CHECK_EQ(fs.do_snapshot("before"), 0);
        CFS_CHECK_EQ(fs.do_truncate("/file", 3), 0);
        CFS_CHECK_EQ(fs.do_truncate("/file", 1025), 0);
        CFS_CHECK_EQ(fs.do_flush(), 0);
    }
    FileSystem fs(std::make_unique<MmapVolume>(disk.path()));
    CFS_CHECK(read_file(fs, "/file") == "old" + std::string(1022, '\0'));
    CFS_CHECK_EQ(fs.do_rollback("before"), 0);
    CFS_CHECK_EQ(read_file(fs, "/file"), std::string("old secret"));
}

CFS_TEST(filesystem_negative_offsets)
{
    cfs::test::TempVolume disk(8 * 1024 * 1024);
    FileSystem fs(std::make_unique<MmapVolume>(disk.path()));
    CFS_CHECK_EQ(fs.do_create("/file", 0644), 0);
    char byte{};
    CFS_CHECK_EQ(fs.do_read("/file", &byte, 1, -1), -EINVAL);
    CFS_CHECK_EQ(fs.do_write("/file", "x", 1, -1), -EINVAL);
    CFS_CHECK_EQ(fs.do_truncate("/file", -1), -EINVAL);
    CFS_CHECK_EQ(fs.do_fallocate("/file", 0644, -1, 2), -EINVAL);
}

CFS_TEST(filesystem_invalid_ranges_leave_data_unchanged)
{
    cfs::test::TempVolume disk(8 * 1024 * 1024);
    FileSystem fs(std::make_unique<MmapVolume>(disk.path()));
    CFS_CHECK_EQ(fs.do_create("/file", 0644), 0);
    CFS_CHECK_EQ(fs.do_write("/file", "abc", 3, 0), 3);
    CFS_CHECK_EQ(fs.do_fallocate("/file", 0644, 2, -1), -EINVAL);
    CFS_CHECK_EQ(fs.do_fallocate("/file", 0644, INT64_MAX, 1), -EFBIG);
    CFS_CHECK_EQ(fs.do_write("/file", "x", 1, INT64_MAX), -EFBIG);
    CFS_CHECK_EQ(read_file(fs, "/file"), std::string("abc"));
}

CFS_TEST(filesystem_same_path_rename_validates_source_and_flags)
{
    test::TempVolume disk(1024 * 1024);
    FileSystem fs(std::make_unique<MmapVolume>(disk.path()));
    CFS_CHECK_EQ(fs.do_rename("/missing", "/missing", 1), -ENOENT);
    CFS_CHECK_EQ(fs.do_create("/file", 0644), 0);
    CFS_CHECK_EQ(fs.do_rename("/file", "/file", 2), -EINVAL);
    CFS_CHECK_EQ(fs.do_rename("/file", "/./file", 1), 0);
    CFS_CHECK_EQ(fs.do_rename("/file", "/file", 0), -EEXIST);
}

CFS_TEST(filesystem_embedded_nul_cannot_corrupt_directory_entries)
{
    test::TempVolume disk(1024 * 1024);
    const std::string bad("/file\0suffix", 12);
    {
        FileSystem fs(std::make_unique<MmapVolume>(disk.path()));
        CFS_CHECK_EQ(fs.do_create("/file", 0644), 0);
        CFS_CHECK_EQ(fs.do_write("/file", "safe", 4, 0), 4);
        // Reclaim obsolete blocks from setup before checking rejected operations.
        CFS_CHECK_EQ(fs.do_flush(), 0);
        CFS_CHECK(SnapshotMaintenance(fs).check().ok());
        CFS_CHECK_EQ(fs.do_create(bad, 0644), -EINVAL);
        CFS_CHECK_EQ(fs.do_mkdir(bad, 0755), -EINVAL);
        CFS_CHECK_EQ(fs.do_symlink("/file", bad), -EINVAL);
        CFS_CHECK_EQ(fs.do_rename("/file", bad, 1), -EINVAL);
        CFS_CHECK_EQ(fs.do_unlink(bad + "/../file"), -EINVAL);
    }
    FileSystem reopened(std::make_unique<MmapVolume>(disk.path()));
    CFS_CHECK_EQ(read_file(reopened, "/file"), std::string("safe"));
    CFS_CHECK(SnapshotMaintenance(reopened).check().ok());
}

CFS_TEST_MAIN()
