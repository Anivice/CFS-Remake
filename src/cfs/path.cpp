#include "path.h"

#include <filesystem>
#include <stdexcept>

namespace cfs::path
{
    std::vector<std::string> split(const std::string &path)
    {
        std::vector<std::string> result;
        std::string buf;
        auto commit = [&] {
            if (buf.empty()) return;
            if (buf == ".") {
                buf.clear();
                return;
            }
            if (buf == "..") {
                if (!result.empty()) result.pop_back();
                buf.clear();
                return;
            }
            result.push_back(buf);
            buf.clear();
        };
        for (const char c : path)
        {
            // Directory names are NUL-terminated on disk.
            if (c == '\0') throw std::invalid_argument("embedded NUL in CFS path");
            if (c == '/') { commit(); continue; }
            buf += c;
        }
        commit();
        return result;
    }

    std::string normalize(const std::string &base, const std::string &path) noexcept
    {
        if (!path.empty() && path.front() != '/') {
            const std::filesystem::path n = (std::filesystem::path(base) / std::filesystem::path(path)).lexically_normal();
            return n.generic_string();
        }
        const std::filesystem::path n = std::filesystem::path(path).lexically_normal();
        return n.generic_string();
    }
}
