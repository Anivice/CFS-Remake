#include "args.h"
#include <sstream>

#include "utils.h"

std::string cfs::utils::OptionSpecs::print_help() const
{
    struct ArgumentHelpRow {
        std::string name;
        std::string description;
    };
    std::vector < ArgumentHelpRow > list;

    for (const auto & [ short_name,
        long_name,
        argument_required,
        description ] : arguments_)
    {
        ArgumentHelpRow show;
        std::ostringstream oss;
        if (short_name > 0) {
            oss << "-" << short_name << (long_name.empty() ? "" : ",");
        }

        if (!long_name.empty()) {
            oss << "--" << long_name;
        }

        if (argument_required) {
            oss << " [ARG]";
        }

        show.name = oss.str();
        show.description = description;
        list.push_back(show);
    }

    uint64_t max_name_len = 0;
    std::ranges::for_each(list, [&max_name_len](const ArgumentHelpRow & show)
    {
        if (max_name_len < show.name.length()) {
            max_name_len = show.name.length();
        }
    });

    std::ostringstream os;
    std::ranges::for_each(list, [&](ArgumentHelpRow show)
    {
        const std::string padding(max_name_len + 1 - show.name.length(), ' ');
        const std::string new_line(4 + max_name_len + 1 + 2, ' ');
        replace_all(show.description, "\n", "\n" + new_line);
        os << "    " << show.name << padding << "  " << show.description << std::endl;
    });
    return os.str();
}

bool cfs::utils::ParsedOptions::contains(const signed char c) const noexcept
{
    return std::ranges::any_of(arguments_, [&](const ParsedOption & arg) ->bool {
        return arg.short_name == c;
    });
}

bool cfs::utils::ParsedOptions::contains(const std::string &str) const noexcept
{
    return std::ranges::any_of(arguments_, [&](const ParsedOption & arg) ->bool {
        return arg.long_name == str;
    });
}

std::string cfs::utils::ParsedOptions::at(const char c) const
{
    for (const auto & arg : arguments_) {
        if (arg.short_name == c) {
            return arg.parameter;
        }
    }

    throw cfs::error::no_such_argument("Argument '", c, "' not found.");
}

std::string cfs::utils::ParsedOptions::at(const std::string &str) const
{
    for (const auto & arg : arguments_) {
        if (arg.long_name == str) {
            return arg.parameter;
        }
    }

    throw cfs::error::no_such_argument("Argument '", str, "' not found.");
}

cfs::utils::ArgumentParser::ArgumentParser(const int argc, char **argv, const OptionSpecs & PreDefinedArgs)
{
    auto clean_arg = [](std::string str)->std::string
    {
        std::ranges::reverse(str);
        while (!str.empty() && str.back() == '-') str.pop_back();
        std::ranges::reverse(str);
        return str;
    };

    auto fill_missing = [&](ParsedOption & arg)->bool // return if arg required
    {
        for (const auto & pd_arg : PreDefinedArgs)
        {
            if (arg.short_name > 0) {
                if (pd_arg.short_name == arg.short_name) {
                    arg.long_name = pd_arg.long_name;
                    return pd_arg.argument_required;
                }
            } else if (!arg.long_name.empty()) {
                if (pd_arg.long_name == arg.long_name) {
                    arg.short_name = pd_arg.short_name;
                    return pd_arg.argument_required;
                }
            }
        }

        throw error::no_such_argument("Unknown argument '", (arg.short_name > 0 ? std::string(1, arg.short_name) : arg.long_name), "'.");
    };

    for (int i = 1; i < argc; i++)
    {
        ParsedOption arg_parsed { };
        const std::string arg = clean_arg(argv[i]);
        if (arg.size() == 1) {
            arg_parsed.short_name = arg[0];
        } else if (!arg.empty()) {
            arg_parsed.long_name = arg;
        }

        if (fill_missing(arg_parsed))
        {
            i++;
            if (i >= argc) throw error::argument_parser_exception("Argument '", arg, "' requires a parameter but was never provided");
            const std::string param = argv[i];
            arg_parsed.parameter = param;
        }

        parsedArgument_.arguments_.push_back(arg_parsed);
    }

    parsedArgument_.executable_name_ = argv[0];
}
