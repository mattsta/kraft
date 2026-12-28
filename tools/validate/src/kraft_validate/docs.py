"""Check that the documentation only names things that exist.

Documentation rots silently: a function renamed or removed in the code
stays in a guide forever, and readers copy it.  This check extracts every
kraft identifier the Markdown docs name, function calls `kraftFoo(`, types
`kraftFoo`, macros `KRAFT_FOO`, and local headers `"foo.h"`, and reports
each one that appears in no source or header file of the repository.

It errs on the side of reporting: an identifier that exists only in a
comment counts as existing, because the goal is to catch names that are
not in the code at all, not to judge every mention.
"""

from __future__ import annotations

import re
import shlex
from dataclasses import dataclass, field
from pathlib import Path

# Identifiers worth checking: kraft's own namespace.
IDENT = re.compile(r"\b(kraft[A-Z][A-Za-z0-9_]*|KRAFT_[A-Z0-9_]{3,})\b")
HEADER = re.compile(r'#include\s+"([^"]+\.h)"')
# A relative Markdown link target: [text](path) or [text](path#anchor).
LINK = re.compile(r"\]\(([^)#\s]+)(?:#[^)\s]*)?\)")

SOURCE_DIRS = ("src",)
SOURCE_SUFFIXES = (".c", ".h")
# Docs about the validation tooling quote historical names on purpose.
SKIP_DOCS = ("docs/validation/",)


@dataclass
class DocReport:
    path: Path
    missing_idents: list[tuple[int, str]] = field(default_factory=list)
    missing_headers: list[tuple[int, str]] = field(default_factory=list)
    broken_links: list[tuple[int, str]] = field(default_factory=list)
    bad_commands: list[tuple[int, str]] = field(default_factory=list)

    @property
    def problems(self) -> int:
        return (len(self.missing_idents) + len(self.missing_headers)
                + len(self.broken_links) + len(self.bad_commands))


def source_index(repo: Path) -> tuple[set[str], set[str]]:
    """(every kraft identifier in the sources and build files, every header
    basename).  Build files count because CMake options (KRAFT_BUILD_TESTS,
    ...) are real names a doc may cite."""
    idents: set[str] = set()
    headers: set[str] = set()
    for cm in [repo / "CMakeLists.txt", *(repo / "src").rglob("CMakeLists.txt")]:
        if cm.is_file():
            idents.update(IDENT.findall(cm.read_text(errors="replace")))
    for d in SOURCE_DIRS:
        for path in (repo / d).rglob("*"):
            if path.suffix not in SOURCE_SUFFIXES or not path.is_file():
                continue
            if path.suffix == ".h":
                headers.add(path.name)
            idents.update(IDENT.findall(path.read_text(errors="replace")))
    return idents, headers


def check_doc(path: Path, idents: set[str], headers: set[str]) -> DocReport:
    report = DocReport(path)
    seen_i: set[str] = set()
    seen_h: set[str] = set()
    for lineno, line in enumerate(path.read_text(errors="replace").splitlines(), 1):
        for name in IDENT.findall(line):
            if name not in idents and name not in seen_i:
                seen_i.add(name)
                report.missing_idents.append((lineno, name))
        for hdr in HEADER.findall(line):
            base = Path(hdr).name
            if base not in headers and base not in seen_h:
                seen_h.add(base)
                report.missing_headers.append((lineno, hdr))
        for target in LINK.findall(line):
            if "://" in target or target.startswith("mailto:"):
                continue
            if not (path.parent / target).exists():
                report.broken_links.append((lineno, target))
    return report


def doc_files(repo: Path) -> list[Path]:
    """Every Markdown file kraft owns: the README, docs/, and the READMEs
    beside the sources and tools (not dependencies or build output)."""
    files = [repo / "README.md"] if (repo / "README.md").exists() else []
    files += sorted((repo / "docs").rglob("*.md"))
    for d in ("src", "tools"):
        files += sorted(p for p in (repo / d).rglob("*.md")
                        if ".venv" not in p.parts)
    return files


def _names_checked(repo: Path, path: Path) -> bool:
    return not any(str(path.relative_to(repo)).startswith(s)
                   for s in SKIP_DOCS)


def check(repo: Path) -> list[DocReport]:
    from kraft_validate import cli  # the parser documented commands must satisfy
    idents, headers = source_index(repo)
    executables = {name: executable_options(srcs)
                   for name, srcs in executable_sources(repo).items()}
    validate_parser = cli.parser()
    reports = []
    for f in doc_files(repo):
        r = (check_doc(f, idents, headers) if _names_checked(repo, f)
             else DocReport(f))
        r.bad_commands = check_commands(f, executables, validate_parser)
        reports.append(r)
    return reports + check_workflows(repo, validate_parser)


# ---------------------------------------------------------------- commands
#
# A documented command that does not run is worse than none: readers copy
# it.  Two checks:
#   - every `kraft-validate ...` line is parsed by kraft-validate's own
#     argument parser, so a renamed subcommand, a removed option or a
#     wrong choice is reported with the parser's message;
#   - every `--long` option given to one of kraft's executables must exist
#     in that executable's own sources (as "--opt" or a getopt_long
#     {"opt", ...} entry), the sources found from CMake's add_executable.

ADD_EXE = re.compile(r"add_executable\(\s*([A-Za-z0-9_-]+)(.*?)\)", re.S)
FENCE = re.compile(r"^\s*```")
INLINE = re.compile(r"`([^`]+)`")
LONG_OPT = re.compile(r"^--([A-Za-z0-9][A-Za-z0-9-]*)")
# Tokens that mark a line as a sketch rather than a runnable command.
SKETCH = re.compile(r"[<>\[\]|$]|\.\.\.|^N$|^ID$")


def executable_sources(repo: Path) -> dict[str, list[Path]]:
    """{executable: its .c sources}, from every CMakeLists under src/."""
    out: dict[str, list[Path]] = {}
    for cm in (repo / "src").rglob("CMakeLists.txt"):
        text = cm.read_text(errors="replace")
        for name, body in ADD_EXE.findall(text):
            files = [cm.parent / t for t in body.split()
                     if t.endswith(".c") and "$<" not in t]
            out.setdefault(name, []).extend(f for f in files if f.is_file())
    return out


def executable_options(sources: list[Path]) -> set[str]:
    opts: set[str] = set()
    for src in sources:
        text = src.read_text(errors="replace")
        opts.update(re.findall(r'"--([A-Za-z0-9][A-Za-z0-9-]*)', text))
        opts.update(re.findall(r'\{\s*"([A-Za-z0-9][A-Za-z0-9-]*)"\s*,', text))
    return opts


def code_segments(text: str):
    """(line number, code, fenced) for every fenced-block line and inline
    span.  An inline span may name a command without its arguments."""
    fenced = False
    for lineno, line in enumerate(text.splitlines(), 1):
        if FENCE.match(line):
            fenced = not fenced
            continue
        if fenced:
            yield lineno, line, True
        else:
            for span in INLINE.findall(line):
                yield lineno, span, False


def _command_tokens(code: str) -> list[str]:
    """The tokens of one shell-ish command: up to a comment, pipe or ;."""
    code = code.split(" #", 1)[0].strip().rstrip("\\").strip()
    for sep in (" && ", " ; ", " | "):
        code = code.split(sep, 1)[0]
    try:
        return shlex.split(code)
    except ValueError:
        return code.split()


def check_commands(path: Path, executables: dict[str, set[str]],
                   validate_parser) -> list[tuple[int, str]]:
    return _check_code_lines(code_segments(path.read_text(errors="replace")),
                             executables, validate_parser)


def _check_code_lines(segments, executables: dict[str, set[str]],
                      validate_parser) -> list[tuple[int, str]]:
    problems: list[tuple[int, str]] = []
    for lineno, code, fenced in segments:
        tokens = _command_tokens(code)
        for i, tok in enumerate(tokens):
            name = Path(tok).name
            rest = tokens[i + 1:]
            if name == "kraft-validate":
                if any(SKETCH.search(t) for t in rest) or not rest:
                    break
                err = _parse_error(validate_parser, rest)
                if err and not fenced and "arguments are required" in err:
                    err = None  # a mention of a command, not a run of it
                if err:
                    problems.append((lineno, f"kraft-validate {' '.join(rest)}: {err}"))
                break
            if name in executables:
                for t in rest:
                    m = LONG_OPT.match(t)
                    if m and m.group(1).split("=")[0] not in executables[name]:
                        problems.append(
                            (lineno, f"{name}: no option --{m.group(1)}"))
                break
    return problems


def _parse_error(parser, argv: list[str]) -> str | None:
    import contextlib
    import io
    err = io.StringIO()
    try:
        with contextlib.redirect_stderr(err), contextlib.redirect_stdout(io.StringIO()):
            parser.parse_args(argv)
    except SystemExit as exc:
        if exc.code not in (0, None):
            lines = err.getvalue().strip().splitlines()
            return lines[-1] if lines else f"exit {exc.code}"
    return None


def check_workflows(repo: Path, validate_parser) -> list[DocReport]:
    """The same command check over CI: every `kraft-validate` command a
    workflow runs must parse.  Lines whose arguments come from workflow
    variables (`$LEVEL`, `${{ matrix.profile }}`) are skipped."""
    reports = []
    for wf in sorted((repo / ".github" / "workflows").glob("*.yml")):
        r = DocReport(wf)
        for lineno, line in enumerate(wf.read_text(errors="replace").splitlines(), 1):
            code = re.sub(r"^\s*(-\s*)?run:\s*", "", line)
            # Commands only: a `run:` value or a line of a run block, never
            # a step name that happens to mention the tool.
            if "kraft-validate" not in code or re.match(r"\s*(-\s*)?name:", line):
                continue
            r.bad_commands += [(lineno, what) for _, what in
                               _check_code_lines([(lineno, code, True)],
                                                 {}, validate_parser)]
        reports.append(r)
    return reports
