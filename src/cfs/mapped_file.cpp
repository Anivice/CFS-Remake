#include "mapped_file.h"
#include <sys/mman.h>
#include <sys/file.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include "utils.h"

#include <cerrno>
#include <cstring>
#include <string>

namespace cfs::io
{
    MappedFile::~MappedFile() noexcept
    {
        try {
            close();
        }
        catch (std::exception & e) {
            elog(e.what(), "\n");
        }
        catch (...) {
            elog("Cannot sync file\n");
        }
    }

    void MappedFile::open(const std::string& file)
    {
        fd = ::open(file.c_str(), O_RDWR);
        if (fd == -1) {
            throw error::FileOpenError("invalid fd returned by ::open(\"", file, "\", O_RDWR)");
        }
        // The root gate only covers one Volume instance. An advisory lock on
        // the image inode covers independent opens, mounts, CLI and offline
        // repair. It is acquired before mmap or any replay/modification and is
        // released automatically when the descriptor closes (including a
        // crashed process).
        if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
            const int err = errno;
            ::close(fd);
            fd = -1;
            if (err == EWOULDBLOCK || err == EAGAIN) {
                throw error::FileOpenError("CFS image is already owned by another writable opener: ", file);
            }
            throw error::FileOpenError("flock failed for file ", file, ": ", std::strerror(err));
        }

        struct stat st = { };
        if (fstat(fd, &st) == -1) {
            const int err = errno;
            ::close(fd);
            fd = -1;
            throw error::FileOpenError("fstat failed for file ", file, ": ", std::strerror(err));
        }

        // Private, writable staging pages. Nothing reaches the file until
        // sync() explicitly writes the requested range with pwrite().
        data_ = static_cast<char*>(::mmap(nullptr, st.st_size, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0));

        if (data_ == MAP_FAILED) {
            const int err = errno;
            ::close(fd);
            fd = -1;
            throw error::FileOpenError("MappedFile failed for file ", file, ": ", std::strerror(err));
        }

        size_ = st.st_size;
    }

    void MappedFile::close()
    {
        if (data_ != MAP_FAILED)
        {
            ::munmap(data_, size_);
            ::close(fd);
            data_ = MAP_FAILED;
            fd = -1;
        }
    }

    void MappedFile::sync(const std::uint64_t offset, const std::uint64_t length)
    {
        cfs_assert_simple(offset <= size_ && length <= size_ - offset);
        if (length == 0) return;

        // MAP_PRIVATE pages are the volatile staging buffer. sync() copies the
        // requested range with pwrite; barrier() orders it with fsync.
        const char * source = static_cast<const char *>(data_) + offset;
        std::uint64_t done = 0;
        while (done < length) {
            const ssize_t written = ::pwrite(fd, source + done, length - done,
                static_cast<off_t>(offset + done));
            if (written < 0) {
                if (errno == EINTR) continue;
                throw std::runtime_error(std::string("pwrite failed: ") + std::strerror(errno));
            }
            if (written == 0) {
                throw std::runtime_error("pwrite wrote zero bytes");
            }
            done += static_cast<std::uint64_t>(written);
        }
    }

    void MappedFile::barrier()
    {
        if (::fsync(fd) != 0) {
            throw std::runtime_error(std::string("fsync failed: ") + std::strerror(errno));
        }
    }
}
