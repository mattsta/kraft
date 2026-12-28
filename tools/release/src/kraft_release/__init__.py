"""kraft-release: cut kraft's public release.

A release is one parentless commit holding the internal tree minus the
paths release.toml strips, written to a local branch for the operator to
force-push.  Internal history never reaches it.

    config   read release.toml
    release  list, strip, scan and write the release tree (git plumbing
             only: the working tree and the current branch are never
             touched)
    cli      the `kraft-release` command
"""

__all__ = ["__version__"]
__version__ = "0.1.0"
