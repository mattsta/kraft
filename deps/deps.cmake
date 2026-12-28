# deps.cmake - kraft dependency declarations (cmake/deps-manager/DepsManager.cmake)
#
# Each resolves to DEPS_<NAME>_PATH, else deps/<name>/ (a checkout or a
# symlink to one), else its public repository at TAG, fetched into the build
# tree and linked as deps/<name> (the sources include "../deps/<name>/...").
# DEPS_MODE=remote fetches every one.  Local overrides: deps/.local.cmake.

deps_add(datakit
    GIT https://github.com/mattsta/datakit.git
    TAG main
)

deps_add(kvidxkit
    GIT https://github.com/mattsta/kvidxkit.git
    TAG main
)

# Only the example (src/loopy-demo) runs on loopy; kraft itself does not.
if(KRAFT_BUILD_DEMOS)
    deps_add(loopy
        GIT https://github.com/mattsta/loopy.git
        TAG main
    )
endif()
