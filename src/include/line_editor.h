#ifndef CFS_LINE_EDITOR_H
#define CFS_LINE_EDITOR_H

#include <csignal>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include "command_template.h"
#include "error.h"
#include "logger.h"

#include "readline/readline.h"
#include "readline/history.h"

namespace cfs::command
{
    using SpecialArgumentCandidates = std::function<std::vector<std::string>(const std::string &)>;
    extern SpecialArgumentCandidates SpecialArgumentCandidatesGenerator;

    /// command handler, invoked by read_command automatically
    template < typename F>
    concept CommandHandler = requires(F f, const std::vector < std::string > & command_string) {
        { std::invoke(f, command_string) } -> std::same_as<bool>; /// return true to continue, false to quit
    };

    template < typename F>
    concept SpecialArgumentCandidatePointer = requires(F f, const std::string & type) {
            { std::invoke(f, type) } -> std::same_as<std::vector<std::string>>;
    };

    char ** cmd_completion(const char *text, int start, int end);

    template < CommandHandler handler, SpecialArgumentCandidatePointer spc_gen>
    void read_command(handler handler_, spc_gen spc_gen_, const std::string & prompt)
    {
        pthread_setname_np(pthread_self(), "readline");
        SpecialArgumentCandidatesGenerator = spc_gen_;

        auto remove_leading_and_tailing_spaces = [](const std::string & text)->std::string
        {
            if (text.empty()) return text;
            const auto pos = text.find_first_not_of(' ');
            if (pos == std::string::npos) return text;
            std::string middle = text.substr(pos);
            while (!middle.empty() && middle.back() == ' ') {
                middle.pop_back();
            }
            return middle;
        };

        rl_attempted_completion_function = cmd_completion;
        using_history();
        std::string last_line;

        char * line = nullptr;
        while ((line = readline(prompt.c_str())) != nullptr)
        {
            try {
                std::vector < std::string > command_vector;
                {
                    /// save history, and simple dedup
                    const auto presented_history = remove_leading_and_tailing_spaces(line);
                    if (*line && presented_history != last_line) {
                        add_history(presented_history.c_str());
                    }

                    if (!presented_history.empty()) last_line = presented_history;

                    /// compose a command vector
                    std::string cmd = line;
                    cmd = remove_leading_and_tailing_spaces(cmd);
                    std::string buffer;
                    bool override = false;
                    bool escape = false;
                    for (const auto c : cmd)
                    {
                        if (c == '\\') {
                            escape = true;
                            continue;
                        }

                        if (escape) {
                            buffer += c;
                            escape = false;
                            continue;
                        }

                        if (c == '"') {
                            override = !override;
                            continue;
                        }

                        if (override)
                        {
                            buffer += c;
                            continue;
                        }

                        if (c != ' ') {
                            buffer.push_back(c);
                        }
                        else if (!buffer.empty())
                        {
                            command_vector.push_back(buffer);
                            buffer.clear();
                        }
                    }

                    if (!buffer.empty()) {
                        command_vector.push_back(buffer);
                        buffer.clear();
                    }
                }
                free(line);
                if (!handler_(command_vector)) {
                    return;
                }
            } catch (const std::exception & e) {
                elog(e.what(), "\n");
            }
        }
    }
} // cfs::command

#endif // CFS_LINE_EDITOR_H
