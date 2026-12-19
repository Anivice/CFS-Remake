#ifndef CFS_TEST_FIXTURES_H
#define CFS_TEST_FIXTURES_H

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fcntl.h>
#include <stdexcept>
#include <string>
#include <unistd.h>

#include "block_allocator.h"
#include "block_attribute_table.h"
#include "block_bitmap.h"
#include "format.h"
#include "journal.h"
#include "mapped_file.h"
#include "mmap_volume.h"
#include "volume.h"

namespace cfs::test
{
    /// A unique temporary directory that is removed together with its contents.
    class TempDirectory
    {
        std::string path_;

    public:
        TempDirectory()
        {
            char pattern[] = "/tmp/cfs-test-XXXXXX";
            const char * created = ::mkdtemp(pattern);
            if (created == nullptr) {
                throw std::runtime_error(std::string("mkdtemp failed: ") + std::strerror(errno));
            }
            path_ = created;
        }

        ~TempDirectory()
        {
            std::error_code error;
            std::filesystem::remove_all(path_, error);
        }

        TempDirectory(const TempDirectory &) = delete;
        TempDirectory & operator=(const TempDirectory &) = delete;

        [[nodiscard]] const std::string & path() const noexcept { return path_; }
    };

    /// A formatted CFS volume image in a private temporary directory.
    class TempVolume
    {
        TempDirectory directory_;
        std::string path_;

    public:
        explicit TempVolume(const uint64_t size = 8ull * 1024 * 1024,
                            const uint64_t block_size = 512,
                            const std::string & label = "test",
                            const uint64_t journal_blocks = 0)
            : path_(directory_.path() + "/volume.img")
        {
            const int fd = ::open(path_.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600);
            if (fd < 0) {
                throw std::runtime_error(std::string("open temporary volume failed: ") + std::strerror(errno));
            }
            const int truncate_result = ::ftruncate(fd, static_cast<off_t>(size));
            const int saved_errno = errno;
            ::close(fd);
            if (truncate_result != 0) {
                throw std::runtime_error(std::string("ftruncate temporary volume failed: ") + std::strerror(saved_errno));
            }
            {
                cfs::io::MappedFile image(path_);
                static_cast<void>(cfs::make_cfs(image.data(), image.size(), block_size, label, journal_blocks));
                image.sync(0, image.size());
                image.barrier();
            }
        }

        [[nodiscard]] const std::string & path() const noexcept { return path_; }
        [[nodiscard]] const TempDirectory & directory() const noexcept { return directory_; }
    };

    /// The usual stack of low-level volume services, wired together in dependency order.
    struct VolumeStack
    {
        cfs::MmapVolume volume;
        cfs::Journal journal;
        cfs::MirroredBlockBitmap bitmap;
        cfs::BlockAttributeTable attributes;
        cfs::BlockAllocator allocator;

        explicit VolumeStack(const std::string & path)
            : volume(path),
              journal(&volume),
              bitmap(&volume, &journal),
              attributes(&volume, &journal),
              allocator(&bitmap, &volume.header, &attributes, &journal)
        { }
    };

    inline uint64_t data_block_count(const cfs::Volume & volume) noexcept
    {
        return volume.static_info_.data_table_end - volume.static_info_.data_table_start;
    }

    /// Count allocated data blocks, optionally filtering by block type.
    inline uint64_t count_allocated(cfs::BlockAllocator & allocator, const cfs::Volume & volume)
    {
        uint64_t count = 0;
        for (uint64_t i = 0; i < data_block_count(volume); ++i) {
            if (allocator.is_allocated(i)) ++count;
        }
        return count;
    }
}

#endif // CFS_TEST_FIXTURES_H
