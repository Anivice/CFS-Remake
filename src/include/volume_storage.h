#ifndef CFS_VOLUME_STORAGE_H
#define CFS_VOLUME_STORAGE_H

#include <cstdint>

namespace cfs
{
    /// Byte-addressed working storage owned by a Volume.
    ///
    /// A storage implementation provides one stable, writable byte range and
    /// knows how to persist a byte range on its own medium.  It does not know
    /// about CFS blocks, superblocks or file-system operations.
    class VolumeStorage
    {
    public:
        VolumeStorage() = default;
        virtual ~VolumeStorage() = default;

        VolumeStorage(const VolumeStorage &) = delete;
        VolumeStorage & operator=(const VolumeStorage &) = delete;

        /// Size of the addressable storage in bytes.
        [[nodiscard]] virtual std::uint64_t size() const noexcept = 0;

        /// Stable writable storage.  The pointer is valid until this storage is destroyed.
        [[nodiscard]] virtual char * data() noexcept = 0;

        /// Persist the byte range [offset, offset + length).
        /// The Volume is responsible for translating block indexes into byte ranges.
        virtual void sync(std::uint64_t offset, std::uint64_t length) = 0;

        /// Make previously sync()ed ranges durable before a later phase.
        virtual void barrier() { }
    };
}

#endif // CFS_VOLUME_STORAGE_H
