#ifndef CFS_MAPPED_FILE_H
#define CFS_MAPPED_FILE_H

#include "error.h"
#include <cstdint>
#include <sys/mman.h>

/// Cannot open file
make_simple_error_class(FileOpenError);

namespace cfs::io
{
    /// Memory-mapped file
    class MappedFile
    {
        int fd = -1;
        void * data_ = MAP_FAILED;
        unsigned long long int size_ = 0;
    public:
        MappedFile() noexcept = default;

        MappedFile(const MappedFile &) = delete;
        MappedFile(MappedFile &&) = delete;
        MappedFile & operator=(const MappedFile &) = delete;
        MappedFile & operator=(MappedFile &&) = delete;

        /// open the file
        /// @param file path to file
        /// @throws cfs::error::FileOpenError Cannot map file
        explicit MappedFile(const std::string & file) { open(file); }

        ~MappedFile() noexcept;

        /// open the file
        /// @param file path to file
        /// @throws cfs::error::FileOpenError Cannot map file
        void open(const std::string & file);

        /// close the file without syncing. Volume is responsible for persisting its dirty blocks.
        /// @throws cfs::error::assertion_failed Can't unmap
        void close();

        /// Get mapped file array
        /// @return File array
        [[nodiscard]] char * data() const noexcept { return (char*)data_; }

        /// Get array size
        /// @return array size
        [[nodiscard]] unsigned long long int size() const noexcept { return size_; }

        /// Get file descriptor for this disk file
        /// @return file descriptor for this disk file
        [[nodiscard]] int get_fd() const noexcept { return fd; }

        /// Sync the byte range [offset, offset + length) only. Page alignment is
        /// handled here because mmap backends may expose smaller blocks than a page.
        /// @throws cfs::error::assertion_failed Can't sync
        void sync(std::uint64_t offset, std::uint64_t length);

        /// Flush all writes performed by sync() to the backing file.
        void barrier();
    };
}

#endif //CFS_MAPPED_FILE_H
