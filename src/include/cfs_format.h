#ifndef CFS_FORMAT_H
#define CFS_FORMAT_H

#include <cstdint>
#include <stdexcept>
#include <vector>
#include <sys/stat.h>
#include <unistd.h>

namespace cfs
{
    struct stat {
        dev_t       st_dev;         /* ID of device containing file */
        ino_t       st_ino;         /* Inode number */
        mode_t      st_mode;        /* File type and mode */
        char _reserved_[4];
        nlink_t     st_nlink;       /* Number of hard links */
        uid_t       st_uid;         /* User ID of owner */
        gid_t       st_gid;         /* Group ID of owner */
        dev_t       st_rdev;        /* Device ID (if special file) */
        off_t       st_size;        /* Total size, in bytes */
        blksize_t   st_blksize;     /* Block size for Volume I/O */
        blkcnt_t    st_blocks;      /* Number of 512 B blocks allocated */
        timespec    st_atim;        /* Time of last access */
        timespec    st_mtim;        /* Time of last modification */
        timespec    st_ctim;        /* Time of last status change */
    };
    constexpr uint64_t stat_size = 120;
    static_assert(sizeof(stat) == stat_size);

    constexpr uint64_t cfs_magic_number = 0xCFADBEEF20251216;
    constexpr uint64_t cfs_magic_number_complement = ~cfs_magic_number;
    constexpr uint64_t cfs_header_size = 512;

    constexpr auto cfs_implementation_version = CFS_IMPLEMENT_VERSION;
    constexpr auto cfs_standard_version = CFS_STANDARD_VERSION;

    /// Each volume has eight independent copies of this 512-byte record,
    /// split into two banks.  A bank owns two copies at the front and two at
    /// the back; updates only touch the bank that is not current, so a crash
    /// can leave a partial new bank but never damages the last durable one.
    /// The checksum covers the whole record with the checksum field zeroed;
    /// generation increases on every committed header update.
    struct Superblock
    {
        uint64_t magic;
        uint64_t generation;
        uint64_t checksum;
        uint32_t format_version;
        uint32_t header_size;

        struct StaticInfo {
            char label [64];
            uint64_t block_size;
            uint64_t blocks; // block numbers
            uint64_t data_bitmap_start;
            uint64_t data_bitmap_end;
            uint64_t data_bitmap_backup_start;
            uint64_t data_bitmap_backup_end;
            uint64_t data_block_attribute_table_start;
            uint64_t data_block_attribute_table_end;
            /// One CRC64 per attribute page. These blocks are part of the
            /// layout and are never treated as attribute pages themselves.
            uint64_t attribute_checksum_start;
            uint64_t attribute_checksum_end;
            uint64_t data_table_start;
            uint64_t data_table_end;
            uint64_t journal_start;
            uint64_t journal_end;
        };
        StaticInfo static_info;

        struct RuntimeInfo {
            uint64_t last_allocated_block;
            uint64_t root_inode_pointer;
        };
        RuntimeInfo runtime_info;

        uint64_t _reserved[36];
    };
    static_assert(sizeof(Superblock) == cfs_header_size, "Faulty header size");
    constexpr uint64_t cfs_minimum_size = 1024 * 1024 * 1;
    constexpr uint32_t cfs_disk_format_version = 4;
    constexpr uint64_t cfs_header_copies_per_side = 4;
    constexpr uint64_t cfs_header_copies = cfs_header_copies_per_side * 2;
    constexpr uint64_t cfs_header_banks = 2;
    constexpr uint64_t cfs_header_copies_per_bank = cfs_header_copies / cfs_header_banks;
    constexpr uint64_t cfs_header_copies_per_bank_per_side = cfs_header_copies_per_bank / 2;

    /// Block holding copy @p slot (0..copies_per_bank-1) of @p bank.
    [[nodiscard]] constexpr uint64_t header_copy_block(
        const uint64_t bank, const uint64_t slot, const uint64_t blocks) noexcept
    {
        return slot < cfs_header_copies_per_bank_per_side
            ? bank * cfs_header_copies_per_bank_per_side + slot
            : blocks - cfs_header_copies_per_side
                + bank * cfs_header_copies_per_bank_per_side
                + (slot - cfs_header_copies_per_bank_per_side);
    }

    /// Compute/seal the checksum of one superblock copy.
    [[nodiscard]] uint64_t superblock_checksum(const Superblock & superblock) noexcept;
    void seal_superblock(Superblock & superblock) noexcept;

    enum BlockStatus : uint8_t {
        Available = 0x00,
        SnapshotEntryPoint = 0x01,
        SnapshotBlock = 0x02,
        Reserved = 0x03,
    };

    enum BlockType : uint8_t {
        CowRedundancy = 0x00,
        IndexNode = 0x01,
        PointerBlock = 0x02,
        StorageBlock = 0x03,
    };

    constexpr uint64_t cfs_block_attribute_size = 4;
    struct BlockAttribute {
        uint32_t block_status:2;    // => BlockStatus
        uint32_t block_type:2;      // => BlockType
        /// Set once the block's checksum has been committed. Zero alone is no
        /// longer evidence that a block is a fresh allocation: a sealed block
        /// may legitimately hash to zero. Fresh allocations clear this bit.
        uint32_t checksum_sealed:1;
        uint32_t allocation_oom_scan_per_refresh_count:4;
        uint32_t block_checksum:22;
        uint32_t _reserved:1;
    };
    static_assert(sizeof(BlockAttribute) == cfs_block_attribute_size, "Faulty attribute size");

    /// Independent seal for one block-attribute page. An all-zero seal is
    /// never valid; a cleared checksum cannot make an attribute page trusted.
    constexpr uint64_t cfs_attribute_page_magic = 0x4346534154545253ULL; // CFSATTRS
    struct AttributePageSeal {
        uint64_t magic;
        uint64_t checksum;
    };
    static_assert(sizeof(AttributePageSeal) == 16);

    /// The first two journal blocks are independent, checksummed copies of
    /// the transaction header. Payload starts after both copies: a dense
    /// uint64_t block index array followed by that many full block images.
    ///
    /// A transaction first writes Prepared to both copies, then Committed to
    /// both. Only after both Committed copies are durable may home blocks be
    /// overwritten. Consequently an older Clean copy can never survive a
    /// partially checkpointed transaction: recovery either finds a Committed
    /// copy, a Prepared (never committed) copy, or reports invalid state.
    constexpr uint64_t cfs_journal_magic = 0x43465357414C4A32ULL; // CFSWALJ2
    constexpr uint32_t cfs_journal_format_version = 2;
    constexpr uint64_t cfs_journal_header_blocks = 2;
    enum JournalState : uint32_t {
        JournalClean = 0,
        JournalCommitted = 1,
        JournalPrepared = 2,
    };
    struct JournalSuperblock {
        uint64_t magic;
        uint32_t version;
        uint32_t header_size;
        uint64_t sequence;
        uint64_t block_count;
        uint64_t payload_bytes;
        uint64_t payload_checksum;
        uint32_t state;
        uint32_t _reserved;
        uint64_t header_checksum;
    };
    static_assert(sizeof(JournalSuperblock) <= cfs_header_size);

    [[nodiscard]] uint64_t journal_header_checksum(const JournalSuperblock & header) noexcept;
    void seal_journal_header(JournalSuperblock & header) noexcept;
    [[nodiscard]] bool journal_header_is_valid(const JournalSuperblock & header) noexcept;

    constexpr uint64_t cfs_snapshot_bitmap_magic = 0x434653424D415031ULL; // CFSBMAP1
    struct SnapshotBitmapFooter {
        uint64_t magic;
        uint64_t bitmap_bytes;
        uint64_t bitmap_checksum;
    };

    /// Non-owning view over the on-disk inode layout: metadata followed by level-1 indexes.
    class InodeLayout {
    public:
        stat * metadata = nullptr;
        uint64_t * level1_indexes = nullptr;
        uint64_t level1_capacity = 0;

        void convert(char * data, const uint64_t block_size)
        {
            if (block_size <= sizeof(stat)) {
                throw std::invalid_argument("block size too small for inode layout");
            }
            level1_capacity = (block_size - sizeof(stat)) / sizeof(uint64_t);
            metadata = reinterpret_cast<stat *>(data);
            level1_indexes = reinterpret_cast<uint64_t *>(data + sizeof(stat));
        }
    };
}

#endif // CFS_FORMAT_H
