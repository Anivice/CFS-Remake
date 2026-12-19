#include "routes.h"
#include <iostream>
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <memory>
#include <sstream>
#include "colors.h"
#include "error.h"
#include "utils.h"
#include "format.h"
#include "mapped_file.h"
#include "args.h"
#include "routes.h"
#include "version.h"
#include "filesystem.h"

namespace utils = cfs::utils;

utils::OptionSpecList mkfsMainArgument = {
    { .short_name = 'h', .long_name = "help",       .argument_required = false, .description = "Show help" },
    { .short_name = 'v', .long_name = "version",    .argument_required = false, .description = "Show version" },
    { .short_name = 'p', .long_name = "path",       .argument_required = true,  .description = "Path to CFS archive file" },
    { .short_name = 'L', .long_name = "label",      .argument_required = true,  .description = "CFS label" },
    { .short_name = 'b', .long_name = "block",      .argument_required = true,  .description = "Block size" },
    { .short_name = -1,  .long_name = "journal-blocks", .argument_required = true, .description = "Journal budget in blocks, including two redundant headers (default: 20% of body, at least 64)" },
};

int mkfs_main(int argc, char** argv)
{
    try
    {
        const utils::OptionSpecs PreDefinedArguments(mkfsMainArgument);
        utils::ArgumentParser ArgumentParser(argc, argv, PreDefinedArguments);
        const auto parsed = ArgumentParser.parse();
        if (parsed.contains("help")) {
            std::cout << *argv << " <MKFS> [Arguments [OPTIONS...]...]" << std::endl;
            std::cout << PreDefinedArguments.print_help();
            return EXIT_SUCCESS;
        }

        if (parsed.contains("version")) {
            std::cout << *argv << " [MKFS]" << std::endl;
            std::cout.write(reinterpret_cast<const char *>(version_text), version_text_len);
            std::cout << std::endl;
            return EXIT_SUCCESS;
        }

        if (parsed.contains("path")) {
            const auto & path = parsed["path"];
            uint64_t block_size = 4096;
            std::string label;

            if (parsed.contains("label")) {
                label = parsed["label"];
            }

            if (parsed.contains("block")) {
                const auto & text = parsed["block"];
                char * end = nullptr;
                errno = 0;
                block_size = std::strtoul(text.c_str(), &end, 10);
                if (text.empty() || end == text.c_str() || *end != '\0' || errno == ERANGE || block_size == 0) {
                    throw cfs::error::invalid_argument("--block must be a positive whole number of bytes");
                }
            }
            uint64_t journal_blocks = 0;
            if (parsed.contains("journal-blocks")) {
                const auto & text = parsed["journal-blocks"];
                char * end = nullptr;
                journal_blocks = std::strtoull(text.c_str(), &end, 10);
                if (text.empty() || end == text.c_str() || *end != '\0') {
                    throw cfs::error::invalid_argument("--journal-blocks must be a whole number of blocks");
                }
            }

            cfs::io::MappedFile image(path);
            const auto report = cfs::make_cfs(image.data(), image.size(), block_size, label, journal_blocks);
            image.sync(0, image.size());
            image.barrier();
            image.close();
            std::cout << "data_blocks=" << report.data_blocks
                      << " journal_blocks=" << report.journal_blocks
                      << " max_transaction_blocks=" << report.max_transaction_blocks << "\n";
        } else {
            throw std::invalid_argument("Missing CFS file path");
        }

        return EXIT_SUCCESS;
    }
    catch (std::exception & e) {
        elog(e.what(), "\n");
        return EXIT_FAILURE;
    }
}
