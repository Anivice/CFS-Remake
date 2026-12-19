#ifndef CFS_MAPPED_FILE_H
#define CFS_MAPPED_FILE_H

#include "error.h"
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

        /// close the file
        /// @throws cfs::error::assertion_failed Can't sync or unmap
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

        /// sync data
        /// @throws cfs::error::assertion_failed Can't sync or unmap
        void sync();
    };
}

#endif //CFS_MAPPED_FILE_H
