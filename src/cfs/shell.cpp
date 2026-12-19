#include "shell.h"

#include "command_template.h"
#include "line_editor.h"
#include "mapped_file.h"
#include "colors.h"
#include "cfs_command.h"
#include "error.h"
#include "filesystem.h"
#include "format.h"
#include "path.h"
#include "utils.h"
#include "version.h"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <ranges>
#include <sstream>
#include <string>
#include <vector>
#include <fcntl.h>
#include <unistd.h>
std::string print_attribute(const uint32_t val)
{
    cfs::BlockAttribute attr{};
    std::memcpy(&attr, &val, sizeof(attr));
    std::stringstream ss;
    ss << "     Status:             ";
    switch (attr.block_status) {
        case cfs::BlockStatus::Available: ss << "Normal"; break;
        case cfs::BlockStatus::SnapshotEntryPoint: ss << "Snapshot Entry Point"; break;
        case cfs::BlockStatus::SnapshotBlock: ss << "Snapshot Regular Block"; break;
        default: ss << "Unknown (Possibly corruption)"; break;
    }
    ss << "\n";

    ss << "     Type:               ";
    switch (attr.block_type) {
        case cfs::BlockType::IndexNode: ss << "Index"; break;
        case cfs::BlockType::PointerBlock: ss << "Pointer"; break;
        case cfs::BlockType::StorageBlock: ss << "Storage"; break;
        case cfs::BlockType::CowRedundancy: ss << "Redundancy"; break;
        default: ss << "Unknown (Possibly corruption)"; break;
    }
    ss << "\n";

    ss << "     Age:                " << std::dec << attr.allocation_oom_scan_per_refresh_count << " cycles\n";
    ss << "     CHECKSUM22:         " << std::hex << std::setw(6) << std::setfill('0') << attr.block_checksum << "\n";
    return ss.str();
}

namespace cfs
{
    std::vector<std::string> Shell::ls_under_pwd_of_cfs(const std::string &)
    {
        std::vector<std::string> vec;
        fs_.do_readdir(cwd_, vec);
        return vec;
    }

    void Shell::help()
    {
#ifdef CFS_COMMAND_UTILITY
        std::cout << cfs::command::command_template.get_help();
#endif
    }

    void Shell::help_at(const std::vector<std::string> &vec)
    {
#ifdef CFS_COMMAND_UTILITY
        try {
            const std::vector help_path(vec.begin() + 1, vec.end());
            std::ranges::for_each(help_path, [](const auto & v) { std::cout << v << " "; });
            std::cout << ": " << cfs::command::command_template.get_help(help_path) << std::endl;
        } catch (std::exception & e) {
            elog(e.what(), "\n");
        }
#endif
    }

    void Shell::version()
    {
        std::cout.write(reinterpret_cast<const char *>(version_text), version_text_len);
        std::cout << std::endl;
    }

    void Shell::debug_cat_bitmap()
    {
        ilog("Bitmap for the whole Volume:\n");
        const auto col = utils::get_screen_row_col().second;
        const auto fs_bitmap_size =
            fs_.cfs_basic_filesystem_->static_info_.data_table_end - fs_.cfs_basic_filesystem_->static_info_.data_table_start;
        for (uint64_t i = 0; i < fs_bitmap_size; i++)
        {
            if (i != 0 && i % col == 0) {
                std::cout << "\n";
            }

            auto show_bit = [](const uint32_t attr) {
                switch (attr)
                {
                    case BlockType::IndexNode:
                        std::cout << color::color(0,0,5) << "I" << color::no_color();
                        break;
                    case BlockType::PointerBlock:
                        std::cout << color::color(0,5,0) << "P" << color::no_color();
                        break;
                    case BlockType::StorageBlock:
                        std::cout << color::color(5,5,0) << "S" << color::no_color();
                        break;
                    default:
                        std::cout << color::color(5,5,5) << "x" << color::no_color();
                }
            };

            if (fs_.mirrored_bitmap_.get_bit(i))
            {
                const auto attr = fs_.block_attribute_.get(i);
                if (attr.block_status != BlockStatus::Available) {
                    std::cout << color::bg_color(0,5,5);
                }
                show_bit(attr.block_type);
            } else {
                std::cout << ".";
            }
        }

        if (fs_bitmap_size % col != 0) {
            std::cout << "\n";
        }
    }

    void Shell::debug_cat_journal()
    {
        const auto status = this->fs_.journaling_.status();
        if (!status.valid) {
            std::cout << "journal: uninitialized or invalid header" << std::endl;
            return;
        }
        std::cout << "journal: sequence=" << status.sequence
                  << " state=" << (status.committed ? "committed" : status.prepared ? "prepared" : "clean")
                  << " blocks=" << status.block_count
                  << " payload_bytes=" << status.payload_bytes << std::endl;
    }

    void Shell::debug_cat_attribute(const std::vector<std::string> &vec)
    {
        const auto & loc = vec[3];
        char * end = nullptr;
        errno = 0;
        const auto pos = std::strtoll(loc.c_str(), &end, 10);
        if (end == loc.c_str() || *end != '\0' || errno == ERANGE || pos < 0) {
            elog("invalid attribute index: ", loc, "\n");
            return;
        }
        const uint64_t map_len = fs_.cfs_basic_filesystem_->static_info_.data_table_end
            - fs_.cfs_basic_filesystem_->static_info_.data_table_start;
        if (static_cast<uint64_t>(pos) >= map_len) {
            elog("attribute index out of range\n");
            return;
        }
        const auto attr = fs_.block_attribute_.get(static_cast<uint64_t>(pos));
        if (!fs_.mirrored_bitmap_.get_bit(static_cast<uint64_t>(pos))) wlog("Not allocated!\n");
        uint32_t raw = 0;
        std::memcpy(&raw, &attr, sizeof(raw));
        std::cout << print_attribute(raw) << std::endl;
    }

    void Shell::debug_cat_head()
    {
        const auto head = fs_.cfs_basic_filesystem_->header.get_info();
        cat_header(head);
        std::vector<std::pair < std::string, int > > titles = {
            {"Entry", utils::Right },
            {"Data", utils::Left },
        };

        std::vector<std::vector < std::string > > vales;

        auto printLine = [&](const std::string & entry, uint64_t value)->void
        {
            std::vector<std::string> line;
            utils::print(line, entry, std::to_string(value));
            vales.emplace_back(line);
        };

        printLine("LastAllocatedBlockField", head.runtime_info.last_allocated_block);
        printLine("RootInodePointerField", head.runtime_info.root_inode_pointer);
        utils::print_table(titles, vales, "Runtime Information");
    }

    void Shell::debug_check_hash5()
    {
        auto putc = [](const int status)
        {
            switch (status) {
                case 0: // not allocated
                    std::cout << ".";
                    break;
                case 1: // good
                    std::cout << color::color(0,5,0) << "*" << color::no_color();
                    break;
                case 2: // bad
                    std::cout << color::color(5,0,0) << "B" << color::no_color();
                    break;
                default: std::cout << "x";
            }
        };

        const auto len = this->fs_.cfs_basic_filesystem_->static_info_.data_table_end - fs_.cfs_basic_filesystem_->static_info_.data_table_start;
        std::vector<uint64_t> bad_blocks;
        for (uint64_t i = 0; i < len; i++)
        {
            if (fs_.mirrored_bitmap_.get_bit(i))
            {
                auto pg = fs_.cfs_basic_filesystem_->lock(i + fs_.cfs_basic_filesystem_->static_info_.data_table_start);
                const uint32_t checksum = cfs::utils::arithmetic::hash22(reinterpret_cast<const uint8_t *>(pg.data()), pg.size());
                if (const auto comp = fs_.block_attribute_.get<BlockChecksumField>(i); comp != checksum) {
                    putc(2);
                    bad_blocks.push_back(i);
                    try {
                        fs_.cfs_basic_filesystem_->report_silent_corruption(i, comp, checksum);
                    } catch (const cfs::error::silent_block_corruption &) {
                        // The warning and volume-wide EIO poison are already latched.
                    }
                    break;
                } else {
                    putc(1);
                }
            }
            else
            {
                putc(0);
            }
        }

        if (len % utils::get_screen_row_col().second != 0) {
            std::cout << "\n";
        }

        std::ranges::for_each(bad_blocks, [](const uint64_t block) {
            elog(std::dec, "Checksum mismatch at block index ", block, "\n");
        });
        ilog("Total ", bad_blocks.size(), " bad blocks\n");
    }

    void Shell::ls(const std::vector<std::string> &vec)
    {
        auto ls = [&](std::string path)->void
        {
            path = path_calculator(path);
            std::vector<std::string> list;
            const int result_readdir = fs_.do_readdir(path, list);
            if (result_readdir != 0) {
                elog("Error: ", strerror(-result_readdir), "\n");
                return;
            }

            std::vector<std::pair < std::string, int > > titles = {
                {"Name", utils::Right },
                {"Size", utils::Left },
                {"Time", utils::Left},
            };

            std::vector<std::vector < std::string > > vales;

            std::ranges::for_each(list, [&](const std::string & path_)
            {
                const std::string tpath = path_calculator(path + "/" + path_);
                struct stat st{};
                const int result_getattr = fs_.do_getattr(tpath, &st);
                if (result_getattr != 0) {
                    elog("Error: ", strerror(-result_getattr), " when reading attributes for ", path_, "\n");
                }

                char buff[100] { };
                strftime(buff, sizeof buff, "%D %T", gmtime(&st.st_mtim.tv_sec));

                std::vector<std::string> line;
                utils::print(line, path_ + ((st.st_mode & S_IFMT) == S_IFDIR ? "/" : ""), utils::value_to_size(st.st_size), buff);
                vales.emplace_back(line);
            });

            utils::print_table(titles, vales, "Path: " + path);
        };

        if (vec.size() == 1) // no args
        {
            ls(cwd_);
        }
        else // has args
        {
            std::vector<std::string> vpaths = vec;
            vpaths.erase(vpaths.begin());
            std::ranges::for_each(vpaths, [&](std::string path)
            {
                if (!path.empty() && path.front() != '/') {
                    path = cwd_ + "/" + path;
                }

                ls(path);
            });
        }
    }

    void Shell::copy_to_host(const std::vector<std::string> &vec)
    {
        if (vec.size() != 3)
        {
            elog("copy_to_host [CFS Path] [Host Path]\n");
        }
        else
        {
            const auto cfs_path = path_calculator(vec[1]);
            const auto & host_full_path = vec[2];
            struct stat status {};
            if (const int result = fs_.do_getattr(cfs_path, &status); result != 0) {
                elog("getattr: ", strerror(-result), "\n");
            }
            else
            {
                if (std::ofstream file (host_full_path.c_str()); !file) {
                    elog("open: ", strerror(errno), "\n");
                }
                else
                {
                    std::vector<char> data;
                    data.resize(1024 * 1024 * 16);
                    off_t offset = 0;
                    for (;;) {
                        const int rSize = fs_.do_read(cfs_path, data.data(), data.size(), offset);
                        if (rSize < 0) {
                            elog("read: ", strerror(-rSize), "\n");
                            break;
                        }
                        if (rSize == 0) break;
                        file.write(data.data(), rSize);
                        offset += rSize;
                    }
                }
            }
        }
    }

    void Shell::copy(const std::vector<std::string> &vec)
    {
        if (vec.size() != 3)
        {
            elog("copy [CFS Path] [CFS Path]\n");
        }
        else
        {
            const auto cfs_path_src = path_calculator(vec[1]);
            const auto cfs_path_dest = path_calculator(vec[2]);
            struct stat status {};
            if (const int result = fs_.do_getattr(cfs_path_src, &status); result != 0) {
                elog("getattr: ", strerror(-result), "\n");
            }
            else
            {
                if (status.st_mode & S_IFREG)
                {
                    std::vector<char> data;
                    data.resize(1024 * 1024 * 16);
                    off_t offset = 0;
                    if (const int create_result = fs_.do_create(cfs_path_dest, 0755);
                        create_result != 0 && create_result != -EEXIST)
                    {
                        elog("create: ", strerror(-create_result), "\n");
                        return;
                    }
                    if (const int alloc_result = fs_.do_fallocate(cfs_path_dest, 0, 0, status.st_size);
                        alloc_result != 0)
                    {
                        elog("fallocate: ", strerror(-alloc_result), "\n");
                        return;
                    }

                    while (const auto rSize = fs_.do_read(cfs_path_src, data.data(), data.size(), offset))
                    {
                        if (rSize < 0) {
                            elog("read: ", strerror(-rSize), "\n");
                            return;
                        }

                        const int wSize = fs_.do_write(cfs_path_dest, data.data(), rSize, offset);

                        if (wSize < 0) {
                            elog("write: ", strerror(-wSize), "\n");
                            return;
                        }

                        if (wSize != rSize) {
                            elog("Short write: size=", rSize, ", offset=", offset, "\n");
                            return;
                        }

                        offset += rSize;
                    }
                }
                else
                {
                    elog("Cannot copy a directory!\n");
                }
            }
        }
    }

    void Shell::copy_from_host(const std::vector<std::string> &vec)
    {
        if (vec.size() != 3) {
            elog("copy_from_host [Host Path] [CFS Path]\n");
        }
        else
        {
            const cfs::io::MappedFile file(vec[1]); // test data
            const auto path = path_calculator(vec[2]);
            if (const int alloc_result = fs_.do_fallocate(path, S_IFREG | 0755, 0, static_cast<off_t>(file.size()));
                alloc_result != 0) {
                elog("fallocate: ", strerror(-alloc_result), "\n");
                return;
            }

            if (file.size() != fs_.do_write(path, file.data(), file.size(), 0)) {
                elog("Short write!\n");
            }
        }
    }

    void Shell::mkdir(const std::vector<std::string> &vec)
    {
        if (vec.size() == 2) {
            if (const int mkdir_result = fs_.do_mkdir(auto_path(vec[1]), S_IFDIR | 0755); mkdir_result != 0) {
                elog("mkdir: ", strerror(-mkdir_result), "\n");
            }
        } else {
            elog("mkdir [CFS Path]\n");
        }
    }

    void Shell::rmdir(const std::vector<std::string> &vec)
    {
        if (vec.size() == 2) {
            if (const int rmdir_result = fs_.do_rmdir(auto_path(vec[1])); rmdir_result != 0) {
                elog("rmdir: ", strerror(-rmdir_result), "\n");
            }
        } else {
            elog("rmdir [CFS Path]\n");
        }
    }

    void Shell::del(const std::vector<std::string> &vec)
    {
        if (vec.size() == 2) {
            if (const int unlink_result = fs_.do_unlink(auto_path(vec[1])); unlink_result != 0) {
                elog("unlink: ", strerror(unlink_result), "\n");
            }
        } else {
            elog("del [CFS Path]\n");
        }
    }

    void Shell::free()
    {
        const auto statvfs = fs_.do_fstat();
        const double free_bytes = static_cast<double>(statvfs.f_bfree) * static_cast<double>(statvfs.f_bsize);
        const double total_bytes = static_cast<double>(statvfs.f_blocks) * static_cast<double>(statvfs.f_bsize);
        const double ratio = total_bytes > 0.0 ? free_bytes / total_bytes * 100.0 : 0.0;
        std::cout   << "CFS: "
                    << utils::value_to_size(static_cast<unsigned long long>(free_bytes)) << " / "
                    << utils::value_to_size(static_cast<unsigned long long>(total_bytes)) << " "
                    << std::dec << std::fixed << std::setprecision(2)
                    << ratio << "%" << std::endl;
    }

    void Shell::cd(const std::vector<std::string> & vec)
    {
        if (vec.size() == 2)
        {
            const auto path = auto_path(vec[1]);
            struct stat status {};
            if (const int result = fs_.do_getattr(path, &status); result != 0) {
                elog("getattr: ", strerror(-result), "\n");
                return;
            }

            if (status.st_mode & S_IFDIR) {
                cwd_ = path_calculator(path);
            } else {
                elog("Not a directory!\n");
            }
        } else {
            cwd_ = "/";
        }
    }

    void Shell::pwd()
    {
        std::cout << cwd_ << std::endl;
    }

    void Shell::move(const std::vector<std::string> &vec)
    {
        if (vec.size() == 3) {
            const auto cfs_path_src = path_calculator(vec[1]);
            const auto cfs_path_dest = path_calculator(vec[2]);
            const int rename_result = fs_.do_rename(cfs_path_src, cfs_path_dest, 1);
            if (rename_result != 0) {
                elog("move: ", strerror(-rename_result), "\n");
            }
        } else {
            elog("move [CFS Path] [CFS Path]\n");
        }
    }

    void Shell::cat(const std::vector<std::string> &vec)
    {
        if (vec.size() == 2) {
            const auto cfs_path = path_calculator(vec[1]);
            struct stat status {};
            if (const int result = fs_.do_getattr(cfs_path, &status); result != 0) {
                elog("getattr: ", strerror(-result), "\n");
            }
            else
            {
                std::vector<char> data;
                data.resize(1024 * 1024 * 16);
                uint64_t offset = 0;
                while (const auto rSize = fs_.do_read(cfs_path, data.data(), data.size(), static_cast<off_t>(offset)))
                {
                    if (rSize < 0) {
                        elog("read: ", strerror(-rSize), "\n");
                        break;
                    }

                    if (rSize != ::write(STDOUT_FILENO, data.data(), rSize)) {
                        std::cerr << "Short write!" << std::endl;
                    }
                    offset += rSize;
                }
            }
        } else {
            elog("del [CFS Path]\n");
        }
    }


    bool Shell::execute(const std::vector<std::string> &vec)
    {
        if (vec.empty()) return true;

        //////////////////////////////////////////////////////////
        //////////////////// GENERAL COMMANDS ////////////////////
        //////////////////////////////////////////////////////////
        if (vec.front() == "quit" || vec.front() == "exit") {
            return false;
        }
        if (vec.front() == "help") {
            help();
        }
        else if (vec.front() == "help_at") {
            help_at(vec);
        }
        else if (vec.front() == "version") {
            version();
        }

        //////////////////////////////////////////////////////
        //////////////////// CFS COMMANDS ////////////////////
        //////////////////////////////////////////////////////
        else if (vec.front() == "ls") {
            ls(vec);
        }
        else if (vec.front() == "copy_to_host") {
            copy_to_host(vec);
        }
        else if (vec.front() =="copy_from_host") {
            copy_from_host(vec);
        }
        else if (vec.front() =="mkdir") {
            mkdir(vec);
        }
        else if (vec.front() =="rmdir") {
            rmdir(vec);
        }
        else if (vec.front() =="del") {
            del(vec);
        }
        else if (vec.front() =="copy") {
            copy(vec);
        }
        else if (vec.front() =="cd") {
            cd(vec);
        }
        else if (vec.front() =="pwd") {
            pwd();
        }
        else if (vec.front() =="free") {
            free();
        }
        else if (vec.front() =="move") {
            move(vec);
        }
        else if (vec.front() =="sync") {
            fs_.cfs_basic_filesystem_->sync();
        }
        else if (vec.front() =="cat") {
            cat(vec);
        }
        else if (vec.front() =="snapshot") {
            if (vec.size() == 2) {
                if (const int result = fs_.do_snapshot(vec[1]); result != 0) {
                    elog("snapshot: ", strerror(result), "\n");
                }
            } else {
                elog("snapshot [Name]\n");
            }
        }
        else if (vec.front() =="revert") {
            if (vec.size() == 2) {
                if (const int result = fs_.do_rollback(vec[1]); result != 0) {
                    elog("rollback: ", strerror(result), "\n");
                }
            } else {
                elog("rollback [Name]\n");
            }
        }



        ////////////////////////////////////////////////////////
        //////////////////// DEBUG COMMANDS ////////////////////
        ////////////////////////////////////////////////////////
        else if (vec.front() == "debug" && vec.size() >= 2)
        {
            if (vec[1] == "cat" && vec.size() >= 3)
            {
                if (vec[2] == "bitmap") {
                    debug_cat_bitmap();
                }
                else if (vec[2] == "journal") {
                    debug_cat_journal();
                }
                else if (vec[2] == "header") {
                    debug_cat_head();
                }
                else if (vec[2] == "attribute" && vec.size() == 4) {
                    debug_cat_attribute(vec);
                } else {
                    elog("Failed to parse command\n");
                }
            }
            else if (vec[1] == "check" && vec.size() == 3)
            {
                if (vec[2] == "hash5") {
                    debug_check_hash5();
                } else {
                    elog("Failed to parse command\n");
                }
            }
            else {
                elog("Failed to parse command\n");
            }
        }
        else {
            elog("Failed to parse command\n");
        }

        return true;
    }

    void Shell::run_interactive()
    {
#ifdef CFS_COMMAND_UTILITY
        command::read_command(
            [this](const std::vector<std::string> & vec) { return execute(vec); },
            [this](const std::string & type) { return ls_under_pwd_of_cfs(type); },
            "cfs> ");
#endif // CFS_COMMAND_UTILITY
    }
} // namespace cfs
