#ifndef CFS_SHELL_H
#define CFS_SHELL_H

#include <string>
#include <vector>

#include "path.h"

namespace cfs
{
class FileSystem;

/// Interactive/debug command layer on top of FileSystem. It owns the current
/// working directory and knows nothing about the file-system internals;
/// all on-disk work is delegated to FileSystem.
class Shell {
    FileSystem & fs_;
    std::string cwd_ = "/";

    std::vector<std::string> ls_under_pwd_of_cfs(const std::string & type);
    static void help();
    static void help_at(const std::vector<std::string> & vec);
    static void version();

    void debug_cat_bitmap();
    void debug_cat_journal();
    void debug_cat_attribute(const std::vector<std::string> & vec);
    void debug_cat_head();
    void debug_check_hash5();
    void ls(const std::vector<std::string> & vec);
    void copy_to_host(const std::vector<std::string> & vec);
    void copy_from_host(const std::vector<std::string> & vec);
    void mkdir(const std::vector<std::string> & vec);
    void rmdir(const std::vector<std::string> & vec);
    void del(const std::vector<std::string> & vec);
    void free();
    void cd(const std::vector<std::string> & vec);
    void pwd();
    void copy(const std::vector<std::string> & vec);
    void move(const std::vector<std::string> & vec);
    void cat(const std::vector<std::string> & vec);

    [[nodiscard]] std::string path_calculator(const std::string & path) const noexcept { return path::normalize(cwd_, path); }
    [[nodiscard]] std::string auto_path(const std::string & path) const noexcept { return path::normalize(cwd_, path); }

public:
    explicit Shell(FileSystem & fs) : fs_(fs) {}

    /// Execute one parsed command line. Returns false when the shell should exit.
    bool execute(const std::vector<std::string> & vec);

    /// Start the readline based interactive shell (only available in CLI builds).
    void run_interactive();
};
} // namespace cfs

#endif // CFS_SHELL_H
