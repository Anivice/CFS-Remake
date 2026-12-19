add_executable(cfs_volume_tests      volume_tests.cpp)
add_executable(cfs_snapshot_tests    snapshot_tests.cpp)
add_executable(cfs_wal_tests         wal_tests.cpp)
add_executable(cfs_corruption_tests corruption_tests.cpp)
add_executable(cfs_core_tests        core_tests.cpp)
add_executable(cfs_inode_tests       inode_tests.cpp)
add_executable(cfs_filesystem_tests  filesystem_tests.cpp)
add_executable(cfs_command_tests     command_tests.cpp)
add_executable(cfs_design_tests      design_tests.cpp)

foreach (target cfs_volume_tests cfs_snapshot_tests cfs_wal_tests cfs_corruption_tests cfs_core_tests cfs_inode_tests cfs_filesystem_tests cfs_command_tests cfs_design_tests)
    target_link_libraries(${target} PRIVATE cfs_core cfs_cli)
    cfs_apply_sanitizer(${target})
    add_test(NAME ${target} COMMAND ${target})
    set_tests_properties(${target} PROPERTIES
        ENVIRONMENT "LOG=/dev/null;LOG_LEVEL=3;COLOR=never"
        TIMEOUT 180
    )
endforeach ()
