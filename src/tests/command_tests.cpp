#include "test_framework.h"

#include <algorithm>
#include <string>
#include <vector>

#include "command_template.h"
#include "error.h"

using namespace cfs;

namespace
{
    bool contains(const std::vector<std::string> & values, const std::string & value)
    {
        return std::find(values.begin(), values.end(), value) != values.end();
    }

    const char * simple_template =
        "{"
        "  < gpcmd (gpcmd help): sub1 (sub1 help), verb1 (verb1 help), < inner (inner help): innerv1 (innerv1 help) > >,"
        "  < quit (quit help): [NONE] >"
        "}";
}

CFS_TEST(command_template_parses_commands_verbs_and_help)
{
    cfs::command::CommandTemplate tree(simple_template);
    const auto * command = tree.find({ "gpcmd" });
    CFS_CHECK(command != nullptr);
    CFS_CHECK_EQ(command->name_, std::string("gpcmd"));
    CFS_CHECK_EQ(tree.get_help({ "gpcmd" }), std::string("gpcmd help"));
    CFS_CHECK_EQ(tree.get_help({ "gpcmd", "verb1" }), std::string("verb1 help"));
    CFS_CHECK_EQ(tree.get_help({ "gpcmd", "inner" }), std::string("inner help"));
    CFS_CHECK_EQ(tree.get_help({ "gpcmd", "inner", "innerv1" }), std::string("innerv1 help"));

    const auto subcommands = tree.find_sub_commands({ "gpcmd" });
    CFS_CHECK(contains(subcommands, "sub1"));
    CFS_CHECK(contains(subcommands, "verb1"));
    CFS_CHECK(contains(subcommands, "inner"));
    CFS_CHECK((tree.find_sub_commands({ "quit" }) == std::vector<std::string>{ "[NONE]" }));

    const std::string all_help = tree.get_help();
    CFS_CHECK(all_help.find("gpcmd") != std::string::npos);
    CFS_CHECK(all_help.find("verb1 help") != std::string::npos);
    CFS_CHECK(all_help.find("innerv1") != std::string::npos);
}

CFS_TEST(command_template_rejects_unknown_paths_and_supports_empty_path)
{
    cfs::command::CommandTemplate tree(simple_template);
    CFS_CHECK_EQ(tree.find(std::vector<std::string>{}), &tree.root);
    CFS_CHECK_THROWS(tree.find({ "does-not-exist" }), cfs::error::command_not_found);
    CFS_CHECK_THROWS(tree.find({ "gpcmd", "does-not-exist" }), cfs::error::command_not_found);
    CFS_CHECK_THROWS(tree.get_help({ "does-not-exist" }), cfs::error::command_not_found);
    CFS_CHECK_THROWS(tree.find_sub_commands({ "does-not-exist" }), cfs::error::command_not_found);
}

CFS_TEST(command_template_resource_is_valid)
{
    const auto * ls = cfs::command::command_template.find({ "ls" });
    CFS_CHECK(ls != nullptr);
    CFS_CHECK(!cfs::command::command_template.get_help({ "ls" }).empty());
    CFS_CHECK(cfs::command::command_template.find({ "help" }) != nullptr);
    CFS_CHECK_THROWS(cfs::command::command_template.find({ "no-such-command-at-all" }),
                     cfs::error::command_not_found);
}

CFS_TEST_MAIN()
