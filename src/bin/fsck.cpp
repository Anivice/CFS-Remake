#include "routes.h"
#include "utils.h"
#include "args.h"
#include "version.h"
#include "filesystem.h"
#include "maintenance.h"
#include "mmap_volume.h"

#include <iostream>
#include <memory>

using namespace cfs;

utils::OptionSpecList fsckMainArgument = {
    { .short_name = 'h', .long_name = "help",            .argument_required = false, .description = "Show help" },
    { .short_name = 'v', .long_name = "version",         .argument_required = false, .description = "Show version" },
    { .short_name = 'p', .long_name = "path",            .argument_required = true,  .description = "Path to CFS archive file" },
    { .short_name = -1,  .long_name = "repair",          .argument_required = false, .description = "Repair allocation and snapshot ownership" },
    { .short_name = -1,  .long_name = "delete-snapshot", .argument_required = true,  .description = "Offline delete one snapshot" },
};

static void print_report(const MaintenanceReport & report)
{
    std::cout << "data_blocks=" << report.data_blocks
              << " allocated=" << report.allocated_blocks
              << " reachable=" << report.reachable_blocks
              << " unreferenced=" << report.unreferenced_blocks
              << " missing=" << report.missing_allocations
              << " status_mismatch=" << report.status_mismatches
              << " repaired=" << report.repaired_blocks << "\n";
}

int fsck_main(int argc, char ** argv)
{
    try
    {
        const utils::OptionSpecs PreDefinedArguments(fsckMainArgument);
        utils::ArgumentParser ArgumentParser(argc, argv, PreDefinedArguments);
        const auto parsed = ArgumentParser.parse();
        if (parsed.contains("help")) {
            std::cout << *argv << " <FSCK> [Arguments [OPTIONS...]...]" << std::endl;
            std::cout << PreDefinedArguments.print_help();
            return EXIT_SUCCESS;
        }

        if (parsed.contains("version")) {
            std::cout << *argv << " [FSCK]" << std::endl;
            std::cout.write(reinterpret_cast<const char *>(version_text), version_text_len);
            std::cout << std::endl;
            return EXIT_SUCCESS;
        }

        if (!parsed.contains("path")) {
            throw std::invalid_argument("Missing CFS file path");
        }

        // Maintenance owns the volume directly and must only run while it is
        // not mounted. Normal FileSystem has no snapshot-delete operation.
        FileSystem fs(std::make_unique<MmapVolume>(parsed.at("path")));
        SnapshotMaintenance maintenance(fs);

        if (parsed.contains("delete-snapshot")) {
            const int result = maintenance.delete_snapshot(parsed.at("delete-snapshot"));
            if (result != 0) {
                std::cerr << "delete-snapshot: " << strerror(-result) << "\n";
                return EXIT_FAILURE;
            }
        }
        if (parsed.contains("repair")) {
            print_report(maintenance.repair());
            const auto verify = maintenance.check();
            print_report(verify);
            return verify.ok() ? EXIT_SUCCESS : EXIT_FAILURE;
        }

        const auto report = maintenance.check();
        print_report(report);
        return report.ok() ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    catch (std::exception & e) {
        elog(e.what(), "\n");
        return EXIT_FAILURE;
    }
}
