# Kraft Loopy Demo - Modern Raft Server Network Platform
#
# This is a demo/example of using kraft as a consensus library.
# It is 100% isolated from kraft core - kraft knows nothing about this code.
#
# Architecture:
#   loopy-demo (this) --depends-on--> kraft (consensus library)
#   loopy-demo (this) --depends-on--> loopy (event loop)

set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# gnu23, the standard of the whole first-party tree.
# C23 with GNU extensions (gnu23): the standard kraft and its datakit
# dependency compile at.  CMake emits the -std flag from it.
set(CMAKE_C_STANDARD 23)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wall -Wextra -Wno-missing-field-initializers")
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wstrict-aliasing -Wstrict-overflow")

# THE FORMAT GROUP IS AN ERROR HERE, and this is the only place it
# can be.  These sources are compiled by no consumer's build — every
# embedder's configure passes -DKRAFT_BUILD_DEMOS=OFF — so twenty-three
# `%lu`-for-uint64_t mismatches accumulated in loopyServer.c and two
# in loopyKV.c with nothing to report them, while consumer sweeps
# went on editing the files.  kraft's own build is the one that
# compiles this tree, so the floor lives on kraft's own line.
#
# THE FORMAT GROUP ONLY.  The same unit carries thirty-six
# -Wdeprecated-declarations (raw malloc/free/realloc against
# datakit's attributes); that is a separate finding and promoting it
# in the same breath would make this a build break rather than a
# floor.
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wformat -Werror=format")

if(CMAKE_BUILD_TYPE MATCHES Debug)
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -O0 -g")
else()
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -O2")
endif()

# Threading required
find_package(Threads REQUIRED)

# mbedtls exists only when loopy is configured with USE_TLS=ON.  None of
# the sources here call TLS directly, so link it only when loopy built it.
set(LOOPY_DEMO_TLS_LIBS "")
if(TARGET mbedtls)
    set(LOOPY_DEMO_TLS_LIBS mbedtls mbedx509 mbedcrypto)
endif()

# ============================================================================
# Core Module Objects
# ============================================================================
add_library(loopy-demo-impl OBJECT
    # Connection management (wraps loopyStream)
    loopyConnection.c

    # Timer management (election/heartbeat timers)
    loopyTimers.c

    # Transport layer (TCP server + outbound connections)
    loopyTransport.c

    # Session layer (handshake protocol, message framing)
    loopySession.c

    # Platform orchestration (server lifecycle, integration)
    loopyPlatform.c

    # Cluster membership and discovery
    loopyCluster.c

    # High-level server API
    loopyServer.c

    # Demo key-value state machine
    loopyKV.c

    # Client API (external TCP listener for KV commands)
    loopyClientAPI.c
)

# ============================================================================
# Static Library
# ============================================================================
add_library(loopy-demo-static STATIC $<TARGET_OBJECTS:loopy-demo-impl>)
set_target_properties(loopy-demo-static PROPERTIES PREFIX "")
set_target_properties(loopy-demo-static PROPERTIES OUTPUT_NAME loopy-demo)

# Link dependencies
target_link_libraries(loopy-demo-static
    kraft-static
    kraft-demo-impl-static   # entryCoder + protocolBinary, the wire codecs
    loopy-static
    datakit-static
    ${LOOPY_DEMO_TLS_LIBS}
    Threads::Threads
)

# ============================================================================
# Echo Test Binary (Phase 1 verification)
# ============================================================================
add_executable(loopy-echo-test
    loopyEchoTest.c
    $<TARGET_OBJECTS:loopy-demo-impl>
)

target_link_libraries(loopy-echo-test
    kraft-static
    kraft-demo-impl-static   # entryCoder + protocolBinary, the wire codecs
    loopy-static
    datakit-static
    ${LOOPY_DEMO_TLS_LIBS}
    Threads::Threads
)

if(APPLE)
    add_custom_command(TARGET loopy-echo-test POST_BUILD
        COMMAND dsymutil loopy-echo-test
        COMMENT "Generating OS X Debug Info for loopy-echo-test")
endif()

# ============================================================================
# Handshake Test Binary (Phase 3 verification)
# ============================================================================
add_executable(loopy-handshake-test
    loopyHandshakeTest.c
    $<TARGET_OBJECTS:loopy-demo-impl>
)

target_link_libraries(loopy-handshake-test
    kraft-static
    kraft-demo-impl-static   # entryCoder + protocolBinary, the wire codecs
    loopy-static
    datakit-static
    ${LOOPY_DEMO_TLS_LIBS}
    Threads::Threads
)

if(APPLE)
    add_custom_command(TARGET loopy-handshake-test POST_BUILD
        COMMAND dsymutil loopy-handshake-test
        COMMENT "Generating OS X Debug Info for loopy-handshake-test")
endif()

# ============================================================================
# CLI Binary (kraft-loopy)
# ============================================================================
add_executable(kraft-loopy
    main.c
    $<TARGET_OBJECTS:loopy-demo-impl>
)

target_link_libraries(kraft-loopy
    kraft-static
    kraft-demo-impl-static   # entryCoder + protocolBinary, the wire codecs
    kvidxkit-static
    loopy-static
    datakit-static
    ${LOOPY_DEMO_TLS_LIBS}
    Threads::Threads
)

if(APPLE)
    add_custom_command(TARGET kraft-loopy POST_BUILD
        COMMAND dsymutil kraft-loopy
        COMMENT "Generating OS X Debug Info for kraft-loopy")
endif()

# ============================================================================
# Tests
# ============================================================================
enable_testing()

add_test(NAME LoopyDemo_EchoTest
    COMMAND loopy-echo-test)
set_tests_properties(LoopyDemo_EchoTest PROPERTIES
    TIMEOUT 30
    LABELS "loopy-demo;echo;quick")

add_test(NAME LoopyDemo_HandshakeTest
    COMMAND loopy-handshake-test 19000)
set_tests_properties(LoopyDemo_HandshakeTest PROPERTIES
    TIMEOUT 60
    LABELS "loopy-demo;handshake;protocol")

message(STATUS "Loopy Demo enabled:")
message(STATUS "  Build CLI:          make kraft-loopy")
message(STATUS "  Build echo test:    make loopy-echo-test")
message(STATUS "  Build handshake:    make loopy-handshake-test")
message(STATUS "  Run CLI:            ./kraft-loopy --listen 127.0.0.1:5001")
message(STATUS "  Run echo test:      ./loopy-echo-test")
message(STATUS "  Run handshake:      ./loopy-handshake-test")

# vi:ai et sw=4 ts=4:
