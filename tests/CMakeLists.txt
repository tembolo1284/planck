# Use an installed GoogleTest if there is one, otherwise fetch a pinned release.
find_package(GTest 1.14 QUIET)

if(NOT GTest_FOUND)
    include(FetchContent)

    FetchContent_Declare(
        googletest
        GIT_REPOSITORY https://github.com/google/googletest.git
        GIT_TAG        v1.17.0
        GIT_SHALLOW    TRUE
        SYSTEM
    )

    set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
    set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)

    FetchContent_MakeAvailable(googletest)
endif()

include(GoogleTest)

# planck_add_test(<name> LABEL <label> SOURCES <files...>)
# Builds one test executable and registers each of its cases with CTest.
function(planck_add_test name)
    cmake_parse_arguments(ARG "" "LABEL" "SOURCES" ${ARGN})

    add_executable(${name} ${ARG_SOURCES})

    target_include_directories(${name} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
    )

    target_link_libraries(${name} PRIVATE
        planck::gateway
        planck::feed
        planck::journal
        planck::recovery
        planck::replication
        GTest::gtest_main
    )

    # A test that hangs is a failed test. Without a timeout CTest waits 25 minutes.
    gtest_discover_tests(${name}
        PROPERTIES
            LABELS ${ARG_LABEL}
            TIMEOUT 120
            DISCOVERY_TIMEOUT 60
    )
endfunction()

# Fast, deterministic checks of one module at a time.
planck_add_test(planck_unit_tests LABEL unit SOURCES
    unit/core_test.cpp
    unit/sys_test.cpp
    unit/mem_test.cpp
    unit/ring_test.cpp
    unit/ladder_bitmap_test.cpp
    unit/order_book_test.cpp
    unit/wire_test.cpp
    unit/wire_fixture_test.cpp
    unit/following_test.cpp
    unit/book_image_test.cpp
    unit/replayed_reports_test.cpp
    unit/shard_test.cpp
    unit/net_test.cpp
    unit/perf_test.cpp
    unit/credentials_test.cpp
    unit/journal_test.cpp
)

# The wire format as files, shared with rust/planck-wire.
# See unit/wire_fixture_test.cpp.
target_compile_definitions(planck_unit_tests PRIVATE
    PLANCK_WIRE_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/wire/v5"
)

# Startup identity tests also run directly without GoogleTest.
add_executable(planck_identity_tests
    unit/identity_test.cpp
)

target_include_directories(planck_identity_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(planck_identity_tests PRIVATE
    planck::journal
)

add_test(
    NAME venue_identity
    COMMAND planck_identity_tests
)

set_tests_properties(venue_identity PROPERTIES
    LABELS unit
    TIMEOUT 30
)

# Instrument metadata and exact decimal conversions.
add_executable(
    planck_instrument_tests
    unit/instrument_test.cpp
)

target_link_libraries(
    planck_instrument_tests
    PRIVATE planck::instrument
)

add_test(
    NAME instrument_spec
    COMMAND planck_instrument_tests
)

set_tests_properties(
    instrument_spec
    PROPERTIES LABELS unit TIMEOUT 30
)

# Randomized checks against an independent model.
# Scale with PLANCK_TEST_SCALE.
planck_add_test(planck_property_tests LABEL property SOURCES
    property/book_differential_test.cpp
    property/shard_audit_test.cpp
    property/journal_replay_test.cpp
    property/book_image_test.cpp
)

# More than one thread, or real sockets on the loopback interface.
planck_add_test(planck_integration_tests LABEL integration SOURCES
    integration/ring_stress_test.cpp
    integration/shard_thread_test.cpp
    integration/gateway_test.cpp
    integration/feed_test.cpp
    integration/full_stack_test.cpp
    integration/journal_thread_test.cpp
    integration/recovery_test.cpp
    integration/replication_test.cpp
)

if(TARGET planckd)
    # Argument parsing and formatting shared by the programs in apps/.
    planck_add_test(planck_apps_tests LABEL unit SOURCES
        unit/apps_support_test.cpp
    )

    target_link_libraries(planck_apps_tests PRIVATE
        planck_apps_support
    )

    # The programs themselves, run as separate processes against each other.
    add_test(
        NAME apps_smoke
        COMMAND bash
            ${CMAKE_CURRENT_SOURCE_DIR}/e2e/apps_smoke.sh
            $<TARGET_FILE_DIR:planckd>
    )

    set_tests_properties(apps_smoke PROPERTIES
        LABELS e2e
        TIMEOUT 120
    )

    # Managed journal ownership and restart, with an actual client.
    add_test(NAME venue_identity_smoke
             COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/e2e/venue_identity_smoke.sh
                     $<TARGET_FILE_DIR:planckd>)
    set_tests_properties(venue_identity_smoke PROPERTIES LABELS e2e TIMEOUT 90)

    # Wire version 5: the identity planckd prints is the one on the feed, at
    # login and at the head of a snapshot. Read off raw sockets by a script
    # that shares no code with planck.
    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(Python3_FOUND)
        add_test(NAME wire_identity_smoke
                 COMMAND ${Python3_EXECUTABLE} -IB
                         ${CMAKE_CURRENT_SOURCE_DIR}/e2e/wire_identity_smoke.py
                         $<TARGET_FILE_DIR:planckd>)
        set_tests_properties(wire_identity_smoke PROPERTIES LABELS e2e TIMEOUT 120)

        # The other side of it: planck-mdtap beside a real planckd, through
        # a restart of the venue, and sent datagrams by venues it must not
        # believe.
        add_test(NAME feed_following_smoke
                 COMMAND ${Python3_EXECUTABLE} -IB
                         ${CMAKE_CURRENT_SOURCE_DIR}/e2e/feed_following_smoke.py
                         $<TARGET_FILE_DIR:planckd>)
        set_tests_properties(feed_following_smoke PROPERTIES LABELS e2e TIMEOUT 180)

        # And the order entry side: planck-client against a real planckd,
        # and against a venue that lets anybody in.
        add_test(NAME client_following_smoke
                 COMMAND ${Python3_EXECUTABLE} -IB
                         ${CMAKE_CURRENT_SOURCE_DIR}/e2e/client_following_smoke.py
                         $<TARGET_FILE_DIR:planckd>)
        set_tests_properties(client_following_smoke PROPERTIES LABELS e2e TIMEOUT 180)

        # And the standby: planck-standby beside a real planckd that has an
        # identity, through a restart, a promotion and the old venue's return.
        add_test(NAME standby_identity_smoke
                 COMMAND ${Python3_EXECUTABLE} -IB
                         ${CMAKE_CURRENT_SOURCE_DIR}/e2e/standby_identity_smoke.py
                         $<TARGET_FILE_DIR:planckd>)
        set_tests_properties(standby_identity_smoke PROPERTIES LABELS e2e TIMEOUT 180)

        # A start commits its generation before any of its ports answers.
        add_test(NAME identity_first_smoke
                 COMMAND ${Python3_EXECUTABLE} -IB
                         ${CMAKE_CURRENT_SOURCE_DIR}/e2e/identity_first_smoke.py
                         $<TARGET_FILE_DIR:planckd>)
        set_tests_properties(identity_first_smoke PROPERTIES LABELS e2e TIMEOUT 180)
    endif()

    add_test(
        NAME instrument_smoke
        COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/e2e/instrument_smoke.sh
                $<TARGET_FILE_DIR:planckd>
    )

    set_tests_properties(
        instrument_smoke
        PROPERTIES LABELS e2e TIMEOUT 120
    )

    # A venue, its standby, and a promotion, as separate processes.
    add_test(
        NAME replication_smoke
        COMMAND bash
            ${CMAKE_CURRENT_SOURCE_DIR}/e2e/replication_smoke.sh
            $<TARGET_FILE_DIR:planckd>
    )

    set_tests_properties(replication_smoke PROPERTIES
        LABELS e2e
        TIMEOUT 120
    )

    # A venue whose answers wait for its standby, as separate processes.
    add_test(
        NAME standby_wait_smoke
        COMMAND bash
            ${CMAKE_CURRENT_SOURCE_DIR}/e2e/standby_wait_smoke.sh
            $<TARGET_FILE_DIR:planckd>
    )

    set_tests_properties(standby_wait_smoke PROPERTIES
        LABELS e2e
        TIMEOUT 120
    )
endif()

if(TARGET planck-bench)
    # The small pieces the benchmark programs are built from.
    planck_add_test(planck_bench_tests LABEL unit SOURCES
        unit/bench_test.cpp
    )

    target_link_libraries(planck_bench_tests PRIVATE
        planck_bench_support
    )

    # The benchmark programs end to end.
    # Checks that they run, not how fast.
    add_test(
        NAME bench_smoke
        COMMAND bash
            ${CMAKE_CURRENT_SOURCE_DIR}/e2e/bench_smoke.sh
            $<TARGET_FILE_DIR:planckd>
            $<TARGET_FILE_DIR:planck-bench>
    )

    set_tests_properties(bench_smoke PROPERTIES
        LABELS e2e
        TIMEOUT 120
    )
endif()

if(TARGET planck_capi)
    # The C interface, checked from C++ against the engine it wraps.
    planck_add_test(planck_capi_tests LABEL capi SOURCES
        unit/capi_test.cpp
    )

    target_link_libraries(planck_capi_tests PRIVATE
        planck::capi
    )
endif()

# The scripts around the build, and the house rules no compiler checks.
add_test(
    NAME scripts_smoke
    COMMAND bash
        ${CMAKE_CURRENT_SOURCE_DIR}/e2e/scripts_smoke.sh
        ${PROJECT_SOURCE_DIR}
)

set_tests_properties(scripts_smoke PROPERTIES
    LABELS tools
    TIMEOUT 60
)

find_package(Python3 QUIET COMPONENTS Interpreter)

if(Python3_FOUND)
    add_test(
        NAME style
        COMMAND ${Python3_EXECUTABLE}
            ${PROJECT_SOURCE_DIR}/tools/check_style.py
            ${PROJECT_SOURCE_DIR}
    )

    add_test(
        NAME tools_selftest
        COMMAND ${Python3_EXECUTABLE}
            ${PROJECT_SOURCE_DIR}/tools/tests/test_tools.py
    )

    set_tests_properties(style tools_selftest PROPERTIES
        LABELS tools
        TIMEOUT 60
    )
endif()

# The Rust codec for the wire protocol, checked against the same fixture
# files as unit/wire_fixture_test.cpp. Skipped where there is no cargo.
find_program(CARGO_EXECUTABLE cargo)

if(CARGO_EXECUTABLE)
    add_test(
        NAME rust_wire
        COMMAND ${CARGO_EXECUTABLE} test --quiet
            --manifest-path
                ${PROJECT_SOURCE_DIR}/rust/planck-wire/Cargo.toml
            --target-dir
                ${PROJECT_BINARY_DIR}/rust-target
    )

    set_tests_properties(rust_wire PROPERTIES
        LABELS rust
        TIMEOUT 600
    )
endif()

# Offline checkpoint audit.
add_executable(
    planck_checkpoint_tests
    unit/checkpoint_test.cpp
)

target_include_directories(
    planck_checkpoint_tests
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(
    planck_checkpoint_tests
    PRIVATE planck::journal
)

add_test(
    NAME checkpoint_unit
    COMMAND planck_checkpoint_tests
)

set_tests_properties(
    checkpoint_unit
    PROPERTIES
        LABELS unit
        TIMEOUT 30
)

if(TARGET planck-checkpoint AND TARGET planckd)
    add_test(
        NAME checkpoint_smoke
        COMMAND bash
            ${CMAKE_CURRENT_SOURCE_DIR}/e2e/checkpoint_smoke.sh
            $<TARGET_FILE_DIR:planckd>
    )

    set_tests_properties(
        checkpoint_smoke
        PROPERTIES
            LABELS e2e
            TIMEOUT 120
    )
endif()

# Matching-state replay audit, independent of the daemon's running state.
add_executable(
    planck_state_audit_tests
    unit/state_audit_test.cpp
)

target_include_directories(
    planck_state_audit_tests
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(
    planck_state_audit_tests
    PRIVATE planck::audit
)

add_test(
    NAME state_audit_unit
    COMMAND planck_state_audit_tests
)

set_tests_properties(
    state_audit_unit
    PROPERTIES
        LABELS unit
        TIMEOUT 60
)

if(TARGET planck-state-audit AND TARGET planckd)
    add_test(
        NAME state_audit_smoke
        COMMAND bash
            ${CMAKE_CURRENT_SOURCE_DIR}/e2e/state_audit_smoke.sh
            $<TARGET_FILE_DIR:planckd>
    )

    set_tests_properties(
        state_audit_smoke
        PROPERTIES
            LABELS e2e
            TIMEOUT 120
    )
endif()
