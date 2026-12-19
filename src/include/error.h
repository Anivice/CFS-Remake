#ifndef CFS_REMAKE_GENERAL_CFS_ERROR_H
#define CFS_REMAKE_GENERAL_CFS_ERROR_H

#include <stdexcept>
#include <string>
#include <sstream>
#include "utils.h"

namespace cfs::error
{
    class Error : public std::exception
    {
    protected:
        std::string message;

    public:
        explicit Error(const std::string& msg, bool include_backtrace_msg = false);
        ~Error() override = default;
        [[nodiscard]] const char* what() const noexcept override { return message.c_str(); }
    };
}

#define make_simple_error_class(name)                                                           \
namespace cfs::error                                                                            \
{                                                                                               \
    class name final : public Error {                                             \
    private:                                                                                    \
        template < typename Type >                                                              \
        void msg_conj(const Type & msg) { oss << msg; }                                         \
                                                                                                \
        std::ostringstream oss;                                                                 \
                                                                                                \
    public:                                                                                     \
        template <typename... Args>                                                             \
        explicit name(const Args& ...args) : Error("<INSERT ERROR MESSAGE HERE>") \
        {                                                                                       \
            msg_conj(#name ": ");                                                               \
            (msg_conj(args), ...);                                                              \
            cfs::utils::replace_all(message, "<INSERT ERROR MESSAGE HERE>", oss.str());         \
        }                                                                                       \
        name() : Error(#name) { }                                                 \
        ~name() override = default;                                                             \
    };                                                                                          \
}

#define make_simple_error_class_traceable(name)                                                         \
namespace cfs::error                                                                                    \
{                                                                                                       \
    class name final : public Error {                                                     \
    private:                                                                                            \
        template < typename Type >                                                                      \
        void msg_conj(const Type & msg) { oss << msg; }                                                 \
                                                                                                        \
        std::ostringstream oss;                                                                         \
                                                                                                        \
    public:                                                                                             \
        template <typename... Args>                                                                     \
        explicit name(const Args& ...args) : Error("<INSERT ERROR MESSAGE HERE>", true)   \
        {                                                                                               \
            msg_conj(#name ": ");                                                                       \
            (msg_conj(args), ...);                                                                      \
            cfs::utils::replace_all(message, "<INSERT ERROR MESSAGE HERE>", oss.str());                 \
        }                                                                                               \
        name() : Error(#name, true) { }                                                   \
        ~name() override = default;                                                                     \
    };                                                                                                  \
}

make_simple_error_class_traceable(assertion_failed);
#define assert_throw(condition, msg)                                                                    \
    if (!(condition)) {                                                                                 \
        elog("Assertion failed: " #condition "` failed\n");                                             \
        throw cfs::error::assertion_failed("Assertion `" #condition "` failed: " msg);                  \
    }
#define cfs_assert_simple(condition) assert_throw(condition, "")

#endif //CFS_REMAKE_GENERAL_CFS_ERROR_H