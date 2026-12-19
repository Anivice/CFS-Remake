#ifndef CFS_PATH_H
#define CFS_PATH_H

#include <string>
#include <vector>

namespace cfs::path
{
    /// Split an absolute CFS path into its non-empty components.
    [[nodiscard]] std::vector<std::string> split(const std::string &path) noexcept;

    /// Resolve @p path against @p base for relative paths and normalise "." / "..".
    [[nodiscard]] std::string normalize(const std::string &base, const std::string &path) noexcept;
}

#endif // CFS_PATH_H
