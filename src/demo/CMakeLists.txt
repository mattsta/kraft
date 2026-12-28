set(DK_VERSION 0.3.0)
set(DK_ABI_UPDATE 0.3.0)

set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(APPLE)
    set(CMAKE_SHARED_MODULE_CREATE_C_FLAGS
        "${CMAKE_SHARED_MODULE_CREATE_C_FLAGS} -undefined dynamic_lookup")
    cmake_policy(SET CMP0042 NEW)
endif()

option(Build32Bit "Build 32-bit Library" OFF)

# C23 with GNU extensions (gnu23): the standard kraft and its datakit
# dependency compile at.  CMake emits the -std flag from it.
set(CMAKE_C_STANDARD 23)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wall -Wextra -Wno-missing-field-initializers")
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wstrict-aliasing -Wstrict-overflow -Wno-format-pedantic")

if(CMAKE_BUILD_TYPE MATCHES Debug)
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -O0 -DKRAFT_TEST_VERBOSE")
else()
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -O2")
endif()

# THE REFERENCE CODECS kraft ships for embedders:
#   entryCoder.c      the entry codec (internals.entry), the AppendEntries
#                     payload format;
#   protocolBinary.c  the wire codec (internals.protocol), a complete,
#                     portable kraftRpc frame format paired with entryCoder.
# Despite the directory's name this is production code: embedders link it
# ($<TARGET_OBJECTS:kraft-demo-impl>), kraft-loopy uses both, and kraft-test
# and kraft-sim compile the entry coder directly.  The target keeps its
# historical name so embedders' build files keep working.
#
# The rest of this directory (a libuv server adapter, its demo runner and a
# toy state machine) was removed: it had no users, no longer compiled, and
# is superseded by src/loopy-demo (kraft-loopy), the runnable example of
# kraft on loopy, the project's event loop.
add_library(kraft-demo-impl OBJECT
    entryCoder.c
    protocolBinary.c)

add_library(kraft-demo-impl-static STATIC $<TARGET_OBJECTS:kraft-demo-impl>)

set_target_properties(kraft-demo-impl-static PROPERTIES PREFIX "") # don't prefix "lib"

target_link_libraries(kraft-demo-impl-static kraft-static)
target_link_libraries(kraft-demo-impl-static datakit-static)

if(Build32Bit)
    set_target_properties(kraft-demo-impl-static
                          PROPERTIES COMPILE_FLAGS "-m32" LINK_FLAGS "-m32")
endif()
# vi:ai et sw=4 ts=4:
