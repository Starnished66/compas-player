#!/usr/bin/env python3
"""Keeps src/ easy to read: fails when a function, file or block grows past the limits,
or when two headers declare the same thing.

Run by every build. If it stops yours, split the function or file instead of raising a limit.
"""

import pathlib
import re
import sys

MAX_FUNCTION_LINES = 100
MAX_NESTING = 5
MAX_FILE_LINES = 1500

# Files that are generated or follow someone else's source, with the reason.
LONG_FILES = {
    "src/network/security/ca_bundle.c": "generated",
    "src/network/remote/control/remote_control_webapp.h": "generated",
    "src/audio/decoders/ape/ape_ffmpeg_core.c": "follows FFmpeg, kept easy to compare with it",
}
# A shared variable or function is declared in a header, not again in each file that uses it.
EXTERN_FILES = {
    "src/ui/text/i18n/i18n_catalog.c": "generated",
    "src/bootloader/selector/assets/": "generated",
    "src/core/system/runtime/code_lock.c": "symbols defined by the linker",
    "src/ui/shell/gui_navigation.c": "Cover Flow is optional",
    "src/ui/shell/gui_reload.c": "Cover Flow is optional",
}

# Declared in two headers on purpose, with the reason.
DECLARED_TWICE = {
    "cover_flow_open_albums": "optional module, weak for its caller",
    "ui_wake_notify": "weak for workers built without the UI",
    "mount_sd_card_if_needed": "the player and the bootloader each have their own",
}

COMMENT_OR_TEXT = re.compile(
    r"/\*.*?\*/|//[^\n]*|\"(?:\\.|[^\"\\\n])*\"|'(?:\\.|[^'\\\n])*'", re.S)
DIRECTIVE = re.compile(r"^[ \t]*#(?:[^\n]*\\\n)*[^\n]*", re.M)
FUNCTION_NAME = re.compile(r"(\w+)\s*\(")
DECLARED_FUNCTION = re.compile(r"^(?!static\b|typedef\b|return\b)[A-Za-z_][\w \t*]*?[ \t*](\w+)\([^;{}]*\)[^;{}]*;", re.M)
DECLARED_VARIABLES = re.compile(r"^extern [^;({]*;", re.M)
VARIABLE_NAME = re.compile(r"(\w+)\s*(?:\[[^\]]*\]\s*)*[,;]")


def blank(match):
    return re.sub(r"[^\n]", " ", match.group(0))


def functions(lines):
    """Yields (name, first line, length, nesting) for each function body."""
    depth = first = deepest = 0
    head = ""  # what came since the last declaration ended
    for number, line in enumerate(lines):
        for char in line + "\n":
            if char == "{":
                if depth == 0:
                    first, deepest = number, 0
                depth += 1
                deepest = max(deepest, depth)
            elif char == "}" and depth:
                depth -= 1
                if depth == 0:
                    name = FUNCTION_NAME.search(head)
                    if name and "=" not in head:
                        yield name.group(1), first + 1, number - first + 1, deepest - 1
                    head = ""
            elif depth == 0:
                head = "" if char == ";" else head + char


def check(path, root):
    name = path.relative_to(root).as_posix()
    text = COMMENT_OR_TEXT.sub(blank, path.read_text(errors="replace"))
    lines = DIRECTIVE.sub(blank, text).split("\n")
    if len(lines) > MAX_FILE_LINES and name not in LONG_FILES:
        yield f"{name}: {len(lines)} lines, the limit is {MAX_FILE_LINES}"
    for function, line, length, nesting in functions(lines):
        if length > MAX_FUNCTION_LINES:
            yield f"{name}:{line}: {function}() has {length} lines, the limit is {MAX_FUNCTION_LINES}"
        if nesting > MAX_NESTING:
            yield f"{name}:{line}: {function}() nests {nesting} levels, the limit is {MAX_NESTING}"
    if path.suffix == ".c" and not name.startswith(tuple(EXTERN_FILES)):
        for number, line in enumerate(lines):
            if re.match(r"extern\b", line):
                yield f"{name}:{number + 1}: extern belongs in a header"


def declared_twice(paths, root):
    owner = {}
    for path in paths:
        if path.suffix != ".h":
            continue
        name = path.relative_to(root).as_posix()
        text = DIRECTIVE.sub(blank, COMMENT_OR_TEXT.sub(blank, path.read_text(errors="replace")))
        declared = set(DECLARED_FUNCTION.findall(text))
        for variables in DECLARED_VARIABLES.findall(text):
            declared.update(VARIABLE_NAME.findall(variables))
        for item in sorted(declared - DECLARED_TWICE.keys()):
            if owner.setdefault(item, name) != name:
                yield f"{name}: {item} is already declared in {owner[item]}"


def main():
    root = pathlib.Path(__file__).resolve().parents[2]
    paths = sorted(p for p in (root / "src").rglob("*.[ch]") if "tests" not in p.parts)
    problems = [problem for path in paths for problem in check(path, root)]
    problems += declared_twice(paths, root)
    for problem in problems:
        print(problem, file=sys.stderr)
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
