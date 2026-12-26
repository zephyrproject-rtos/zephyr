#!/usr/bin/env python3
# SPDX-FileCopyrightText: Måns Ansgariusson <mansgariusson@gmail.com>
# SPDX-License-Identifier: Apache-2.0

import argparse
import contextlib
import difflib
import importlib.util
import json
import os
import re
import secrets
import shlex
import shutil
import subprocess
import sys
import tempfile
import urllib.error
import urllib.parse
import urllib.request
from collections import Counter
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
BASE_CANDIDATES = ("upstream/main", "origin/main", "main")
GITHUB_REPO = "zephyrproject-rtos/zephyr"
MAIN_BRANCH = "main"
BREAKING_LABEL = "Breaking API Change"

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


def fragment_error(path, line, message, suggest_areas=False):
    error = ValueError(f"{path}:{line}: {message}")
    error.suggest_areas = suggest_areas
    error.location = (Path(path), line, message)
    return error


def line_of(text, offset):
    return text.count("\n", 0, offset) + 1


def starts_comment(line):
    return line.startswith("..") and "::" not in line and line[3:4] not in ("_", "|", "[")


def strip_leading_comments(text, first_line):
    lines = text.splitlines()
    skipped = 0
    while skipped < len(lines):
        line = lines[skipped]
        continues = skipped > 0 and (not line.strip() or line[:1].isspace())
        if not (starts_comment(line) or continues):
            break
        skipped += 1
    return "\n".join(lines[skipped:]), first_line + skipped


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
        if not text and tag == "area":
            raise fragment_error(path, line, f"missing or empty '::{tag}::'", True)
        if "\n" in text:
            raise fragment_error(path, line, f"'::{tag}::' must be a single line")
        fragment[tag] = text
        fragment[f"{tag}_line"] = line

    try:
        fragment["pr"] = parse_prs(fragment["pr"])
    except ValueError as err:
        raise fragment_error(path, fragment["pr_line"], f"'::pr::': {err}") from None

    stripped = {tag: strip_leading_comments(*block) for tag, block in blocks.items()}
    fragment["content"] = {tag: block for tag, block in stripped.items() if block[0]}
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
        return [parse_section(title, value) for title, value in data["sections"].items()]
    except (AttributeError, KeyError, TypeError, ValueError) as err:
        raise ValueError(f"{path}: malformed sections file ({err})") from err


def load_config():
    sections = load_sections()
    return load_areas() | {title for title, _, _ in sections}, sections


def fragment_files(fragments_dir):
    return sorted(Path(fragments_dir).glob("*.rst"))


def stray_files(fragments_dir):
    fragments_dir = Path(fragments_dir)
    return sorted(
        path
        for path in fragments_dir.rglob("*")
        if path.is_file()
        and not path.name.startswith(".")
        and (path.parent != fragments_dir or path.suffix != ".rst")
    )


def matches_any(area, patterns):
    return any(fnmatchcase(area.casefold(), pattern.casefold()) for pattern in patterns)


def derived_subsection(area, section):
    name = area.split(": ", 1)[-1]
    return name.removeprefix(f"{section} ") if name != section else name


def closest_areas(area, areas):
    return difflib.get_close_matches(area, sorted(areas), n=3)


def unknown_area(area, areas):
    matches = closest_areas(area, areas)
    hint = f" (did you mean {', '.join(map(repr, matches))}?)" if matches else ""
    return f"unknown area {area!r}{hint}"


def subsection_key(subsection):
    return (subsection is not None, (subsection or "").casefold())


def placement_of(fragment, areas, sections):
    area = fragment["area"]
    path = fragment["path"]
    line = fragment["area_line"]

    if area not in areas:
        suggest_areas = not closest_areas(area, areas)
        raise fragment_error(path, line, unknown_area(area, areas), suggest_areas)

    for title, section_areas, subsections in sections:
        for subtitle, subsection_areas in subsections:
            if matches_any(area, subsection_areas):
                return title, subtitle or derived_subsection(area, title)
        if matches_any(area, section_areas):
            return title, None

    if any(area == title for title, _, _ in sections):
        return area, None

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
    links = ", ".join(f":github:`{pr}`" for pr in prs)
    see = f"see {' and '.join(refs)}" if refs else ""
    trailer = "; ".join(filter(None, (links, see)))
    return f"({trailer})" if trailer else ""


def render_entry(fragment, document, prefix):
    path = fragment["path"]
    text, first_line = fragment["content"][document]
    others = [other for other in fragment["content"] if other != document]

    body = []
    if others:
        body += [(f".. _{label_of(fragment, document, prefix)}:", path, first_line), BLANK]
    body += [(line, path, first_line + offset) for offset, line in enumerate(text.splitlines())]

    see_also = {other: label_of(fragment, other, prefix) for other in others}
    trailer = trailer_of(fragment["pr"], see_also)
    if trailer:
        if not ends_with_paragraph(text):
            body.append(BLANK)
        body.append((trailer, path, first_line + text.count("\n")))

    indented = [
        (f"  {line}" if line.strip() else "", source, lineno) for line, source, lineno in body
    ]
    first_text, first_source, first_lineno = indented[0]
    return [(f"* {first_text[2:]}", first_source, first_lineno), *indented[1:], BLANK]


def entry_key(fragment):
    return fragment["area"].casefold(), fragment["path"].name


def render(grouped, document, prefix="draft"):
    lines = []

    for section, subsections in grouped.items():
        section_lines = []
        for subsection, fragments in subsections.items():
            entries = [fragment for fragment in fragments if document in fragment["content"]]
            if not entries:
                continue
            if subsection:
                section_lines += heading(subsection, "=")
            for entry in sorted(entries, key=entry_key):
                section_lines += render_entry(entry, document, prefix)
        if section_lines:
            lines += heading(section, "*") + section_lines

    return lines


def render_text(lines):
    return "".join(f"{text}\n" for text, _, _ in lines)


def read_substitution(name):
    path = DRAFT_DIR / "version.rst.inc"
    text = path.read_text(encoding="utf-8")
    match = re.search(rf"^\.\. \|{name}\| replace:: (\d+\.\d+)\.\d+$", text, re.MULTILINE)
    if match is None:
        raise ValueError(f"{path}: expected a |{name}| substitution such as 4.6.0")
    return match[0].rsplit(" ", 1)[1], match[1]


def write_versions(version, last_release):
    path = DRAFT_DIR / "version.rst.inc"
    text = path.read_text(encoding="utf-8")
    for name, value in (("version", version), ("last_release", last_release)):
        text = re.sub(rf"(?m)^(\.\. \|{name}\| replace:: ).*$", rf"\g<1>{value}", text)
    path.write_text(text, encoding="utf-8")


def read_series():
    return read_substitution("version")[1]


def read_last_release():
    return read_substitution("last_release")[0]


def git(*args):
    result = subprocess.run(
        ["git", *args], cwd=ZEPHYR_BASE, capture_output=True, text=True, check=False
    )
    if result.returncode != 0:
        raise ValueError(f"git {' '.join(args)}: {result.stderr.strip()}")
    return result.stdout


CODE_DIRECTIVES = ("code", "code-block", "sourcecode")
TOLERATED_MESSAGES = ("Duplicate explicit target name",)


def rst_problems(lines):
    from docutils import frontend, nodes, utils
    from docutils.parsers.rst import Directive, Parser, directives, roles

    class AnyOption(dict):
        def __missing__(self, name):
            return directives.unchanged

    class Opaque(Directive):
        optional_arguments = 1
        final_argument_whitespace = True
        has_content = True
        option_spec = AnyOption()

        def run(self):
            return []

    def opaque_role(name, rawtext, text, lineno, inliner, options=None, content=None):
        return [nodes.literal(rawtext, text)], []

    known_directive, known_role = directives.directive, roles.role

    def directive(name, language, document):
        found, messages = known_directive(name, language, document)
        return (Opaque, []) if found is None or name in CODE_DIRECTIVES else (found, messages)

    def role(name, language, lineno, reporter):
        found, messages = known_role(name, language, lineno, reporter)
        return (opaque_role, []) if found is None else (found, messages)

    settings = frontend.get_default_settings(Parser)
    settings.report_level = settings.halt_level = 5
    document = utils.new_document("fragment", settings)
    messages = []
    document.reporter.attach_observer(messages.append)
    directives.directive, roles.role = directive, role
    try:
        Parser().parse("\n".join(text for text, _, _ in lines), document)
    finally:
        directives.directive, roles.role = known_directive, known_role

    found = [(message.get("line", 1), message.children[0].astext()) for message in messages]
    return [
        (line, text)
        for (line, text), message in zip(found, messages, strict=True)
        if message["level"] >= 2 and not text.startswith(TOLERATED_MESSAGES)
    ]


def entry_problems(fragment):
    problems = []
    for document, (_, first_line) in fragment["content"].items():
        lines = render_entry(fragment, document, "draft")
        for line, message in rst_problems(lines):
            _, source, lineno = lines[min(line, len(lines)) - 1]
            problems.append((fragment["path"], lineno if source else first_line, message))
    return problems


def validate_fragments():
    if importlib.util.find_spec("docutils") is None:
        raise ValueError(
            f"docutils is needed to validate the fragments, but {sys.executable} does not have it"
        )
    areas, sections = load_config()
    problems = [
        (path, 1, f"fragments belong in {display_path(FRAGMENTS_DIR)}")
        for directory in sorted(RELEASES_DIR.glob("*/fragments"))
        if directory != FRAGMENTS_DIR
        for path in fragment_files(directory)
    ]
    problems += [
        (path, 1, f"not a fragment: expected a .rst file directly in {display_path(FRAGMENTS_DIR)}")
        for path in stray_files(FRAGMENTS_DIR)
    ]

    for path in fragment_files(FRAGMENTS_DIR):
        try:
            fragment = parse_fragment(path)
            placement_of(fragment, areas, sections)
            problems += entry_problems(fragment)
        except ValueError as err:
            _, line, message = getattr(err, "location", (path, 1, str(err)))
            if getattr(err, "suggest_areas", False) and is_changed(path):
                message += area_hint(suggested_areas(None, areas))
            problems.append((path, line, message))

    return problems


def cmd_validate(args):
    problems = validate_fragments()
    for path, line, message in problems:
        print(f"{display_path(path)}:{line}: {message}", file=sys.stderr)
    if not problems:
        print(f"all {len(fragment_files(FRAGMENTS_DIR))} fragments are valid")
    return 1 if problems else 0


def new_fragment(area, prs, entries):
    blocks = read_blocks(FRAGMENT_TEMPLATE)
    entries = entries or {document: blocks[document][0] for document in DOCUMENTS}
    lines = [f"::area:: {area}"]
    if prs:
        lines.append(f"::pr:: {', '.join(prs)}")
    for document, text in entries.items():
        lines += ["", f"::{document}::", text.strip()]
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


def merge_base(base):
    candidates = [base] if base else BASE_CANDIDATES
    for candidate in candidates:
        try:
            return git("merge-base", candidate, "HEAD").strip()
        except ValueError:
            continue
    if base:
        raise ValueError(f"no merge base between {base!r} and HEAD")
    return None


def branch_files(base):
    commit = merge_base(base)
    if commit is None:
        return []
    changed = git("diff", "--name-only", commit).splitlines()
    changed += git("ls-files", "--others", "--exclude-standard").splitlines()
    return list(dict.fromkeys(changed))


def changed_files(base):
    releases = RELEASES_DIR.relative_to(ZEPHYR_BASE).as_posix() + "/"
    return [path for path in branch_files(base) if not path.startswith(releases)]


def is_changed(path):
    return path.relative_to(ZEPHYR_BASE).as_posix() in branch_files(None)


def suggested_areas(base, areas):
    files = changed_files(base)
    if not files:
        return []
    sys.path.insert(0, str(ZEPHYR_BASE / "scripts"))
    try:
        from get_maintainer import Maintainers, MaintainersError
    except ImportError as err:
        print(f"cannot suggest areas: {err}", file=sys.stderr)
        return []

    try:
        maintainers = Maintainers(MAINTAINERS_FILE)
    except MaintainersError as err:
        print(f"cannot suggest areas: {err}", file=sys.stderr)
        return []

    with contextlib.chdir(ZEPHYR_BASE):
        found = [
            area for path in files for area in maintainers.path2areas(path) if area.name in areas
        ]
    preferred = [area for area in found if not area.meta] or found
    return Counter(area.name for area in preferred).most_common()


def area_hint(suggested):
    names = ", ".join(repr(name) for name, _ in suggested[:5])
    return f": the changed files belong to {names}" if names else ""


def print_choices(choices, total=None):
    for number, choice in enumerate(choices, 1):
        print(f"  {number:2}. {choice}")
    if total is not None and total > len(choices):
        print(f"  ... {total - len(choices)} more, narrow the search")


def ask_area(areas, suggested):
    areas = sorted(areas, key=str.casefold)
    enable_completion(areas)
    shown = [area for area, _ in suggested[:20]]
    if shown:
        print("Areas of the files changed on this branch:")
        print_choices([f"{area} ({count} changed)" for area, count in suggested[:20]])
        query = ask("Area: number, name or search (Tab completes)", "1")
    else:
        query = ask("Area (Tab completes; part of a name lists the matches)")
    while True:
        if query.isdigit() and 1 <= int(query) <= len(shown):
            return shown[int(query) - 1]
        if query in areas:
            return query
        found = matching_areas(query, areas) if query else []
        if len(found) == 1:
            print(f"area: {found[0]}")
            return found[0]
        if not found:
            shown = []
            query = ask("No matching area, search again")
            continue
        shown = found[:20]
        print_choices(shown, len(found))
        query = ask("Number, or search again")


def default_name(area):
    slug = re.sub(r"[^a-z0-9]+", "-", area.casefold()).strip("-")
    return f"{slug}-{secrets.token_hex(3)}"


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


def area_from_args(area, areas, base):
    if area is not None:
        if area not in areas:
            raise ValueError(unknown_area(area, areas))
        return area
    suggested = suggested_areas(base, areas)
    if not sys.stdin.isatty():
        raise ValueError(f"pass --area when not running in a terminal{area_hint(suggested)}")
    return ask_area(areas, suggested)


def open_editor(path):
    editor = git("var", "GIT_EDITOR").strip()
    subprocess.run([*shlex.split(editor), str(path)], check=True)


def cmd_new(args):
    areas, sections = load_config()
    interactive = sys.stdin.isatty()
    entries = {
        document: text
        for document in DOCUMENTS
        if (text := getattr(args, document.replace("-", "_"))) is not None
    }
    if args.name is not None and (problem := name_problem(args.name)):
        raise ValueError(problem)
    prs = parse_prs(args.pr or "")
    try:
        area = area_from_args(args.area, areas, args.base)
        name = args.name or default_name(area)
        if args.name is None and interactive:
            name = ask_name(name)
    except (EOFError, KeyboardInterrupt):
        print()
        return 1

    path = FRAGMENTS_DIR / f"{name}.rst"
    placement = placement_of({"area": area, "path": path, "area_line": 1}, areas, sections)
    try:
        with path.open("x", encoding="utf-8") as fragment:
            fragment.write(new_fragment(area, prs, entries))
    except FileExistsError:
        raise ValueError(f"{display_path(path)} already exists") from None

    print(f"created {display_path(path)}, listed under {' / '.join(filter(None, placement))}")
    if not entries:
        print("fill in the entries and delete the one you do not need")
    if args.edit:
        open_editor(path)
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
    start = args.start or f"v{read_last_release()}"
    output = DRAFT_DIR / INVENTORY
    with tempfile.TemporaryDirectory(dir=DRAFT_DIR, prefix=".inventory-") as staging:
        generated = Path(staging) / INVENTORY
        command = [sys.executable, str(INVENTORY_SCRIPT), "--title", title]
        command += ["--label", "change_inventory_draft", start, args.end, str(generated)]
        subprocess.run(command, check=True, cwd=ZEPHYR_BASE)
        if output.exists():
            shutil.rmtree(output)
        generated.rename(output)
    print(f"regenerated {display_path(output)} from {start} to {args.end}")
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


def is_blank(path):
    content, _ = strip_leading_comments(path.read_text(encoding="utf-8"), 1)
    return not content.strip()


def uncommitted_release_files():
    inventory = (DRAFT_DIR / INVENTORY).relative_to(ZEPHYR_BASE).as_posix()
    releases = RELEASES_DIR.relative_to(ZEPHYR_BASE).as_posix()
    status = git("status", "--porcelain", "--untracked-files=all", "--", releases, f":!{inventory}")
    return [line[3:] for line in status.splitlines()]


def next_series(series, requested):
    major, minor = map(int, series.split("."))
    if requested is None:
        return f"{major}.{minor + 1}"
    if not re.fullmatch(r"\d+\.\d+", requested):
        raise ValueError(f"--next {requested!r}: expected a release such as {major}.{minor + 1}")
    if tuple(map(int, requested.split("."))) <= (major, minor):
        raise ValueError(f"--next {requested} does not follow {series}")
    return requested


def print_freeze_plan(series, following, output, fragments):
    print(f"would freeze Zephyr {series} into {display_path(output)}:")
    for name in (*SKELETON, "version.rst.inc", *CURATED, f"{INVENTORY}/"):
        print(f"  write  {display_path(output / name)}")
    for fragment in fragments:
        prs = ", ".join(f"#{pr}" for pr in fragment["pr"])
        print(f"  delete {display_path(fragment['path'])} ({prs})")
    for name in (*CURATED, f"{INVENTORY}/"):
        print(f"  reset  {display_path(DRAFT_DIR / name)}")
    print(f"  set    {display_path(DRAFT_DIR / 'version.rst.inc')} to {following}.0")
    print(f"  add    zephyr-{series}/index to {display_path(RELEASES_INDEX)}")


def cmd_freeze(args):
    version, series = read_substitution("version")
    following = next_series(series, args.next)
    output = RELEASES_DIR / f"zephyr-{series}"
    if output.exists():
        raise ValueError(f"{display_path(output)} already exists")
    uncommitted = uncommitted_release_files()
    if uncommitted:
        files = "".join(f"\n  {path}" for path in uncommitted)
        message = f"commit or stash the changes to the release documents first:{files}"
        if not args.dry_run:
            raise ValueError(message)
        print(f"freeze would refuse: {message}\n")
    legacy = legacy_documents(series)
    if legacy:
        names = ", ".join(display_path(path).as_posix() for path in legacy)
        raise ValueError(f"Zephyr {series} is already documented in {names}: labels would clash")
    if DRAFT_TOCTREE_ENTRY not in RELEASES_INDEX.read_text(encoding="utf-8"):
        raise ValueError(f"{display_path(RELEASES_INDEX)}: toctree entry 'draft/index' not found")
    if not inventory_generated():
        raise ValueError("the draft has no change inventory: run west release inventory")
    blank = [display_path(DRAFT_DIR / name) for name in CURATED if is_blank(DRAFT_DIR / name)]
    if blank:
        raise ValueError(f"fill in before the freeze: {', '.join(map(str, blank))}")

    grouped = load_fragments(FRAGMENTS_DIR, *load_config())
    groups = [group for subsections in grouped.values() for group in subsections.values()]
    fragments = [fragment for group in groups for fragment in group]
    unresolved = resolve_prs(fragments)
    if unresolved:
        files = "".join(f"\n  {problem}" for problem in unresolved)
        raise ValueError(f"set ::pr:: in the fragments whose pull request was not found:{files}")
    if args.dry_run:
        print_freeze_plan(series, following, output, fragments)
        return 0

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
    write_versions(f"{following}.0", version)
    add_to_releases_index(series)

    print(f"froze Zephyr {series} into {display_path(output)}")
    print(f"reset {display_path(DRAFT_DIR)}: fragments, highlights, security notice, inventory")
    print(f"the draft now targets Zephyr {following}")
    print("review and commit the frozen release:")
    print(f"  git add {display_path(RELEASES_DIR)}")
    print(f'  git commit -s -m "doc: releases: freeze Zephyr {series}"')
    return 0


def load_fragments_lenient():
    areas, sections = load_config()
    valid, invalid = [], []
    for path in fragment_files(FRAGMENTS_DIR):
        try:
            fragment = parse_fragment(path)
            fragment["placement"] = placement_of(fragment, areas, sections)
            valid.append(fragment)
        except ValueError as err:
            invalid.append(getattr(err, "location", (path, 1, str(err))))
    return valid, invalid


def github_get(path, params=None):
    url = f"https://api.github.com/{path}"
    if params:
        url += "?" + urllib.parse.urlencode(params)
    request = urllib.request.Request(url, headers={"Accept": "application/vnd.github+json"})
    token = os.environ.get("GITHUB_TOKEN") or os.environ.get("GH_TOKEN")
    if token:
        request.add_header("Authorization", f"Bearer {token}")
    with urllib.request.urlopen(request, timeout=30) as response:
        return json.load(response)


def merged_prs(commit):
    try:
        pulls = github_get(f"repos/{GITHUB_REPO}/commits/{commit}/pulls")
    except urllib.error.HTTPError as err:
        if err.code not in (404, 422):
            raise
        return []
    return [
        str(pull["number"])
        for pull in pulls
        if pull["merged_at"] and pull["base"]["ref"] == MAIN_BRANCH
    ]


def resolve_prs(fragments):
    missing = [fragment for fragment in fragments if not fragment["pr"]]
    if missing and git("rev-parse", "--is-shallow-repository").strip() == "true":
        raise ValueError("a full clone is needed to find the pull requests: git fetch --unshallow")

    unresolved = []
    found = {}
    for fragment in missing:
        path = fragment["path"]
        commit = git("log", "-1", "--diff-filter=A", "--format=%H", "--", str(path)).strip()
        if not commit:
            unresolved.append(f"{display_path(path)}: not committed")
            continue
        if commit not in found:
            try:
                found[commit] = merged_prs(commit)
            except OSError as err:
                message = f"GitHub API request failed: {err} (is GITHUB_TOKEN set?)"
                raise ValueError(message) from err
        prs = found[commit]
        if len(prs) == 1:
            fragment["pr"] = prs
        else:
            candidates = ", ".join(f"#{pr}" for pr in prs) or "no merged pull request"
            unresolved.append(f"{display_path(path)}: {candidates} for commit {commit[:12]}")
    return unresolved


def github_search_prs(query):
    items = []
    for page in range(1, 11):
        result = github_get("search/issues", {"q": query, "per_page": 100, "page": page})
        items += result["items"]
        if len(items) >= result["total_count"] or not result["items"]:
            return items
    return items


def unmerged_prs(prs):
    unmerged = {}
    for pr in sorted(prs, key=int):
        try:
            pull = github_get(f"repos/{GITHUB_REPO}/pulls/{pr}")
        except urllib.error.HTTPError as err:
            if err.code != 404:
                raise
            unmerged[pr] = "not a pull request"
            continue
        if not pull["merged_at"]:
            unmerged[pr] = f"{pull['state']} and not merged"
    return unmerged


def breaking_without_migration_guide(fragments, since):
    covered = {pr for f in fragments if "migration-guide" in f["content"] for pr in f["pr"]}
    query = f'repo:{GITHUB_REPO} is:pr is:merged label:"{BREAKING_LABEL}" merged:>={since}'
    return [item for item in github_search_prs(query) if str(item["number"]) not in covered]


def print_list(title, items):
    print(f"\n{title}: {len(items)}")
    for item in items:
        print(f"  {item}")


def cmd_status(args):
    series = read_series()
    last_release = f"v{read_last_release()}"
    fragments, invalid = load_fragments_lenient()

    print(f"Zephyr {series} working draft, since {last_release}: {len(fragments)} fragments\n")
    counts = {}
    for fragment in fragments:
        row = counts.setdefault(fragment["placement"][0], Counter())
        row.update(list(fragment["content"]))
    width = max([len(section) for section in counts] + [len("Section")])
    print(f"  {'Section':{width}}  {'release notes':>13}  {'migration guide':>15}")
    for section in sorted(counts, key=str.casefold):
        row = counts[section]
        print(f"  {section:{width}}  {row['release-notes']:13}  {row['migration-guide']:15}")

    print_list(
        "Invalid fragments",
        [f"{display_path(path)}:{line}: {message}" for path, line, message in invalid],
    )

    if not args.github:
        print("\nRun with --github to check the pull requests on GitHub (set GITHUB_TOKEN).")
        return 1 if invalid else 0

    since = git("log", "-1", "--format=%cI", last_release).strip()
    try:
        unmerged = unmerged_prs({pr for f in fragments for pr in f["pr"]})
        unresolved = resolve_prs(fragments)
        breaking = breaking_without_migration_guide(fragments, since)
    except (urllib.error.URLError, OSError) as err:
        raise ValueError(f"GitHub API request failed: {err}") from err
    print_list(
        "Fragments for pull requests that are not merged",
        [
            f"{display_path(f['path'])}: #{pr} is {unmerged[pr]}"
            for f in fragments
            for pr in f["pr"]
            if pr in unmerged
        ],
    )
    print_list("Fragments whose pull request was not found", unresolved)
    print_list(
        f"Merged '{BREAKING_LABEL}' pull requests without a migration guide entry",
        [f"#{item['number']} {item['title']}" for item in breaking],
    )
    return 1 if invalid or unmerged or unresolved or breaking else 0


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
        (fragment_commands, "validate", cmd_validate, "validate the fragments"),
        (commands, "render", cmd_render, "print the generated draft documents"),
        (commands, "status", cmd_status, "summarize the draft for the release team"),
        (commands, "inventory", cmd_inventory, "regenerate the draft change inventory"),
        (commands, "freeze", cmd_freeze, "write the draft into doc/releases/zephyr-X.Y"),
    ):
        parsers[name] = group.add_parser(name, help=help_text)
        parsers[name].set_defaults(func=func)
    new = parsers["new"]
    new.add_argument(
        "--area",
        help="area from MAINTAINERS.yml or section title from sections.yml "
        "(default: ask, required outside a terminal)",
    )
    new.add_argument(
        "--pr",
        help="pull request numbers, separated by commas, when the change was not made in the pull "
        "request that adds the fragment",
    )
    new.add_argument("--name", help="file name without .rst, derived from the area when omitted")
    new.add_argument("--release-notes", metavar="TEXT", help="release notes entry")
    new.add_argument("--migration-guide", metavar="TEXT", help="migration guide entry")
    new.add_argument(
        "--base",
        metavar="REV",
        help=f"branch the changed files are compared to when suggesting areas "
        f"(default: the first of {', '.join(BASE_CANDIDATES)} that exists)",
    )
    new.add_argument(
        "--edit",
        action=argparse.BooleanOptionalAction,
        help="open the fragment in the git editor",
    )
    parsers["status"].add_argument(
        "--github",
        action=argparse.BooleanOptionalAction,
        help="check the pull requests on GitHub",
    )
    parsers["freeze"].add_argument(
        "--dry-run",
        action=argparse.BooleanOptionalAction,
        help="list the changes without making them",
    )
    parsers["freeze"].add_argument(
        "--next",
        metavar="X.Y",
        help="release the draft targets afterwards (default: the next minor release)",
    )
    parsers["inventory"].add_argument(
        "start", nargs="?", help="start revision (default: v|last_release| of the draft)"
    )
    parsers["inventory"].add_argument(
        "end", nargs="?", default="HEAD", help="end revision, . for the tree (default: HEAD)"
    )

    args = parser.parse_args(argv)
    try:
        return args.func(args)
    except (OSError, ValueError, subprocess.CalledProcessError) as err:
        sys.exit(str(err))


if __name__ == "__main__":
    sys.exit(main())
