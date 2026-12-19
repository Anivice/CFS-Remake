#include "command_template.h"
#include "logger.h"
#include "cfs_command.h"
#include <sstream>
#include <cstring>

namespace cfs::command
{
    std::string gen_cmd(const unsigned char *src, const unsigned int len)
    {
        std::vector<char> data;
        data.resize(len + 1, 0);
        std::memcpy(data.data(), src, len);
        std::string ret = data.data();
        return ret;
    }

    const CommandNode * find(const CommandNode &entry, const std::string &name)
    {
        for (const auto & v : entry.children_)
        {
            if (v->name_ == name) {
                return v.get();
            }
        }

        return nullptr;
    }

    const CommandNode * find(const CommandNode &root,
        const std::vector<std::string> &command_string)
    {
        auto * entry = &root;
        for (const auto & verb : command_string)
        {
            entry = find(*entry, verb);
            if (!entry) {
                throw cfs::error::command_not_found();
            }
        }

        return entry;
    }

    void CommandTemplate::construct(const std::string &command_description)
    {
        /*
             * { < command: < subcommand1: verb1, <subcommand1.1, verb1 > >, verb2, verb3, < subcommand2: verb1> >, # ignored util '\n'
             *   < command2: [HSP], [CFSP] > }
             */

        auto remove_comments = [](const std::string & text)->std::string
        {
            std::stringstream ss(text), output;
            std::string line;
            while (std::getline(ss, line))
            {
                const auto pos = line.find_first_of('#');
                if (pos != std::string::npos) {
                    line = line.substr(0, pos);
                }

                output << line << std::endl;
            }

            return output.str();
        };

        std::stringstream ss(remove_comments(command_description));
        std::vector < ParseFrame > stack;
        stack.emplace_back();
        stack.back().entry_ = &root;
        bool help_text_override = false;

        char c;
        while (ss && ((  c = static_cast<char>( ss.get())  )) )
        {
            if (c < 0x20) continue; // ignore '\n' and all
            std::string & command_ = stack.back().command_;
            std::string & verb_ = stack.back().verb_;
            std::vector < std::string > & verbs_ = stack.back().verbs_;
            std::string & help_text_ = stack.back().help_text_;
            auto & help_map_ = stack.back().help_map_;
            CommandNode * entry = stack.back().entry_;
            CurrentStatusType & status = stack.back().status_;

            if (status == EndLoop) break;

            if (help_text_override)
            {
                if (c != ')') {
                    help_text_ += c;
                } else {
                    help_text_override = false;
                }

                continue;
            }

            if (c == '(') {
                help_text_override = true;
                continue;
            }

            switch (c)
            {
                case '{':
                    continue;
                case '}': {
                    status = EndLoop;
                    continue;
                }
                case '<': {
                    const auto parent = entry;
                    parent->children_.emplace_back(std::make_unique<CommandNode>());
                    const auto child = entry->children_.back().get();
                    child->parent_ = parent;
                    if (status == NoOperation) status = ReadingCommand;

                    stack.emplace_back();
                    stack.back().entry_ = child;
                    stack.back().status_ = ReadingCommand;
                    continue;
                }
                case ':': {
                    if (!help_text_.empty()) {
                        help_map_.emplace(command_, help_text_);
                        help_text_.clear();
                    }
                    status = ReadingVerbs;
                    continue;
                }
                case '>': {
                    if (!verb_.empty()) {
                        verbs_.push_back(verb_);
                        help_map_.emplace(verb_, help_text_);
                    }

                    entry->help_text_ = help_map_[command_];
                    entry->name_ = command_;
                    for (const auto & v : verbs_)
                    {
                        entry->children_.emplace_back(std::make_unique< CommandNode >(CommandNode{
                            .name_ = v,
                            .help_text_ = help_map_[v],
                            // .children_ = {},
                            .parent_ = entry,
                        }));
                    }

                    stack.pop_back();
                    continue;
                }
                default: break;
            }

            switch (status)
            {
                case ReadingCommand: {
                    if (c == ' ') continue;
                    command_ += c;
                    break;
                }

                case ReadingVerbs:
                {
                    if (c == ' ') continue;
                    if (c != ',') {
                        verb_ += c;
                    } else if (!verb_.empty()) {
                        verbs_.push_back(verb_);
                        help_map_.emplace(verb_, help_text_);
                        help_text_.clear();
                        verb_.clear();
                    }
                    break;
                }

                case NoOperation: {
                    continue;
                }

                default: elog("Unparsed character: `", c, "'\n");
            }
        }
    }

    const CommandNode * CommandTemplate::find(const std::vector<std::string> &command_string) const
    {
        return cfs::command::find(root, command_string);
    }

    std::vector<std::string> CommandTemplate::find_sub_commands(const std::vector<std::string> &command_string) const
    {
        const auto * node = cfs::command::find(root, command_string);
        std::vector < std::string > result;
        for (const auto & v : node->children_) {
            result.push_back(v->name_);
        }

        return result;
    }

    std::string CommandTemplate::get_help(const std::vector<std::string> &command_string) const
    {
        const auto * node = cfs::command::find(root, command_string);
        return node->help_text_;
    }

    std::string CommandTemplate::get_help()
    {
        std::vector<std::pair<std::string, std::string>> command_help_text;
        uint64_t max_command_length = 0;
        for_each([&](const CommandNode& node, const int depth)
        {
            if (!node.help_text_.empty())
            {
                std::ostringstream oss;
                oss << std::string(depth > 0 ? depth * 2 : 0, ' ') << node.name_;
                const auto str = oss.str();
                command_help_text.emplace_back(str, node.help_text_);
                if (max_command_length < str.length()) {
                    max_command_length = str.length();
                }
            }
        });

        std::ostringstream oss;
        for (const auto & [command, help] : command_help_text) {
            oss << command << std::string(max_command_length - command.length(), ' ');
            oss << ": " << help << std::endl;
        }

        return oss.str();
    }

    CommandTemplate command_template = gen_cmd(cfs_command_source, cfs_command_source_len);
} // namespace cfs::command
