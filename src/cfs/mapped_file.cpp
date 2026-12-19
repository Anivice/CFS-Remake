#include "mapped_file.h"
#include <sys/mman.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include "utils.h"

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

        struct stat st = { };
        if (fstat(fd, &st) == -1) {
            throw error::FileOpenError("fstat failed for file ", file);
        }

        // Map the entire file into virtual address space
        data_ = static_cast<char*>(::mmap(nullptr, st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));

        if (data_ == MAP_FAILED) {
            throw error::FileOpenError("MappedFile failed for file ", file);
        }

        size_ = st.st_size;
    }

    void MappedFile::close()
    {
        if (data_ != MAP_FAILED)
        {
            cfs_assert_simple(::munmap(data_, size_) == 0);
            ::close(fd);
            data_ = MAP_FAILED;
        }
    }

    void MappedFile::sync(const std::uint64_t offset, const std::uint64_t length)
    {
        cfs_assert_simple(offset <= size_ && length <= size_ - offset);

        if (length == 0) {
            return;
        }

        const auto page_size = static_cast<std::uint64_t>(::sysconf(_SC_PAGESIZE));
        const auto page_mask = page_size - 1;
        const std::uint64_t begin = offset & ~page_mask;
        const std::uint64_t aligned_end = (offset + length + page_mask) & ~page_mask;
        const std::uint64_t end = aligned_end < size_ ? aligned_end : size_;

        cfs_assert_simple(::msync(static_cast<char *>(data_) + begin, end - begin, MS_SYNC) == 0);
    }
}
