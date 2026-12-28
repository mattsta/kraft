cmake_minimum_required(VERSION 4.1)

project(kraft C)

if (TARGET ${PROJECT_NAME})
    return()
endif()

# KRAFT_BUILD_DEMOS controls whether src/loopy-demo (kraft-loopy, the
# runnable example of kraft on loopy, and the server the multi-process
# linearizability tests drive) is built.  src/demo is always built: it
# holds only the reference codecs (kraft-demo-impl) that embedders link.
option(KRAFT_BUILD_DEMOS "Build the loopy-demo executables (kraft-loopy)" OFF)

# Dependencies through the shared DepsManager (cmake/deps-manager): a local
# checkout under deps/ when one exists, else fetched from its public
# repository.  The declarations are deps/deps.cmake.
include(cmake/deps-manager/DepsManager.cmake)
deps_init(DEFAULT_GIT_SHALLOW)
include(deps/deps.cmake)
deps_resolve()

add_subdirectory(src)
add_subdirectory(src/demo)
if(KRAFT_BUILD_DEMOS)
    add_subdirectory(src/loopy-demo)
endif()

# vi:ai et sw=4 ts=4:
