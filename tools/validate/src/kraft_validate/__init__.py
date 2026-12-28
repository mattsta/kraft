"""kraft-validate: build kraft in named profiles and run hierarchical suites.

Layers, each usable on its own:

    toolchain  find a C23 compiler and the linker that goes with it
    profiles   named build configurations (debug, asan, tsan, release)
    build      configure + build a profile into its own tree
    suites     load the suite file; select and expand cases for a level
    runner     run cases in parallel with hard timeouts; collect results
    results    write results.jsonl / summary.json / summary.txt
    cli        the `kraft-validate` command
"""

__all__ = ["__version__"]
__version__ = "0.1.0"
