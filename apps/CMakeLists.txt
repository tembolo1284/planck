# Helpers shared by the command line programs.
add_library(planck_apps_support STATIC support.cpp)

target_include_directories(
    planck_apps_support
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(
    planck_apps_support
    PUBLIC planck::net
)

# Startup-only ownership shared by both journal-writing programs.
add_library(planck_venue_identity STATIC venue_identity.cpp)

target_link_libraries(
    planck_venue_identity
    PUBLIC
        planck_apps_support
        planck::journal
)

# The venue.
add_executable(planckd planckd.cpp)

target_link_libraries(
    planckd
    PRIVATE
        planck_apps_support
        planck::gateway
        planck::feed
        planck::journal
        planck::recovery
        planck::replication
        planck_venue_identity
)

target_link_libraries(planckd PRIVATE planck::instrument)

# Follows a venue and keeps a copy of its journal.
add_executable(planck-standby planck_standby.cpp)

target_link_libraries(
    planck-standby
    PRIVATE
        planck_apps_support
        planck::replication
        planck_venue_identity
)

# An order entry client to type at or script.
add_executable(planck-client planck_client.cpp)

target_link_libraries(
    planck-client
    PRIVATE
        planck_apps_support
        planck::wire
)

# A market data viewer.
add_executable(planck-mdtap planck_mdtap.cpp)

target_link_libraries(
    planck-mdtap
    PRIVATE
        planck_apps_support
        planck::feed
)

# Reads a journal: checks it, summarises it, or prints every command.
add_executable(planck-replay planck_replay.cpp)

target_link_libraries(
    planck-replay
    PRIVATE
        planck_apps_support
        planck::journal
)

# Offline journal prefix audit.
# This is not a matching-engine snapshot.
add_executable(
    planck-checkpoint
    planck_checkpoint.cpp
)

target_link_libraries(
    planck-checkpoint
    PRIVATE
        planck_apps_support
        planck::journal
)

# Offline, read-only matching-state audit.
add_executable(
    planck-state-audit
    planck_state_audit.cpp
)

target_link_libraries(
    planck-state-audit
    PRIVATE
        planck_apps_support
        planck::audit
        planck::instrument
)
