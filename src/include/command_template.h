#ifndef CFS_COMMAND_TEMPLATE_H
#define CFS_COMMAND_TEMPLATE_H

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "error.h"
#include "utils.h"

make_simple_error_class(command_not_found)

namespace cfs::command
{
    enum CurrentStatusType : int { NoOperation = 0, ReadingCommand, ReadingVerbs, EndLoop };

    struct CommandNode {
        std::string name_;
        std::string help_text_;
        std::vector < std::unique_ptr < CommandNode > > children_;
        CommandNode * parent_ = nullptr;
    };

    struct ParseFrame {
        std::string command_;
        std::string verb_;
        std::vector < std::string > verbs_;
        std::string help_text_;
        std::map < std::string, std::string > help_map_;
        CommandNode * entry_ = nullptr;
        CurrentStatusType status_ = NoOperation;
    };

    /// convert from unsigned char [] with length to std::string
    /// @param src unsigned char[] pointer
    /// @param len array length
    /// @return parsed std::string
    [[nodiscard]] std::string gen_cmd(const unsigned char * src, unsigned int len);

    /// for_each handler, constraint it to be accepting only void(const Readline::CommandNode&, int)
    template <typename F>
    concept Function = requires(F f, const CommandNode& a, int d) {
        { std::invoke(f, a, d) } -> std::same_as<void>;
    };

    /// loop the whole command template tree
    /// @param entry tree root
    /// @param func_ node handler
    /// @param depth venture depth.
    /// You don't supply it here but depth will be submitted to the provided handler.
    /// if (depth & 0x01) is true, i.e., odd number, the node is a verb.
    /// otherwise it's a subcommand that has its own set of verbs
    /// @tparam function implied node handler type
    template < Function function >
    void for_each(const CommandNode & entry, function func_, const int depth = 0)
    {
        // put func(..., depth - 2) because root is empty, so first depth, depth 0 will be depth 2 is unhandled
        if (!entry.name_.empty()) {
            func_(entry, depth - 2);
        }

        for (const auto & v : entry.children_)
        {
            if (v->children_.empty()) { // doesn't have verbs, so normal command
                func_(*v, depth + 1 - 2);
            } else { // has verbs, so subcommands
                for_each<function>(*v, func_, depth + 2);
            }
        }
    }

    /// find node in children by name
    /// @param entry parent
    /// @param name child's name
    /// @return CommandNode pointer, or NULL when not found
    [[nodiscard]] const CommandNode * find(const CommandNode & entry, const std::string & name);

    /// find target node by command path
    /// @param root tree root
    /// @param command_string command path
    /// @return reference of the target node
    /// @throws cfs::error::command_not_found Provided command path doesn't have a match
    [[nodiscard]] const CommandNode * find(const CommandNode & root, const std::vector < std::string > & command_string);

    constexpr auto host_system_path = "[HSP]";
    constexpr auto cfs_path = "[CFSP]";
    constexpr auto no_subcommands = "[NONE]";
    constexpr auto arbitrary_length = "[ARB]";

    extern class CommandTemplate {
    public:
        CommandNode root;

    protected:

        /// construct a command template tree
        /// @param command_description command source
        void construct(const std::string & command_description);

    public:
        NO_COPY_OBJ(CommandTemplate);

        CommandTemplate(const std::string & str) { construct(str); }
        CommandTemplate(const char * str) { construct(str); }
        template < unsigned N > CommandTemplate (const char str[N]) { construct(str); }

        /// loop the whole command template tree
        /// @param func_ node handler
        /// @tparam function implied node handler type
        template < Function function >
        void for_each(function func_) {
            cfs::command::for_each(root, func_);
        }

        /// find target node by command path
        /// @param command_string command path
        /// @return reference of the target node
        /// @throws cfs::error::command_not_found Provided command path doesn't have a match
        [[nodiscard]] const CommandNode * find(const std::vector < std::string > & command_string) const;

        /// find subcommands and verbs by command path
        /// @param command_string command path
        /// @return acceptable commands
        /// @throws cfs::error::command_not_found Provided command path doesn't have a match
        [[nodiscard]] std::vector < std::string > find_sub_commands(const std::vector < std::string > & command_string) const;

        /// get help
        /// @param command_string command path
        /// @return help text
        /// @throws cfs::error::command_not_found Provided command path doesn't have a match
        [[nodiscard]] std::string get_help(const std::vector < std::string > & command_string) const;

        /// get help
        /// @return help text for all commands
        [[nodiscard]] std::string get_help();
    } command_template;
} // namespace cfs::command

#endif // CFS_COMMAND_TEMPLATE_H
