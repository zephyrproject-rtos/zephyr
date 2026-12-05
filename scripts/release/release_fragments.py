#!/usr/bin/env python3
# SPDX-FileCopyrightText: Måns Ansgariusson <mansgariusson@gmail.com>
# SPDX-License-Identifier: Apache-2.0

import argparse
import difflib
import re
import shutil
import subprocess
import sys
import tempfile
from fnmatch import fnmatchcase
from pathlib import Path

import yaml

ZEPHYR_BASE = Path(__file__).resolve().parents[2]
RELEASES_DIR = ZEPHYR_BASE / "doc" / "releases"
DRAFT_DIR = RELEASES_DIR / "draft"
FRAGMENTS_DIR = DRAFT_DIR / "fragments"
TEMPLATE_DIR = RELEASES_DIR / "template"
FRAGMENT_TEMPLATE = TEMPLATE_DIR / "fragment.template"
MAINTAINERS_FILE = ZEPHYR_BASE / "MAINTAINERS.yml"
SECTIONS_FILE = RELEASES_DIR / "sections.yml"
INVENTORY_SCRIPT = ZEPHYR_BASE / "scripts" / "release" / "gen_change_inventory.py"
RELEASES_INDEX = RELEASES_DIR / "index.rst"
DRAFT_TOCTREE_ENTRY = "   draft/index\n"

DOCUMENTS = {
    "release-notes": "release notes",
    "migration-guide": "migration guide",
}
INVENTORY = "change-inventory"
CURATED = ("highlights.rst.inc", "security-notice.rst.inc")
SKELETON = ("index.rst", "release-notes.rst", "migration-guide.rst", "security-notice.rst")
META_TAGS = ("area", "pr")
DIRECTIVE = ".. release-fragments::"
BLANK = ("", None, 0)

FRAGMENT_NAME = re.compile(r"[a-z0-9]+(-[a-z0-9]+)*")
TAG_PATTERN = re.compile(r"^::\s*([\w-]+)\s*::", re.MULTILINE)
PR_PATTERN = re.compile(r"#?(\d+)")
NON_PARAGRAPH = re.compile(r"\s|\.\.|[*+-]\s|#\.\s|\d+\.\s|[=+|]|:[^:`\s][^:`]*:(\s|$)")
SECTION_KEYS = {"areas", "subsections", "split"}

def display_path(path):
    path = Path(path).resolve()
    return path.relative_to(ZEPHYR_BASE) if path.is_relative_to(ZEPHYR_BASE) else path


def fragment_error(path, line, message):
    error = ValueError(f"{path}:{line}: {message}")
    error.location = (Path(path), line, message)
    return error


def line_of(text, offset):
    return text.count("\n", 0, offset) + 1


def is_comment_only(text):
    lines = [line.strip() for line in text.splitlines() if line.strip()]
    return all(line.startswith("..") and "::" not in line for line in lines)


def read_blocks(path):
    text = Path(path).read_text(encoding="utf-8")
    matches = list(TAG_PATTERN.finditer(text))
    blocks = {}

    for match, following in zip(matches, [*matches[1:], None], strict=True):
        tag = match.group(1).lower()
        line = line_of(text, match.start())
        if tag not in META_TAGS and tag not in DOCUMENTS:
            raise fragment_error(path, line, f"unknown tag '::{tag}::'")
        if tag in blocks:
            raise fragment_error(path, line, f"duplicate '::{tag}::'")

        raw = text[match.end() : following.start() if following else len(text)]
        body = raw.strip()
        lead = len(raw) - len(raw.lstrip())
        blocks[tag] = (body, line_of(text, match.end() + lead) if body else line)

    return blocks


def parse_fragment(path):
    blocks = read_blocks(path)
    fragment = {"path": Path(path)}

    for tag in META_TAGS:
        text, line = blocks.pop(tag, ("", 1))
        if not text:
            raise fragment_error(path, line, f"missing or empty '::{tag}::'")
        if "\n" in text:
            raise fragment_error(path, line, f"'::{tag}::' must be a single line")
        fragment[tag] = text
        fragment[f"{tag}_line"] = line

    try:
        fragment["pr"] = parse_prs(fragment["pr"])
    except ValueError as err:
        raise fragment_error(path, fragment["pr_line"], f"'::pr::': {err}") from None

    fragment["content"] = {
        tag: block for tag, block in blocks.items() if not is_comment_only(block[0])
    }
    if not fragment["content"]:
        raise fragment_error(path, 1, f"no content in any of {', '.join(DOCUMENTS)}")

    return fragment


def load_yaml(path):
    try:
        return yaml.safe_load(Path(path).read_text(encoding="utf-8"))
    except yaml.YAMLError as err:
        raise ValueError(f"{path}: {err}") from err


def load_areas(path=MAINTAINERS_FILE):
    data = load_yaml(path)
    if not isinstance(data, dict):
        raise ValueError(f"{path}: expected a mapping of areas")
    return set(data)


def parse_section(title, value):
    if isinstance(value, list):
        return title, value, []
    unknown = set(value) - SECTION_KEYS
    if unknown:
        raise ValueError(f"section {title!r}: unknown keys {sorted(unknown)}")
    named = list(value.get("subsections", {}).items())
    return title, value.get("areas", []), [*named, (None, value.get("split", []))]


def load_sections(path=SECTIONS_FILE):
    data = load_yaml(path)
    try:
        extra_areas = set(data.get("extra-areas", []))
        sections = [parse_section(title, value) for title, value in data["sections"].items()]
    except (AttributeError, KeyError, TypeError, ValueError) as err:
        raise ValueError(f"{path}: malformed sections file ({err})") from err
    return sections, extra_areas


def load_config():
    sections, extra_areas = load_sections()
    return load_areas() | extra_areas, sections


def fragment_files(fragments_dir):
    return sorted(Path(fragments_dir).glob("*.rst"))


def matches_any(area, patterns):
    return any(fnmatchcase(area.casefold(), pattern.casefold()) for pattern in patterns)


def derived_subsection(area, section):
    name = area.split(": ", 1)[-1]
    return name.removeprefix(f"{section} ") if name != section else name


def unknown_area(area, areas):
    matches = difflib.get_close_matches(area, sorted(areas), n=3)
    hint = f" (did you mean {', '.join(map(repr, matches))}?)" if matches else ""
    return f"unknown area {area!r}{hint}"


def subsection_key(subsection):
    return (subsection is not None, (subsection or "").casefold())


def placement_of(fragment, areas, sections):
    area = fragment["area"]
    path = fragment["path"]
    line = fragment["area_line"]

    if area not in areas:
        raise fragment_error(path, line, unknown_area(area, areas))

    for title, section_areas, subsections in sections:
        for subtitle, subsection_areas in subsections:
            if matches_any(area, subsection_areas):
                return title, subtitle or derived_subsection(area, title)
        if matches_any(area, section_areas):
            return title, None

    sections_file = SECTIONS_FILE.relative_to(ZEPHYR_BASE)
    raise fragment_error(path, line, f"area {area!r} is not mapped to a section in {sections_file}")


def load_fragments(fragments_dir, areas, sections):
    grouped = {}
    for path in fragment_files(fragments_dir):
        fragment = parse_fragment(path)
        section, subsection = placement_of(fragment, areas, sections)
        grouped.setdefault(section, {}).setdefault(subsection, []).append(fragment)

    return {
        section: dict(sorted(subsections.items(), key=lambda item: subsection_key(item[0])))
        for section, subsections in sorted(grouped.items(), key=lambda item: item[0].casefold())
    }


def label_of(fragment, document, prefix):
    return f"{prefix}-{fragment['path'].stem}-{document}"


def heading(text, char):
    return [(text, None, 0), (char * len(text), None, 0), BLANK]


def ends_with_paragraph(text):
    last_block = re.split(r"\n\s*\n", text)[-1]
    indented = any(line[:1].isspace() for line in last_block.splitlines())
    return not indented and not NON_PARAGRAPH.match(last_block)


def trailer_of(prs, see_also):
    refs = [f"the :ref:`{DOCUMENTS[other]} <{label}>`" for other, label in see_also.items()]
    see = f"; see {' and '.join(refs)}" if refs else ""
    return f"({', '.join(f':github:`{pr}`' for pr in prs)}{see})"


def render_entry(fragments, document, prefix):
    body = []
    see_also = {}

    for index, fragment in enumerate(fragments):
        path = fragment["path"]
        text, first_line = fragment["content"][document]
        others = [other for other in fragment["content"] if other != document]
        if index:
            body.append(BLANK)
        if others:
            body += [(f".. _{label_of(fragment, document, prefix)}:", path, first_line), BLANK]
        for other in others:
            see_also.setdefault(other, label_of(fragment, other, prefix))
        body += [(line, path, first_line + offset) for offset, line in enumerate(text.splitlines())]

    last = fragments[-1]
    text, first_line = last["content"][document]
    if not ends_with_paragraph(text):
        body.append(BLANK)
    last_line = first_line + text.count("\n")
    body.append((trailer_of(last["pr"], see_also), last["path"], last_line))

    indented = [
        (f"  {line}" if line.strip() else "", source, lineno) for line, source, lineno in body
    ]
    first_text, first_source, first_lineno = indented[0]
    return [(f"* {first_text[2:]}", first_source, first_lineno), *indented[1:], BLANK]


def group_by_pr(fragments):
    groups = {}
    for fragment in sorted(fragments, key=lambda f: (f["area"].casefold(), f["path"].name)):
        groups.setdefault(tuple(fragment["pr"]), []).append(fragment)
    return list(groups.values())


def render(grouped, document, prefix="draft"):
    lines = []

    for section, subsections in grouped.items():
        section_lines = []
        for subsection, fragments in subsections.items():
            entries = group_by_pr(f for f in fragments if document in f["content"])
            if not entries:
                continue
            if subsection:
                section_lines += heading(subsection, "=")
            for entry in entries:
                section_lines += render_entry(entry, document, prefix)
        if section_lines:
            lines += heading(section, "*") + section_lines

    return lines


def render_text(lines):
    return "".join(f"{text}\n" for text, _, _ in lines)


def read_series():
    path = DRAFT_DIR / "version.rst.inc"
    text = path.read_text(encoding="utf-8")
    match = re.search(r"^\.\. \|version\| replace:: (\d+\.\d+)\.\d+$", text, re.MULTILINE)
    if match is None:
        raise ValueError(f"{path}: expected a |version| substitution such as 4.6.0")
    return match[1]


def check_fragments():
    areas, sections = load_config()
    problems = [
        (path, 1, f"fragments belong in {display_path(FRAGMENTS_DIR)}")
        for directory in sorted(RELEASES_DIR.glob("*/fragments"))
        if directory != FRAGMENTS_DIR
        for path in fragment_files(directory)
    ]

    for path in fragment_files(FRAGMENTS_DIR):
        try:
            placement_of(parse_fragment(path), areas, sections)
        except ValueError as err:
            problems.append(getattr(err, "location", (path, 1, str(err))))

    return problems


def cmd_check(args):
    problems = check_fragments()
    for path, line, message in problems:
        print(f"{display_path(path)}:{line}: {message}", file=sys.stderr)
    return 1 if problems else 0


def new_fragment(area, prs):
    blocks = read_blocks(FRAGMENT_TEMPLATE)
    lines = [f"::area:: {area}", f"::pr:: {', '.join(prs)}".rstrip()]
    for document in DOCUMENTS:
        lines += ["", f"::{document}::", blocks[document][0]]
    return "\n".join(lines) + "\n"


def parse_prs(text):
    prs = text.replace(",", " ").split()
    if not all(PR_PATTERN.fullmatch(pr) for pr in prs):
        raise ValueError(f"{text!r}: expected pull request numbers, e.g. 12345")
    return [PR_PATTERN.fullmatch(pr).group(1) for pr in prs]


def ask(prompt, default=""):
    answer = input(f"{prompt} [{default}]: " if default else f"{prompt}: ").strip()
    return answer or default


def enable_completion(words):
    try:
        import readline
    except ImportError:
        return

    def complete(text, state):
        found = [word for word in words if word.casefold().startswith(text.casefold())]
        return found[state] if state < len(found) else None

    readline.set_completer(complete)
    readline.set_completer_delims("")
    if "libedit" in (readline.__doc__ or ""):
        readline.parse_and_bind("bind ^I rl_complete")
    else:
        readline.parse_and_bind("tab: complete")


def matching_areas(query, areas):
    query = query.casefold()
    found = [area for area in areas if query in area.casefold()]
    return found or difflib.get_close_matches(query, areas, n=10, cutoff=0.5)


def ask_area(areas):
    areas = sorted(areas, key=str.casefold)
    enable_completion(areas)
    query = ask("Area (Tab completes; part of a name lists the matches)")
    while True:
        if query in areas:
            return query
        found = matching_areas(query, areas) if query else []
        if len(found) == 1:
            print(f"area: {found[0]}")
            return found[0]
        if not found:
            query = ask("No matching area, search again")
            continue
        for number, area in enumerate(found[:20], 1):
            print(f"  {number:2}. {area}")
        if len(found) > 20:
            print(f"  ... {len(found) - 20} more, narrow the search")
        query = ask("Number, or search again")
        if query.isdigit() and 1 <= int(query) <= min(len(found), 20):
            return found[int(query) - 1]


def ask_prs():
    while True:
        try:
            return parse_prs(ask("Pull request number (empty if not open yet)"))
        except ValueError as err:
            print(err)


def default_name(area, prs):
    stem = "-".join([re.sub(r"[^a-z0-9]+", "-", area.casefold()).strip("-"), *prs])
    name, counter = stem, 2
    while (FRAGMENTS_DIR / f"{name}.rst").exists():
        name, counter = f"{stem}-{counter}", counter + 1
    return name


def name_problem(name):
    if not FRAGMENT_NAME.fullmatch(name):
        return f"{name!r}: use lowercase letters, digits and dashes"
    path = FRAGMENTS_DIR / f"{name}.rst"
    if path.exists():
        return f"{display_path(path)} already exists"
    return None


def ask_name(default):
    while True:
        name = ask("File name", default)
        problem = name_problem(name)
        if problem is None:
            return name
        print(problem)


def fragments_for(prs):
    found = []
    for path in fragment_files(FRAGMENTS_DIR):
        try:
            text, _ = read_blocks(path).get("pr", ("", 1))
            if set(parse_prs(text)) & set(prs):
                found.append(path)
        except ValueError:
            continue
    return found


def cmd_new(args):
    areas, sections = load_config()
    if not sys.stdin.isatty():
        raise ValueError("run in a terminal: the command asks for the area and pull request")
    try:
        area = ask_area(areas)
        prs = ask_prs()
        name = ask_name(default_name(area, prs))
    except (EOFError, KeyboardInterrupt):
        print()
        return 1

    path = FRAGMENTS_DIR / f"{name}.rst"
    placement = placement_of({"area": area, "path": path, "area_line": 1}, areas, sections)
    same_pr = fragments_for(prs)
    try:
        with path.open("x", encoding="utf-8") as fragment:
            fragment.write(new_fragment(area, prs))
    except FileExistsError:
        raise ValueError(f"{display_path(path)} already exists") from None

    print(f"created {display_path(path)}, listed under {' / '.join(filter(None, placement))}")
    for other in same_pr:
        print(f"{display_path(other)} covers the same pull request: consider adding to it instead")
    print("fill in the entries and delete the one you do not need")
    if not prs:
        print("fill in ::pr:: once the pull request is open")
    return 0


def cmd_render(args):
    grouped = load_fragments(FRAGMENTS_DIR, *load_config())
    for document in DOCUMENTS:
        print(render_text(render(grouped, document)), end="")


def freeze_document(path, document, grouped, prefix):
    text = path.read_text(encoding="utf-8")
    directive = f"{DIRECTIVE} {document}\n"
    if directive not in text:
        raise ValueError(f"{path}: '{directive.strip()}' not found")
    rendered = render_text(render(grouped, document, prefix))
    path.write_text(text.replace(directive, rendered).rstrip("\n") + "\n", encoding="utf-8")


def cmd_inventory(args):
    title = f"Zephyr {read_series()} change inventory (Working Draft)"
    output = DRAFT_DIR / INVENTORY
    with tempfile.TemporaryDirectory(dir=DRAFT_DIR, prefix=".inventory-") as staging:
        generated = Path(staging) / INVENTORY
        command = [sys.executable, str(INVENTORY_SCRIPT), "--title", title]
        command += ["--label", "change_inventory_draft", args.start, args.end, str(generated)]
        subprocess.run(command, check=True, cwd=ZEPHYR_BASE)
        if output.exists():
            shutil.rmtree(output)
        generated.rename(output)
    print(f"regenerated {display_path(output)}")
    return 0


def legacy_documents(series):
    names = (f"release-notes-{series}.rst", f"migration-guide-{series}.rst")
    return [RELEASES_DIR / name for name in names if (RELEASES_DIR / name).exists()]


def add_to_releases_index(series):
    entry = f"{DRAFT_TOCTREE_ENTRY}   zephyr-{series}/index\n"
    text = RELEASES_INDEX.read_text(encoding="utf-8").replace(DRAFT_TOCTREE_ENTRY, entry, 1)
    RELEASES_INDEX.write_text(text, encoding="utf-8")


def inventory_generated():
    placeholder = TEMPLATE_DIR / INVENTORY / "index.rst"
    draft = DRAFT_DIR / INVENTORY / "index.rst"
    return draft.read_text(encoding="utf-8") != placeholder.read_text(encoding="utf-8")


def cmd_freeze(args):
    series = read_series()
    output = RELEASES_DIR / f"zephyr-{series}"
    if output.exists():
        raise ValueError(f"{display_path(output)} already exists")
    legacy = legacy_documents(series)
    if legacy:
        names = ", ".join(display_path(path).as_posix() for path in legacy)
        raise ValueError(f"Zephyr {series} is already documented in {names}: labels would clash")
    if DRAFT_TOCTREE_ENTRY not in RELEASES_INDEX.read_text(encoding="utf-8"):
        raise ValueError(f"{display_path(RELEASES_INDEX)}: toctree entry 'draft/index' not found")
    if not inventory_generated():
        raise ValueError("the draft has no change inventory: generate it with inventory START END")

    grouped = load_fragments(FRAGMENTS_DIR, *load_config())

    output.mkdir()
    try:
        for name in SKELETON:
            text = (DRAFT_DIR / name).read_text(encoding="utf-8")
            text = text.replace(" (Working Draft)", "").replace("_draft", f"_{series}")
            (output / name).write_text(text, encoding="utf-8")
        for name in ("version.rst.inc", *CURATED):
            shutil.copyfile(DRAFT_DIR / name, output / name)
        for document in DOCUMENTS:
            freeze_document(output / f"{document}.rst", document, grouped, f"zephyr-{series}")
        shutil.copytree(DRAFT_DIR / INVENTORY, output / INVENTORY)
        for path in (output / INVENTORY).glob("*.rst"):
            text = path.read_text(encoding="utf-8").replace(" (Working Draft)", "")
            text = text.replace("change_inventory_draft", f"change_inventory_{series}")
            path.write_text(text, encoding="utf-8")
    except BaseException:
        shutil.rmtree(output)
        raise

    for path in fragment_files(FRAGMENTS_DIR):
        path.unlink()
    for name in CURATED:
        shutil.copyfile(TEMPLATE_DIR / name, DRAFT_DIR / name)
    shutil.rmtree(DRAFT_DIR / INVENTORY)
    shutil.copytree(TEMPLATE_DIR / INVENTORY, DRAFT_DIR / INVENTORY)
    add_to_releases_index(series)

    print(f"froze Zephyr {series} into {display_path(output)}")
    print(f"reset {display_path(DRAFT_DIR)}: fragments, highlights, security notice, inventory")
    print(f"set the next release in {display_path(DRAFT_DIR / 'version.rst.inc')}")
    return 0


def main(argv=None, prog=None):
    parser = argparse.ArgumentParser(
        prog=prog, description="Manage the release documentation.", allow_abbrev=False
    )
    commands = parser.add_subparsers(dest="command", required=True)
    fragment = commands.add_parser("fragment", help="create and check release note fragments")
    fragment_commands = fragment.add_subparsers(dest="fragment_command", required=True)
    parsers = {}
    for group, name, func, help_text in (
        (fragment_commands, "new", cmd_new, "create a fragment, asking for the details"),
        (fragment_commands, "check", cmd_check, "validate the fragments"),
        (commands, "render", cmd_render, "print the generated draft documents"),
        (commands, "inventory", cmd_inventory, "regenerate the draft change inventory"),
        (commands, "freeze", cmd_freeze, "write the draft into doc/releases/zephyr-X.Y"),
    ):
        parsers[name] = group.add_parser(name, help=help_text)
        parsers[name].set_defaults(func=func)
    parsers["inventory"].add_argument("start", help="start revision, e.g. the previous release tag")
    parsers["inventory"].add_argument("end", help="end revision, . for the working tree")

    args = parser.parse_args(argv)
    try:
        return args.func(args)
    except (OSError, ValueError, subprocess.CalledProcessError) as err:
        sys.exit(str(err))


if __name__ == "__main__":
    sys.exit(main())
