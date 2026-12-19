#!/usr/bin/env python3

# Copyright (c) 2018,2020 Intel Corporation
# Copyright (c) 2022 Nordic Semiconductor ASA
# SPDX-License-Identifier: Apache-2.0

import argparse
import collections
import html
import json
import logging
import multiprocessing
import os
import platform
import re
import shlex
import shutil
import signal
import subprocess
import sys
import tempfile
import textwrap
import traceback
from collections.abc import Iterable
from dataclasses import dataclass, field
from itertools import takewhile
from pathlib import Path, PurePath

try:
    import magic
except ImportError:
    if sys.platform != 'win32':
        raise
    # python-magic-bin bundles libmagic.dll under <magic_pkg>/libmagic/, but
    # python-magic's loader.py (ahupp/python-magic@0fb1922d) only searches
    # PATH and cwd — that subdirectory was never added. Prepend it to PATH so
    # ctypes.util.find_library() can resolve the DLL.
    # See: https://github.com/zephyrproject-rtos/zephyr/issues/101181
    #      https://github.com/ahupp/python-magic/pull/294 (upstream fix pending)
    from importlib.util import find_spec

    spec = find_spec('magic')
    if spec and spec.origin:
        dll_dir = Path(spec.origin).parent / 'libmagic'
        if dll_dir.is_dir():
            os.environ['PATH'] = str(dll_dir) + os.pathsep + os.environ.get('PATH', '')
    import magic
import unidiff
import yaml
from dotenv import load_dotenv
from junitparser import Error, Failure, JUnitXml, Skipped, TestCase, TestSuite
from reuse.project import Project
from reuse.report import ProjectSubsetReport
from west.manifest import Manifest, ManifestProject
from yamllint import config, linter

try:
    from yaml import CSafeLoader as SafeLoader
except ImportError:
    from yaml import SafeLoader

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import list_boards
import list_hardware
from get_maintainer import Maintainers, MaintainersError
from list_undocumented_licenses import undocumented

sys.path.insert(
    0, str(Path(__file__).resolve().parents[2] / "scripts" / "dts" / "python-devicetree" / "src")
)
from devicetree import edtlib

# Let the user run this script as ./scripts/ci/check_compliance.py without
# making them set ZEPHYR_BASE.
ZEPHYR_BASE = os.environ.get('ZEPHYR_BASE')
if ZEPHYR_BASE:
    ZEPHYR_BASE = Path(ZEPHYR_BASE)
else:
    ZEPHYR_BASE = Path(__file__).resolve().parents[2]
    # Propagate this decision to child processes.
    os.environ['ZEPHYR_BASE'] = str(ZEPHYR_BASE)

# Initialize the property names allowlist
BINDINGS_PROPERTIES_AL = None
with open(Path(__file__).parents[1] / 'bindings_properties_allowlist.yaml') as f:
    allowlist = yaml.safe_load(f.read())
    if allowlist is not None:
        BINDINGS_PROPERTIES_AL = set(allowlist)
    else:
        BINDINGS_PROPERTIES_AL = set()

logger = None

# Git root empty tree sha1 (represents a tree with no files)
EMPTY_TREE = '4b825dc642cb6eb9a060e54bf8d69288fbee4904'


def git(*args, cwd=None, ignore_non_zero=False):
    # Helper for running a Git command. Returns the rstrip()ed stdout output.
    # Called like git("diff"). Exits with SystemError (raised by sys.exit()) on
    # errors if 'ignore_non_zero' is set to False (default: False). 'cwd' is the
    # working directory to use (default: current directory).

    git_cmd = ("git",) + args
    try:
        cp = subprocess.run(git_cmd, capture_output=True, cwd=cwd)
    except OSError as e:
        err(f"failed to run '{cmd2str(git_cmd)}': {e}")

    if not ignore_non_zero and (cp.returncode or cp.stderr):
        err(
            f"'{cmd2str(git_cmd)}' exited with status {cp.returncode} and/or "
            f"wrote to stderr.\n"
            f"==stdout==\n"
            f"{cp.stdout.decode('utf-8')}\n"
            f"==stderr==\n"
            f"{cp.stderr.decode('utf-8')}\n"
        )

    return cp.stdout.decode("utf-8").rstrip()


def get_shas(refspec):
    """
    Returns the list of Git SHAs for 'refspec'.

    :param refspec:
    :return:
    """
    return git('rev-list', f'--max-count={-1 if "." in refspec else 1}', refspec).split()


def get_files(filter=None, paths=None):
    filter_arg = (f'--diff-filter={filter}',) if filter else ()
    paths_arg = ('--', *paths) if paths else ()
    out = git('diff', '--name-only', *filter_arg, COMMIT_RANGE, *paths_arg)
    files = out.splitlines()
    for file in list(files):
        if not (GIT_TOP / file).exists():
            # Drop submodule directories from the list.
            files.remove(file)
    return files


def get_module_setting_root(root, settings_file):
    """
    Parse the Zephyr module generated settings file given by 'settings_file'
    and return all root settings defined by 'root'.
    """
    # Invoke the script directly using the Python executable since this is
    # not a module nor a pip-installed Python utility
    root_paths = []

    if os.path.exists(settings_file):
        with open(settings_file) as fp_setting_file:
            content = fp_setting_file.read()

        lines = content.strip().split('\n')
        for line in lines:
            root = root.upper()
            if line.startswith(f'"{root}_ROOT":'):
                _, root_path = line.split(":", 1)
                root_paths.append(Path(root_path.strip('"')))
    return root_paths


def get_vendor_prefixes(path, errfn=print) -> set[str]:
    vendor_prefixes = set()
    with open(path) as fp:
        for line in fp.readlines():
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            try:
                vendor, _ = line.split("\t", 2)
                vendor_prefixes.add(vendor)
            except ValueError:
                errfn(f"Invalid line in {path}:\"{line}\".")
                errfn("Did you forget the tab character?")
    return vendor_prefixes


def zephyr_doc_detail_builder(doc_subpath: str) -> str:
    return f"See https://docs.zephyrproject.org/latest{doc_subpath} for more details."


def get_set_from_file(path) -> set[str]:
    """
    Load the contents of a file into a set, one element per line,
    lines starting with # ignored, content after # ignored, whitespace stripped
    """
    with open(path) as f:
        output = [line.split('#')[0].strip() for line in f.readlines() if not line.startswith('#')]
    return set(output)


class FmtdFailure(Failure):
    def __init__(
        self, severity, title, file, line=None, col=None, desc="", end_line=None, end_col=None
    ):
        self.severity = severity
        self.title = title
        self.file = file
        self.line = line
        self.col = col
        self.end_line = end_line
        self.end_col = end_col
        self.desc = desc
        description = f':{desc}' if desc else ''
        msg_body = desc or title

        txt = (
            f'\n{title}{description}\nFile:{file}'
            + (f'\nLine:{line}' if line else '')
            + (f'\nColumn:{col}' if col else '')
            + (f'\nEndLine:{end_line}' if end_line else '')
            + (f'\nEndColumn:{end_col}' if end_col else '')
        )
        msg = f'{file}' + (f':{line}' if line else '') + f' {msg_body}'
        typ = severity.lower()

        super().__init__(msg, typ)

        self.text = txt


class ComplianceTest:
    """
    Base class for tests. Inheriting classes should have a run() method and set
    these class variables:

    name:
      Test name

    doc:
      Link to documentation related to what's being tested

    path_hint:
      The path the test runs itself in. By default it uses the magic string
      "<git-top>" which refers to the top-level repository directory.

      This avoids running 'git' to find the top-level directory before main()
      runs (class variable assignments run when the 'class ...' statement
      runs). That avoids swallowing errors, because main() reports them to
      GitHub.

      Subclasses may override the default with a specific path or one of the
      magic strings below:
      - "<zephyr-base>" can be used to refer to the environment variable
        ZEPHYR_BASE or, when missing, the calculated base of the zephyr tree.

    needs_commits:
      True for tests that check commits (messages or per-commit diffs) rather
      than files. They are skipped with --all-files, which has no commits.
    """

    path_hint = "<git-top>"
    needs_commits = False

    def __init__(self):
        self.case = TestCase(type(self).name, "Guidelines")
        # This is necessary because Failure can be subclassed, but since it is
        # always restored form the element tree, the subclass is lost upon
        # restoring
        self.fmtd_failures = []

    def _result(self, res, text):
        res.text = text.rstrip()
        self.case.append(res)

    def error(self, text, msg=None, type_="error"):
        """
        Signals a problem with running the test, with message 'msg'.

        Raises an exception internally, so you do not need to put a 'return'
        after error().
        """
        err = Error(msg or f'{type(self).name} error', type_)
        self._result(err, text)

        raise EndTest

    def skip(self, text, msg=None, type_="skip"):
        """
        Signals that the test should be skipped, with message 'msg'.

        Raises an exception internally, so you do not need to put a 'return'
        after skip().
        """
        skpd = Skipped(msg or f'{type(self).name} skipped', type_)
        self._result(skpd, text)

        raise EndTest

    def failure(self, text, msg=None, type_="failure"):
        """
        Signals that the test failed, with message 'msg'. Can be called many
        times within the same test to report multiple failures.
        """
        fail = Failure(msg or f'{type(self).name} issues', type_)
        self._result(fail, text)

    def fmtd_failure(
        self, severity, title, file, line=None, col=None, desc="", end_line=None, end_col=None
    ):
        """
        Signals that the test failed, and store the information in a formatted
        standardized manner. Can be called many times within the same test to
        report multiple failures.
        """
        fail = FmtdFailure(severity, title, file, line, col, desc, end_line, end_col)
        self._result(fail, fail.text)
        self.fmtd_failures.append(fail)


class EndTest(Exception):
    """
    Raised by ComplianceTest.error()/skip() to end the test.

    Tests can raise EndTest themselves to immediately end the test, e.g. from
    within a nested function call.
    """


class CheckPatch(ComplianceTest):
    """
    Runs checkpatch and reports found issues

    """

    name = "Checkpatch"
    doc = zephyr_doc_detail_builder("/contribute/style/index.html#checkpatch")

    def run(self):
        checkpatch = ZEPHYR_BASE / 'scripts' / 'checkpatch.pl'
        if not checkpatch.exists():
            self.skip(f'{checkpatch} not found')

        # check for Perl installation on Windows
        if os.name == 'nt':
            if not shutil.which('perl'):
                err = "Perl not installed - required for checkpatch.pl. "
                err += "Please install Perl or add to PATH."
                self.failure(err)
                return
            else:
                cmd = ['perl', checkpatch]

        # Linux and MacOS
        else:
            cmd = [checkpatch]

        cmd.extend(['--mailback', '--no-tree', '-'])
        with subprocess.Popen(
            ('git', 'diff', '--no-ext-diff', COMMIT_RANGE, '--', ':!*.diff', ':!*.patch'),
            stdout=subprocess.PIPE,
            cwd=GIT_TOP,
        ) as diff:
            try:
                subprocess.run(
                    cmd,
                    check=True,
                    stdin=diff.stdout,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.STDOUT,
                    shell=False,
                    cwd=GIT_TOP,
                )

            except subprocess.CalledProcessError as ex:
                output = ex.output.decode("utf-8")
                regex = (
                    r'^\s*\S+:(\d+):\s*(ERROR|WARNING):(.+?):(.+)[\r\n]+'
                    r'^\s*#(\d+):\s*FILE:\s*(.+):(\d+):'
                )

                matches = re.findall(regex, output, re.MULTILINE)

                # add a guard here for excessive number of errors, do not try and
                # process each one of them and instead push this as one failure.
                if len(matches) > 500:
                    self.failure(output)
                    return

                for m in matches:
                    self.fmtd_failure(m[1].lower(), m[2], m[5], m[6], col=None, desc=m[3])

                # If the regex has not matched add the whole output as a failure
                if len(matches) == 0:
                    self.failure(output)


class BoardYmlCheck(ComplianceTest):
    """
    Check the board.yml and shield.yml files
    """

    name = "BoardYml"
    doc = "Check the board.yml and shield.yml file format"

    def check_board_file(self, file, vendor_prefixes):
        """Validate a single board file."""
        with open(file) as fp:
            for line_num, line in enumerate(fp.readlines(), start=1):
                if "vendor:" in line:
                    _, vnd = line.strip().split(":", 2)
                    vnd = vnd.strip()
                    if vnd not in vendor_prefixes:
                        desc = f"invalid vendor: {vnd}"
                        self.fmtd_failure("error", "BoardYml", file, line_num, desc=desc)

    def run(self):
        path = resolve_path_hint(self.path_hint)
        module_ymls = [path / "zephyr" / "module.yml", path / "zephyr" / "module.yaml"]

        vendor_prefixes = {"others"}
        # add vendor prefixes from the main zephyr repo
        vendor_prefix_file = ZEPHYR_BASE / "dts" / "bindings" / "vendor-prefixes.txt"
        vendor_prefixes |= get_vendor_prefixes(vendor_prefix_file, self.error)
        # add vendor prefixes from the current repo
        dts_root = None
        for module_yml in module_ymls:
            if module_yml.is_file():
                with module_yml.open('r', encoding='utf-8') as f:
                    meta = yaml.load(f.read(), Loader=SafeLoader)
                    section = meta.get('build', dict())
                    build_settings = section.get('settings', None)
                    if build_settings:
                        dts_root = build_settings.get('dts_root', None)

        if dts_root:
            vendor_prefix_file = Path(dts_root) / "dts" / "bindings" / "vendor-prefixes.txt"
            if vendor_prefix_file.exists():
                vendor_prefixes |= get_vendor_prefixes(vendor_prefix_file, self.error)

        for pattern in ("**/board.yml", "**/shield.yml"):
            for file in path.glob(pattern):
                self.check_board_file(file, vendor_prefixes)


class ClangFormatCheck(ComplianceTest):
    """
    Check if clang-format reports any issues
    """

    name = "ClangFormat"
    doc = zephyr_doc_detail_builder("/contribute/style/index.html#clang-format")

    def _process_patch_error(self, file: str, patch: unidiff.PatchedFile):
        for hunk in patch:
            # Strip the before and after context
            before = next(i for i, v in enumerate(hunk) if str(v).startswith(('-', '+')))
            after = next(i for i, v in enumerate(reversed(hunk)) if str(v).startswith(('-', '+')))
            msg = "".join([str(line) for line in hunk[before : -after or None]])

            # show the hunk at the last line
            self.fmtd_failure(
                "notice",
                "You may want to run clang-format on this change",
                file,
                line=hunk.source_start + hunk.source_length - after,
                desc=f'\r\n{msg}',
            )

    def run(self):
        exe = f"clang-format-diff.{'exe' if platform.system() == 'Windows' else 'py'}"

        for file in get_files():
            if Path(file).suffix not in ['.c', '.h']:
                continue

            diff = subprocess.Popen(
                ('git', 'diff', '-U0', '--no-color', COMMIT_RANGE, '--', file),
                stdout=subprocess.PIPE,
                cwd=GIT_TOP,
            )
            try:
                subprocess.run(
                    (exe, '-p1'),
                    check=True,
                    stdin=diff.stdout,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.STDOUT,
                    cwd=GIT_TOP,
                )

            except subprocess.CalledProcessError as ex:
                patchset = unidiff.PatchSet.from_string(ex.output, encoding="utf-8")
                for patch in patchset:
                    # .clang-format-ignore: clang-format skips the file (exit 0, empty stdout).
                    # clang-format-diff diffs against that empty output, yielding a spurious
                    # full-file removal diff; unidiff reports that as is_removed_file.
                    if patch.is_removed_file:
                        continue
                    self._process_patch_error(file, patch)


class StyleCheckMixin:
    """
    Shared plumbing for compliance checks that delegate to a stand-alone style
    checker script (scripts/.../*_style.py). Such a script prints issues as
    '<file>:<line>:<col>: [<rule>] <message>' and exits 0 (clean) / 1 (issues
    found) / anything else (the checker itself failed).

    This is a mixin, not a ComplianceTest subclass, so it is not picked up by
    inheritors(ComplianceTest) and never runs on its own. Concrete checks inherit
    from both this and ComplianceTest, and call _check_files() from run().
    """

    # '<file>:<line>:<col>: [<rule>] <message>'
    _ISSUE_RE = re.compile(r"^.+:(\d+):(\d+): \[([^\]]+)\] (.*)$")

    def _changed_lines(self, file):
        # Line numbers touched by the change in 'file' within COMMIT_RANGE.
        diff = git("diff", "-U0", "--no-color", COMMIT_RANGE, "--", file)
        changed = set()
        if not diff.strip():
            return changed
        for patch in unidiff.PatchSet.from_string(diff):
            for hunk in patch:
                for line in hunk:
                    if line.is_added and line.target_line_no is not None:
                        changed.add(line.target_line_no)
                # A pure deletion adds no lines but can still introduce a style
                # issue on the lines now surrounding the gap (e.g. removing a
                # blank line between declarations). With -U0 the deletion sits
                # between target_start and target_start + 1, so flag both.
                if hunk.removed:
                    changed.update((hunk.target_start, hunk.target_start + 1))
        return changed

    def _check_files(self, tool, file_filter, extra_args=()):
        # Run 'tool' on each added/modified file matching 'file_filter' and
        # report issues on changed lines only. 'tool' is a Path; file_filter is a
        # predicate on the file path string; 'extra_args' are passed to the tool
        # before the file argument.
        for file in get_files(filter="d"):
            if not file_filter(file):
                continue

            changed = self._changed_lines(file)
            if not changed:
                continue

            result = subprocess.run(
                [sys.executable, str(tool), *extra_args, file],
                cwd=GIT_TOP,
                capture_output=True,
                text=True,
            )

            # The script returns 0 (clean) or 1 (issues found); anything else, or
            # any stderr output, means the checker itself failed (e.g. crashed
            # before it could set its own error exit code).
            if result.returncode not in (0, 1) or result.stderr.strip():
                self.error(
                    f"{tool.name} failed on '{file}' (exit {result.returncode}):\n{result.stderr}"
                )

            for line in result.stdout.splitlines():
                m = self._ISSUE_RE.match(line)
                if not m:
                    continue
                lineno, col, rule, message = int(m[1]), int(m[2]), m[3], m[4]
                if lineno not in changed:
                    continue
                self.fmtd_failure(
                    "error",
                    f"{self.name} ({rule})",
                    file,
                    lineno,
                    col=col,
                    desc=message,
                )


class KconfigFormatCheck(StyleCheckMixin, ComplianceTest):
    """
    Checks Kconfig files against the formatting style guidelines using
    scripts/kconfig/kconfig_style.py. Only issues on lines touched by the change
    are reported, so pre-existing formatting is not flagged.
    """

    name = "KconfigFormat"
    doc = zephyr_doc_detail_builder("/contribute/style/kconfig.html")

    def run(self):
        self._check_files(
            ZEPHYR_BASE / "scripts" / "kconfig" / "kconfig_style.py",
            lambda file: "Kconfig" in Path(file).name,
        )


class DevicetreeBindingsCheck(ComplianceTest):
    """
    Checks for devicetree bindings.
    """

    name = "DevicetreeBindings"
    doc = zephyr_doc_detail_builder("/build/dts/bindings.html")

    def run(self, full=True):
        bindings_diff, bindings = self.get_yaml_bindings()

        # If no bindings are changed, skip this check.
        try:
            subprocess.check_call(['git', 'diff', '--quiet', COMMIT_RANGE] + bindings_diff)
            nodiff = True
        except subprocess.CalledProcessError:
            nodiff = False
        if nodiff:
            self.skip('no changes to bindings were made')

        def check(binding, callback, children=True):
            if children:
                while binding is not None:
                    callback(binding)
                    binding = binding.child_binding
            else:
                callback(binding)

        for binding in bindings:
            check(binding, self.check_yaml_property_name)
            check(binding, self.required_false_check)
            check(binding, self.compatible_and_file_name_match_check, children=False)

    def get_yaml_bindings(self):
        """
        Returns a list of 'dts/bindings/**/*.yaml'
        """
        from glob import glob

        BINDINGS_PATH = 'dts/bindings/'
        bindings_diff_dir, bindings = set(), []

        for file_name in get_files(filter='d'):
            if BINDINGS_PATH in file_name:
                p = file_name.partition(BINDINGS_PATH)
                bindings_diff_dir.add(os.path.join(p[0], p[1]))

        for path in bindings_diff_dir:
            yamls = glob(f'{os.fspath(path)}/**/*.yaml', recursive=True)
            bindings.extend(yamls)

        bindings = edtlib.bindings_from_paths(bindings, ignore_errors=True)
        return list(bindings_diff_dir), bindings

    def check_yaml_property_name(self, binding):
        """
        Checks if the property names in the binding file contain underscores.
        """
        for prop_name in binding.prop2specs:
            if '_' in prop_name and prop_name not in BINDINGS_PROPERTIES_AL:
                better_prop = prop_name.replace('_', '-')
                print(
                    f"Required: In '{binding.path}', "
                    f"the property '{prop_name}' "
                    f"should be renamed to '{better_prop}'."
                )
                self.failure(
                    f"{binding.path}: property '{prop_name}' contains underscores.\n"
                    f"\tUse '{better_prop}' instead unless this property name is from Linux.\n"
                    "Or another authoritative upstream source of bindings for "
                    f"compatible '{binding.compatible}'.\n"
                    "\tHint: update 'bindings_properties_allowlist.yaml' if you need to "
                    "override this check for this property."
                )

    def required_false_check(self, binding):
        raw_props = binding.raw.get('properties', {})
        for prop_name, raw_prop in raw_props.items():
            if raw_prop.get('required') is False:
                self.failure(
                    f'{binding.path}: property "{prop_name}": '
                    "'required: false' is redundant, please remove"
                )

    def compatible_and_file_name_match_check(self, binding):
        allowed = [f"{binding.compatible}.yaml"]
        if binding.on_bus is not None:
            allowed.append(f"{binding.compatible}-{binding.on_bus}.yaml")

        actual_filename = Path(binding.path).name

        if actual_filename not in allowed:
            if len(allowed) > 1:
                allowed_names = ", ".join(f"'{filename}'" for filename in allowed)
                self.failure(
                    f"{binding.path}: bad file name for compatible '{binding.compatible}'.\n"
                    f"\tThe allowed file names for this binding are: {allowed_names}"
                )
            else:
                self.failure(
                    f"{binding.path}: bad file name for compatible '{binding.compatible}'; "
                    f"this should be named '{allowed[0]}' instead"
                )


class DevicetreeLintingCheck(ComplianceTest):
    """
    Checks if we are introducing syntax or formatting issues to devicetree files.
    """

    name = "DevicetreeLinting"
    doc = zephyr_doc_detail_builder("/contribute/style/devicetree.html")
    NPX_EXECUTABLE = "npx"
    prefix = ZEPHYR_BASE / "scripts" / "ci"

    def ensure_npx(self) -> bool:
        if not (npx_executable := shutil.which(self.NPX_EXECUTABLE)):
            return False
        try:
            self.npx_exe = npx_executable
            # --no prevents npx from fetching from registry
            subprocess.run(
                [self.npx_exe, "--prefix", self.prefix, "--no", 'dts-linter', "--", "--version"],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                check=True,
                text=True,
            )
            return True
        except subprocess.CalledProcessError:
            return False

    def _parse_json_output(self, cmd, cwd=None):
        """Run command and parse single JSON output with issues array"""
        # The JSON is written to stdout only. Keep stderr separate, as Node.js
        # and npm print warnings and notices there.
        result = subprocess.run(
            cmd,
            capture_output=True,
            check=False,
            text=True,
            cwd=cwd or GIT_TOP,
        )

        # dts-linter exits with status 1 when it reports issues, so the exit
        # status does not tell whether it ran; the JSON output does.
        try:
            json_data = json.loads(result.stdout)
        except json.JSONDecodeError as e:
            raise RuntimeError(
                f"Failed to parse dts-linter JSON output (exit status {result.returncode}): {e}\n"
                f"stdout:\n{result.stdout}\nstderr:\n{result.stderr}"
            ) from e

        if result.stderr.strip():
            logging.warning(f"dts-linter stderr:\n{result.stderr.rstrip()}")

        return json_data

    def _process_json_output(self, json_output: dict):
        if "issues" not in json_output:
            return

        cwd = json_output.get("cwd", "")
        logging.info(f"Processing issues from: {cwd}")

        for issue in json_output["issues"]:
            level = issue.get("level", "unknown")
            message = issue.get("message", "")

            if level == "info":
                logging.info(message)
            else:
                title = issue.get("title", "")
                file = issue.get("file", "")
                line = issue.get("startLine", None)
                col = issue.get("startCol", None)
                end_line = issue.get("endLine", None)
                end_col = issue.get("endCol", None)
                self.fmtd_failure(level, title, file, line, col, message, end_line, end_col)

    def run(self):
        self.npx_exe = self.NPX_EXECUTABLE
        # Get changed DTS files
        dts_files = [
            file for file in get_files(filter="d") if file.endswith((".dts", ".dtsi", ".overlay"))
        ]

        if not self.ensure_npx():
            self.skip(
                'dts-linter not installed. To run this check, '
                'install Node.js and then run [npm --prefix ./scripts/ci ci] command inside '
                'ZEPHYR_BASE'
            )
        if not dts_files:
            self.skip('No DTS')

        temp_patch_files = []
        batch_size = 500

        for i in range(0, len(dts_files), batch_size):
            batch = dts_files[i : i + batch_size]

            # use a temporary file for each batch
            temp_patch = f"dts_linter_{i}.patch"
            temp_patch_files.append(temp_patch)

            cmd = [
                self.npx_exe,
                "--prefix",
                self.prefix,
                "--no",
                "dts-linter",
                "--",
                "--outputFormat",
                "json",
                "--format",
                "--enableSortNodesAndProperties",
                "--sortNodesNodesBy",
                "address",
                "--patchFile",
                temp_patch,
            ]
            for file in batch:
                cmd.extend(["--file", file])

            try:
                json_output = self._parse_json_output(cmd)
                if json_output:
                    self._process_json_output(json_output)

            except RuntimeError as ex:
                self.failure(f"{ex}")

        # dts-linter does not write the patch file when it fails
        temp_patch_files = [patch for patch in temp_patch_files if os.path.exists(patch)]

        # merge all temp patch files into one
        with open("dts_linter.patch", "wb") as final_patch:
            for patch in temp_patch_files:
                with open(patch, "rb") as f:
                    shutil.copyfileobj(f, final_patch)

        # cleanup
        for patch in temp_patch_files:
            os.remove(patch)


class KconfigCheck(ComplianceTest):
    """
    Checks is we are introducing any new warnings/errors with Kconfig,
    for example using undefined Kconfig variables.
    """

    name = "Kconfig"
    doc = zephyr_doc_detail_builder("/build/kconfig/tips.html")

    # Top-level Kconfig file. The path can be relative to srctree (ZEPHYR_BASE).
    FILENAME = "Kconfig"

    # Kconfig symbol prefix/namespace.
    CONFIG_ = "CONFIG_"

    # Additional guidance appended to the "Undefined Kconfig symbols" failure
    # message. Subclasses can override this to describe probable causes
    # specific to the Kconfig tree being checked.
    UNDEF_SYMBOL_HINT = ""

    def run(self):
        kconf = self.parse_kconfig()

        self.check_top_menu_not_too_long(kconf)
        self.check_no_pointless_menuconfigs(kconf)
        self.check_no_undef_within_kconfig(kconf)
        self.check_no_redefined_in_defconfig(kconf)
        self.check_no_enable_in_boolean_prompt(kconf)
        self.check_soc_name_sync(kconf)
        self.check_no_undef_outside_kconfig(kconf)
        self.check_disallowed_defconfigs(kconf)
        self.check_no_parser_warnings(kconf)
        self.check_hardening_data(kconf)

    def check_no_parser_warnings(self, kconf):
        """
        Checks that the Kconfig parser emitted no warnings, for example a
        symbol left without a type because the definition carrying it lives
        in a module.
        """
        if not kconf.warnings:
            return

        self.failure(
            "Kconfig parser warnings:\n\n"
            + "\n".join(warning.strip() for warning in kconf.warnings)
        )

    def get_modules(self, _module_dirs_file, modules_file, sysbuild_modules_file, settings_file):
        """
        Get a list of modules and put them in a file that is parsed by
        Kconfig

        This is needed to complete Kconfig sanity tests.

        """
        # Invoke the script directly using the Python executable since this is
        # not a module nor a pip-installed Python utility
        zephyr_module_path = ZEPHYR_BASE / "scripts" / "zephyr_module.py"
        cmd = [
            sys.executable,
            zephyr_module_path,
            '--kconfig-out',
            modules_file,
            '--sysbuild-kconfig-out',
            sysbuild_modules_file,
            '--settings-out',
            settings_file,
        ]
        try:
            subprocess.run(cmd, check=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        except subprocess.CalledProcessError as ex:
            self.error(ex.output.decode("utf-8"))

        modules_dir = ZEPHYR_BASE / 'modules'
        modules = [name for name in os.listdir(modules_dir) if modules_dir / name / 'Kconfig']

        with open(modules_file) as fp_module_file:
            content = fp_module_file.read()

        with open(modules_file, 'w') as fp_module_file:
            for module in modules:
                fp_module_file.write(
                    "ZEPHYR_{}_KCONFIG = {}\n".format(
                        re.sub('[^a-zA-Z0-9]', '_', module).upper(),
                        modules_dir / module / 'Kconfig',
                    )
                )
            fp_module_file.write(content)

    def get_kconfig_dts(self, kconfig_dts_file, settings_file):
        """
        Generate the Kconfig.dts using dts/bindings as the source.

        This is needed to complete Kconfig compliance tests.

        """
        # Invoke the script directly using the Python executable since this is
        # not a module nor a pip-installed Python utility
        zephyr_drv_kconfig_path = ZEPHYR_BASE / "scripts" / "dts" / "gen_driver_kconfig_dts.py"
        binding_paths = []
        binding_paths.append(ZEPHYR_BASE / "dts" / "bindings")

        dts_root_paths = get_module_setting_root('dts', settings_file)
        for p in dts_root_paths:
            binding_paths.append(p / "dts" / "bindings")

        cmd = [
            sys.executable,
            zephyr_drv_kconfig_path,
            '--kconfig-out',
            kconfig_dts_file,
            '--bindings-dirs',
        ]
        for binding_path in binding_paths:
            cmd.append(binding_path)
        try:
            subprocess.run(cmd, check=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        except subprocess.CalledProcessError as ex:
            self.error(ex.output.decode("utf-8"))

    def get_v2_model(self, kconfig_dir, settings_file):
        """
        Get lists of v2 boards and SoCs and put them in a file that is parsed by
        Kconfig

        This is needed to complete Kconfig sanity tests.
        """
        os.environ['HWM_SCHEME'] = 'v2'
        os.environ["KCONFIG_BOARD_DIR"] = os.path.join(kconfig_dir, 'boards')

        os.makedirs(os.path.join(kconfig_dir, 'boards'), exist_ok=True)
        os.makedirs(os.path.join(kconfig_dir, 'soc'), exist_ok=True)
        os.makedirs(os.path.join(kconfig_dir, 'arch'), exist_ok=True)

        kconfig_file = os.path.join(kconfig_dir, 'boards', 'Kconfig')
        kconfig_boards_file = os.path.join(kconfig_dir, 'boards', 'Kconfig.boards')
        kconfig_sysbuild_file = os.path.join(kconfig_dir, 'boards', 'Kconfig.sysbuild')
        kconfig_defconfig_file = os.path.join(kconfig_dir, 'boards', 'Kconfig.defconfig')

        board_roots = get_module_setting_root('board', settings_file)
        board_roots.insert(0, ZEPHYR_BASE)
        soc_roots = get_module_setting_root('soc', settings_file)
        soc_roots.insert(0, ZEPHYR_BASE)
        root_args = argparse.Namespace(
            **{'board_roots': board_roots, 'soc_roots': soc_roots, 'board': None, 'board_dir': []}
        )
        v2_boards = list_boards.find_v2_boards(root_args).values()

        with open(kconfig_defconfig_file, 'w') as fp:
            for board in v2_boards:
                for board_dir in board.directories:
                    fp.write('osource "' + (board_dir / 'Kconfig.defconfig').as_posix() + '"\n')

        with open(kconfig_sysbuild_file, 'w') as fp:
            for board in v2_boards:
                for board_dir in board.directories:
                    fp.write('osource "' + (board_dir / 'Kconfig.sysbuild').as_posix() + '"\n')

        with open(kconfig_boards_file, 'w') as fp:
            for board in v2_boards:
                board_str = 'BOARD_' + re.sub(r"[^a-zA-Z0-9_]", "_", board.name).upper()
                fp.write('config  ' + board_str + '\n')
                fp.write('\t bool\n')
                for qualifier in list_boards.board_v2_qualifiers(board):
                    board_str = (
                        'BOARD_' + re.sub(r"[^a-zA-Z0-9_]", "_", board.name + '/' + qualifier)
                    ).upper()
                    fp.write('config  ' + board_str + '\n')
                    fp.write('\t bool\n')
                fp.write(
                    'source "'
                    + (board.directories[0] / ('Kconfig.' + board.name)).as_posix()
                    + '"\n'
                )
                if len(board.directories) > 1:
                    for board_dir in board.directories[1:]:
                        fp.write(
                            'osource "' + (board_dir / ('Kconfig.' + board.name)).as_posix() + '"\n'
                        )

        with open(kconfig_file, 'w') as fp:
            for board in v2_boards:
                for board_dir in board.directories:
                    fp.write('osource "' + (board_dir / 'Kconfig').as_posix() + '"\n')

        kconfig_defconfig_file = os.path.join(kconfig_dir, 'soc', 'Kconfig.defconfig')
        kconfig_sysbuild_file = os.path.join(kconfig_dir, 'soc', 'Kconfig.sysbuild')
        kconfig_soc_file = os.path.join(kconfig_dir, 'soc', 'Kconfig.soc')
        kconfig_file = os.path.join(kconfig_dir, 'soc', 'Kconfig')

        root_args = argparse.Namespace(**{'soc_roots': soc_roots})
        v2_systems = list_hardware.find_v2_systems(root_args)

        soc_folders = {folder for soc in v2_systems.get_socs() for folder in soc.folder}
        with open(kconfig_defconfig_file, 'w') as fp:
            for folder in soc_folders:
                fp.write('osource "' + (Path(folder) / 'Kconfig.defconfig').as_posix() + '"\n')

        with open(kconfig_sysbuild_file, 'w') as fp:
            for folder in soc_folders:
                fp.write('osource "' + (Path(folder) / 'Kconfig.sysbuild').as_posix() + '"\n')

        with open(kconfig_soc_file, 'w') as fp:
            for folder in soc_folders:
                fp.write('source "' + (Path(folder) / 'Kconfig.soc').as_posix() + '"\n')

        with open(kconfig_file, 'w') as fp:
            for folder in soc_folders:
                fp.write('source "' + (Path(folder) / 'Kconfig').as_posix() + '"\n')

        kconfig_file = os.path.join(kconfig_dir, 'arch', 'Kconfig')

        root_args = argparse.Namespace(**{'arch_roots': [ZEPHYR_BASE], 'arch': None})
        v2_archs = list_hardware.find_v2_archs(root_args)

        with open(kconfig_file, 'w') as fp:
            for arch in v2_archs['archs']:
                fp.write('source "' + (Path(arch['path']) / 'Kconfig').as_posix() + '"\n')

    def parse_kconfig(self):
        """
        Returns a kconfiglib.Kconfig object for the Kconfig files. We reuse
        this object for all tests to avoid having to reparse for each test.
        """
        # Put the Kconfiglib path first to make sure no local Kconfiglib version is
        # used
        kconfig_path = ZEPHYR_BASE / "scripts" / "kconfig"
        if not kconfig_path.exists():
            self.error(kconfig_path + " not found")

        kconfiglib_dir = tempfile.mkdtemp(prefix="kconfiglib_")

        sys.path.insert(0, str(kconfig_path))
        # Import globally so that e.g. kconfiglib.Symbol can be referenced in
        # tests
        global kconfiglib
        import kconfiglib

        # Look up Kconfig files relative to ZEPHYR_BASE
        os.environ["srctree"] = str(ZEPHYR_BASE)  # noqa: SIM112

        # Parse the entire Kconfig tree, to make sure we see all symbols
        os.environ["SOC_DIR"] = "soc/"
        os.environ["ARCH_DIR"] = "arch/"
        os.environ["BOARD"] = "boards"
        os.environ["ARCH"] = "*"
        os.environ["KCONFIG_BINARY_DIR"] = kconfiglib_dir
        os.environ['DEVICETREE_CONF'] = "dummy"
        os.environ['TOOLCHAIN_HAS_NEWLIB'] = "y"
        kconfig_env_file = os.path.join(kconfiglib_dir, "kconfig_module_dirs.env")

        # Older name for DEVICETREE_CONF, for compatibility with older Zephyr
        # versions that don't have the renaming
        os.environ["GENERATED_DTS_BOARD_CONF"] = "dummy"

        # For multi repo support
        self.get_modules(
            kconfig_env_file,
            os.path.join(kconfiglib_dir, "Kconfig.modules"),
            os.path.join(kconfiglib_dir, "Kconfig.sysbuild.modules"),
            os.path.join(kconfiglib_dir, "settings_file.txt"),
        )
        # For Kconfig.dts support
        self.get_kconfig_dts(
            os.path.join(kconfiglib_dir, "Kconfig.dts"),
            os.path.join(kconfiglib_dir, "settings_file.txt"),
        )
        # For hardware model support (board, soc, arch)
        self.get_v2_model(kconfiglib_dir, os.path.join(kconfiglib_dir, "settings_file.txt"))

        # Tells Kconfiglib to generate warnings for all references to undefined
        # symbols within Kconfig files
        os.environ["KCONFIG_WARN_UNDEF"] = "y"

        load_dotenv(kconfig_env_file)

        try:
            # Note this will both print warnings to stderr _and_ return
            # them: so some warnings might get printed
            # twice. "warn_to_stderr=False" could unfortunately cause
            # some (other) warnings to never be printed.
            return kconfiglib.Kconfig(filename=self.FILENAME)
        except kconfiglib.KconfigError as e:
            self.failure(str(e))
            raise EndTest from e
        finally:
            # Clean up the temporary directory
            shutil.rmtree(kconfiglib_dir)

    def module_kconfigs(self, regex):
        manifest = Manifest.from_file()
        kconfigs = ""

        # Use hard coded paths for Zephyr for tests, samples and ext. module root
        tmp_output = git(
            "grep",
            "-I",
            "-h",
            "--perl-regexp",
            regex,
            "--",
            ":tests",
            ":samples",
            ":modules",
            cwd=ZEPHYR_BASE,
            ignore_non_zero=True,
        )

        if len(tmp_output) > 0:
            kconfigs += tmp_output + "\n"

        for project in manifest.get_projects([]):
            if not manifest.is_active(project):
                continue

            if not project.is_cloned():
                continue

            module_path = PurePath(project.abspath)
            module_yml = module_path.joinpath('zephyr/module.yml')

            if not Path(module_yml).is_file():
                module_yml = module_path.joinpath('zephyr/module.yaml')

            if Path(module_yml).is_file():
                dirs = []

                with Path(module_yml).open('r', encoding='utf-8') as f:
                    meta = yaml.load(f.read(), Loader=SafeLoader)

                for folder_type in ['samples', 'tests']:
                    if folder_type in meta:
                        for path_ext in meta[folder_type]:
                            path_full = module_path.joinpath(path_ext)

                            if Path(path_full).is_dir():
                                dirs.append(":" + path_ext)

                # Add ext. module root, if one is defined
                if (
                    'build' in meta
                    and 'settings' in meta['build']
                    and 'module_ext_root' in meta['build']['settings']
                ):
                    path_full = module_path.joinpath(meta['build']['settings']['module_ext_root'])

                    if Path(path_full).is_dir():
                        dirs.append(":" + meta['build']['settings']['module_ext_root'])

                if len(dirs) > 0:
                    tmp_output = git(
                        "grep",
                        "-I",
                        "-h",
                        "--perl-regexp",
                        regex,
                        "--",
                        *dirs,
                        cwd=module_path,
                        ignore_non_zero=True,
                    )

                    if len(tmp_output) > 0:
                        kconfigs += tmp_output + "\n"

        return kconfigs

    def get_logging_syms(self, kconf):
        # Returns a set() with the names of the Kconfig symbols generated with
        # logging template in samples/tests folders. The Kconfig symbols doesn't
        # include `CONFIG_` and for each module declared there is one symbol
        # per suffix created.

        suffixes = [
            "_LOG_LEVEL",
            "_LOG_LEVEL_DBG",
            "_LOG_LEVEL_ERR",
            "_LOG_LEVEL_INF",
            "_LOG_LEVEL_WRN",
            "_LOG_LEVEL_OFF",
            "_LOG_LEVEL_INHERIT",
            "_LOG_LEVEL_DEFAULT",
        ]

        # Warning: Needs to work with both --perl-regexp and the 're' module.
        regex = r"^\s*(?:module\s*=\s*)([A-Z0-9_]+)\s*(?:#|$)"

        # Grep samples/ and tests/ for symbol definitions in all modules
        grep_stdout = self.module_kconfigs(regex)

        names = re.findall(regex, grep_stdout, re.MULTILINE)

        kconf_syms = []
        for name in names:
            for suffix in suffixes:
                kconf_syms.append(f"{name}{suffix}")

        return set(kconf_syms)

    def module_disallowed_check(self, module_path, type, folder, meta, regex):
        # Returns a list with lines from git grep which includes Kconfigs from defconfig files
        entry = type + '_root'
        git_folder = ":" + folder

        if entry in meta['build']['settings']:
            tmp_path = module_path.joinpath(meta['build']['settings'][entry])

            if Path(tmp_path.joinpath(folder)).is_dir():
                tmp_output = git(
                    "grep",
                    "--line-number",
                    "-I",
                    "--null",
                    "--perl-regexp",
                    regex,
                    "--",
                    git_folder,
                    cwd=tmp_path,
                    ignore_non_zero=True,
                )

                if len(tmp_output) > 0:
                    return tmp_output.splitlines()
        return []

    def check_disallowed_defconfigs(self, kconf):
        """
        Checks that there are no disallowed Kconfigs used in board/SoC defconfig files
        """
        # Grep for symbol references.
        #
        # Example output line for a reference to CONFIG_FOO at line 17 of
        # foo/bar.c:
        #
        #   foo/bar.c<null>17<null>#ifdef CONFIG_FOO
        #
        # 'git grep --only-matching' would get rid of the surrounding context
        # ('#ifdef '), but it was added fairly recently (second half of 2018),
        # so we extract the references from each line ourselves instead.
        #
        # The regex uses word boundaries (\b) to isolate the reference, and
        # negative lookahead to automatically allowlist the following:
        #
        #  - ##, for token pasting (CONFIG_FOO_##X)
        #
        #  - $, e.g. for CMake variable expansion (CONFIG_FOO_${VAR})
        #
        #  - @, e.g. for CMakes's configure_file() (CONFIG_FOO_@VAR@)
        #
        #  - {, e.g. for Python scripts ("CONFIG_FOO_{}_BAR".format(...)")
        #
        #  - *, meant for comments like '#endif /* CONFIG_FOO_* */

        disallowed_symbols = {
            "PINCTRL": "Drivers requiring PINCTRL must SELECT it instead.",
            "BOARD_EARLY_INIT_HOOK": "Boards requiring hooks must SELECT them instead.",
            "BOARD_LATE_INIT_HOOK": "Boards requiring hooks must SELECT them instead.",
        }

        disallowed_regex = "(" + "|".join(disallowed_symbols.keys()) + ")$"

        # Warning: Needs to work with both --perl-regexp and the 're' module
        # Windows
        if os.name == 'nt':
            # Remove word boundaries on Windows implementation
            regex_boards = r"CONFIG_[A-Z0-9_]+(?!\s*##|[$@{(.*])"
            regex_socs = r"config[ \t]+[A-Z0-9_]+"
        else:
            regex_boards = r"\bCONFIG_[A-Z0-9_]+\b(?!\s*##|[$@{(.*])"
            regex_socs = r"\bconfig\s+[A-Z0-9_]+$"

        grep_stdout_boards = git(
            "grep",
            "--line-number",
            "-I",
            "--null",
            "--perl-regexp",
            regex_boards,
            "--",
            ":boards",
            cwd=ZEPHYR_BASE,
        ).splitlines()
        grep_stdout_socs = git(
            "grep",
            "--line-number",
            "-I",
            "--null",
            "--perl-regexp",
            regex_socs,
            "--",
            ":soc",
            cwd=ZEPHYR_BASE,
        ).splitlines()

        manifest = Manifest.from_file()
        for project in manifest.get_projects([]):
            if not manifest.is_active(project):
                continue

            if not project.is_cloned():
                continue

            module_path = PurePath(project.abspath)
            module_yml = module_path.joinpath('zephyr/module.yml')

            if not Path(module_yml).is_file():
                module_yml = module_path.joinpath('zephyr/module.yaml')

            if Path(module_yml).is_file():
                with Path(module_yml).open('r', encoding='utf-8') as f:
                    meta = yaml.load(f.read(), Loader=SafeLoader)

                    if 'build' in meta and 'settings' in meta['build']:
                        grep_stdout_boards.extend(
                            self.module_disallowed_check(
                                module_path, 'board', 'boards', meta, regex_boards
                            )
                        )
                        grep_stdout_socs.extend(
                            self.module_disallowed_check(
                                module_path, 'soc', 'soc', meta, regex_socs
                            )
                        )

        # Board processing
        # splitlines() supports various line terminators
        for grep_line in grep_stdout_boards:
            path, lineno, line = grep_line.split("\0")

            # Extract symbol references (might be more than one) within the line
            for sym_name in re.findall(regex_boards, line):
                sym_name = sym_name[len("CONFIG_") :]
                # Only check in Kconfig fragment files, references might exist in documentation
                if re.match(disallowed_regex, sym_name) and (
                    path[-len("conf") :] == "conf" or path[-len("defconfig") :] == "defconfig"
                ):
                    reason = disallowed_symbols.get(sym_name)
                    self.fmtd_failure(
                        "error",
                        "BoardDisallowedKconfigs",
                        path,
                        lineno,
                        desc=f"""
Found disallowed Kconfig symbol in board Kconfig files: CONFIG_{sym_name:35}
{reason}
""",
                    )

        # SoCs processing
        # splitlines() supports various line terminators
        for grep_line in grep_stdout_socs:
            path, lineno, line = grep_line.split("\0")

            # Extract symbol references (might be more than one) within the line
            for sym_name in re.findall(regex_socs, line):
                sym_name = sym_name[len("config") :].strip()
                # Only check in Kconfig defconfig files
                if re.match(disallowed_regex, sym_name) and "defconfig" in path:
                    reason = disallowed_symbols.get(sym_name, "Unknown reason")
                    self.fmtd_failure(
                        "error",
                        "SoCDisallowedKconfigs",
                        path,
                        lineno,
                        desc=f"""
Found disallowed Kconfig symbol in SoC Kconfig files: {sym_name:35}
{reason}
""",
                    )

    # This check is not ran globally in all Kconfig checks and must be explicity ran by tests
    def check_redefined_board_kconfigs(self):
        """
        Checks for boards that re-define board Kconfigs which the build system automatically
        defines
        """
        kconfiglib_dir = tempfile.mkdtemp(prefix="kconfiglib_")

        # Put the Kconfiglib path first to make sure no local Kconfiglib version is
        # used
        kconfig_path = ZEPHYR_BASE / "scripts" / "kconfig"
        if not kconfig_path.exists():
            self.error(kconfig_path + " not found")

        sys.path.insert(0, str(kconfig_path))
        # Import globally so that e.g. kconfiglib.Symbol can be referenced in
        # tests
        global kconfiglib
        import kconfiglib

        # Look up Kconfig files relative to ZEPHYR_BASE
        os.environ["srctree"] = str(ZEPHYR_BASE)  # noqa: SIM112

        # Parse the entire Kconfig tree, to make sure we see all symbols
        os.environ["SOC_DIR"] = "soc/"
        os.environ["ARCH_DIR"] = "arch/"
        os.environ["BOARD"] = "boards"
        os.environ["ARCH"] = "*"
        os.environ["KCONFIG_BINARY_DIR"] = kconfiglib_dir
        os.environ['DEVICETREE_CONF'] = "dummy"
        kconfig_env_file = os.path.join(kconfiglib_dir, "kconfig_module_dirs.env")
        settings_file = os.path.join(kconfiglib_dir, "settings_file.txt")

        try:
            # For multi repo support
            self.get_modules(
                kconfig_env_file,
                os.path.join(kconfiglib_dir, "Kconfig.modules"),
                os.path.join(kconfiglib_dir, "Kconfig.sysbuild.modules"),
                settings_file,
            )

            os.environ['HWM_SCHEME'] = 'v2'
            os.environ["KCONFIG_BOARD_DIR"] = os.path.join(kconfiglib_dir, 'boards')
            os.environ["KCONFIG_WARN_UNDEF"] = "n"

            os.makedirs(os.path.join(kconfiglib_dir, 'boards'), exist_ok=True)

            kconfig_file = os.path.join(kconfiglib_dir, 'boards', 'Kconfig')
            kconfig_boards_file = os.path.join(kconfiglib_dir, 'boards', 'Kconfig.boards')

            board_roots = get_module_setting_root('board', settings_file)
            board_roots.insert(0, ZEPHYR_BASE)
            soc_roots = get_module_setting_root('soc', settings_file)
            soc_roots.insert(0, ZEPHYR_BASE)
            root_args = argparse.Namespace(
                **{
                    'board_roots': board_roots,
                    'soc_roots': soc_roots,
                    'board': None,
                    'board_dir': [],
                }
            )
            v2_boards = list_boards.find_v2_boards(root_args).values()

            with open(kconfig_boards_file, 'w') as fp:
                fp.write('source "Kconfig.constants"\n')
                for board in v2_boards:
                    fp.write(
                        'source "'
                        + (board.directories[0] / ('Kconfig.' + board.name)).as_posix()
                        + '"\n'
                    )
                    if len(board.directories) > 1:
                        for board_dir in board.directories[1:]:
                            fp.write(
                                'osource "'
                                + (board_dir / ('Kconfig.' + board.name)).as_posix()
                                + '"\n'
                            )

            with open(kconfig_file, 'w') as fp:
                fp.write('source "Kconfig.constants"\n')
                for board in v2_boards:
                    for board_dir in board.directories:
                        fp.write('osource "' + (board_dir / 'Kconfig').as_posix() + '"\n')

            kconfig_list = [
                kconfiglib_dir + '/boards/Kconfig',
                kconfiglib_dir + '/boards/Kconfig.boards',
            ]

            for kconfigfile in kconfig_list:
                try:
                    kconf = kconfiglib.Kconfig(filename=kconfigfile, warn=False)
                except kconfiglib.KconfigError as e:
                    self.failure(str(e))
                    raise EndTest from e

                board_defined_kconfigs = []
                for node in kconf.node_iter():
                    if not isinstance(node.item, kconfiglib.Symbol):
                        continue

                    if node.item.type != 0:
                        board_defined_kconfigs.append(node.item.name)

                for board in v2_boards:
                    board_str = 'BOARD_' + re.sub(r"[^a-zA-Z0-9_]", "_", board.name).upper()

                    if board_str in board_defined_kconfigs:
                        for node in kconf.node_iter():
                            if not isinstance(node.item, kconfiglib.Symbol):
                                continue

                            if node.item.name == board_str:
                                self.fmtd_failure(
                                    "error",
                                    "BoardRedefiningBuildSystemKconfigs",
                                    node.item.nodes[0].loc[0],
                                    node.item.nodes[0].loc[1],
                                    desc=f"""
Found board redefining build system defined Kconfig symbol: CONFIG_{board_str}
""",
                                )
                                break

                    for qualifier in list_boards.board_v2_qualifiers(board):
                        board_str = (
                            'BOARD_' + re.sub(r"[^a-zA-Z0-9_]", "_", board.name + '/' + qualifier)
                        ).upper()

                        if board_str in board_defined_kconfigs:
                            for node in kconf.node_iter():
                                if not isinstance(node.item, kconfiglib.Symbol):
                                    continue

                                if node.item.name == board_str:
                                    self.fmtd_failure(
                                        "error",
                                        "BoardRedefiningBuildSystemKconfigs",
                                        node.item.nodes[0].loc[0],
                                        node.item.nodes[0].loc[1],
                                        desc=f"""
Found board redefining build system defined Kconfig symbol: CONFIG_{board_str}
""",
                                    )
                                    break

        finally:
            # Clean up the temporary directory
            shutil.rmtree(kconfiglib_dir)

    # This check is not ran globally in all Kconfig checks and must be explicity ran by tests
    def check_defining_kconfigs_in_board_defconfig_files(self):
        """
        Checks for boards that define Kconfigs inside of the Kconfig.defconfig file
        """
        kconfiglib_dir = tempfile.mkdtemp(prefix="kconfiglib_")

        # Put the Kconfiglib path first to make sure no local Kconfiglib version is
        # used
        kconfig_path = ZEPHYR_BASE / "scripts" / "kconfig"
        if not kconfig_path.exists():
            self.error(kconfig_path + " not found")

        sys.path.insert(0, str(kconfig_path))
        # Import globally so that e.g. kconfiglib.Symbol can be referenced in
        # tests
        global kconfiglib
        import kconfiglib

        # Look up Kconfig files relative to ZEPHYR_BASE
        os.environ["srctree"] = str(ZEPHYR_BASE)  # noqa: SIM112

        # Parse the entire Kconfig tree, to make sure we see all symbols
        os.environ["SOC_DIR"] = "soc/"
        os.environ["ARCH_DIR"] = "arch/"
        os.environ["BOARD"] = "boards"
        os.environ["ARCH"] = "*"
        os.environ["KCONFIG_BINARY_DIR"] = kconfiglib_dir
        os.environ['DEVICETREE_CONF'] = "dummy"
        kconfig_env_file = os.path.join(kconfiglib_dir, "kconfig_module_dirs.env")
        settings_file = os.path.join(kconfiglib_dir, "settings_file.txt")

        try:
            # For multi repo support
            self.get_modules(
                kconfig_env_file,
                os.path.join(kconfiglib_dir, "Kconfig.modules"),
                os.path.join(kconfiglib_dir, "Kconfig.sysbuild.modules"),
                settings_file,
            )

            os.environ['HWM_SCHEME'] = 'v2'
            os.environ["KCONFIG_BOARD_DIR"] = os.path.join(kconfiglib_dir, 'boards')
            os.environ["KCONFIG_WARN_UNDEF"] = "n"

            os.makedirs(os.path.join(kconfiglib_dir, 'boards'), exist_ok=True)

            kconfig_file = os.path.join(kconfiglib_dir, 'boards', 'Kconfig.defconfig')

            board_roots = get_module_setting_root('board', settings_file)
            board_roots.insert(0, ZEPHYR_BASE)
            soc_roots = get_module_setting_root('soc', settings_file)
            soc_roots.insert(0, ZEPHYR_BASE)
            root_args = argparse.Namespace(
                **{
                    'board_roots': board_roots,
                    'soc_roots': soc_roots,
                    'board': None,
                    'board_dir': [],
                }
            )
            v2_boards = list_boards.find_v2_boards(root_args).values()

            with open(kconfig_file, 'w') as fp:
                fp.write('source "Kconfig.constants"\n')

                for board in v2_boards:
                    for board_dir in board.directories:
                        fp.write('osource "' + (board_dir / 'Kconfig.defconfig').as_posix() + '"\n')

            try:
                kconf = kconfiglib.Kconfig(filename=kconfig_file, warn=False)
            except kconfiglib.KconfigError as e:
                self.failure(str(e))
                raise EndTest from e

            reported_syms = set()
            for node in kconf.node_iter():
                if not isinstance(node.item, kconfiglib.Symbol):
                    continue

                if node.item.type != kconfiglib.UNKNOWN and node.item.name not in reported_syms:
                    reported_syms.add(node.item.name)
                    self.fmtd_failure(
                        "error",
                        "BoardDefiningKconfigInDefconfigFile",
                        node.item.nodes[0].loc[0],
                        node.item.nodes[0].loc[1],
                        desc=f"""
Found board defining a new Kconfig symbol in a Kconfig.defconfig file: CONFIG_{node.item.name}
""",
                    )

        finally:
            # Clean up the temporary directory
            shutil.rmtree(kconfiglib_dir)

    def get_defined_syms(self, kconf):
        # Returns a set() with the names of all defined Kconfig symbols (with no
        # 'CONFIG_' prefix). This is complicated by samples and tests defining
        # their own Kconfig trees. For those, just grep for 'config FOO' to find
        # definitions. Doing it "properly" with Kconfiglib is still useful for
        # the main tree, because some symbols are defined using preprocessor
        # macros.

        # Warning: Needs to work with both --perl-regexp and the 're' module.
        # (?:...) is a non-capturing group.
        regex = r"^\s*(?:menu)?config\s*([A-Z0-9_]+)\s*(?:#|$)"

        # Grep samples/ and tests/ for symbol definitions in all modules
        grep_stdout = self.module_kconfigs(regex)

        # Generate combined list of configs and choices from the main Kconfig tree.
        kconf_syms = kconf.unique_defined_syms + kconf.unique_choices

        # Symbols from the main Kconfig tree + grepped definitions from samples
        # and tests
        return set(
            [sym.name for sym in kconf_syms] + re.findall(regex, grep_stdout, re.MULTILINE)
        ).union(self.get_logging_syms(kconf))

    def check_hardening_data(self, kconf):
        """
        Checks that the hardening database (scripts/kconfig/hardening.yaml
        plus the hardening.yaml fragments next to subsystem Kconfig files)
        parses, matches its schema, and only references Kconfig symbols that
        exist, with values coherent with each symbol's type.
        """
        # scripts/kconfig is on sys.path since parse_kconfig() ran
        import hardeninglib

        # A misnamed fragment would silently not be loaded; make it loud.
        fragment_name_re = re.compile(r"harden.*\.ya?ml$", re.IGNORECASE)
        for root in hardeninglib.FRAGMENT_ROOTS:
            root_dir = Path(ZEPHYR_BASE) / root
            if not root_dir.is_dir():
                continue
            for path in root_dir.rglob("*.y*ml"):
                if fragment_name_re.search(path.name) and path.name != hardeninglib.FRAGMENT_NAME:
                    self.failure(
                        f"{path.relative_to(ZEPHYR_BASE)} looks like a "
                        "hardening database fragment but is not named "
                        f"'{hardeninglib.FRAGMENT_NAME}', so it will not be "
                        "loaded. Hint: rename it."
                    )

        try:
            database = hardeninglib.load_database()
        except hardeninglib.HardeningDatabaseError as e:
            self.failure(f"Malformed hardening database: {e}")
            return

        profile_errors = hardeninglib.check_profile_integrity(database)
        for error in profile_errors:
            self.failure(
                f"Hardening database: {error}\n"
                "Hint: profiles are defined in scripts/kconfig/hardening.yaml."
            )

        defined_syms = self.get_defined_syms(kconf)
        for name, rule in database['rules'].items():
            hint = f"Hint: update '{rule['source']}' accordingly."

            if name not in defined_syms:
                self.failure(f"CONFIG_{name} in {rule['source']} does not exist in Kconfig. {hint}")
                continue

            sym = kconf.syms.get(name)
            if sym is None:
                # Defined only in a sample/test Kconfig tree; the symbol's
                # type is not available for further checking.
                continue

            is_numeric = sym.orig_type in (kconfiglib.INT, kconfiglib.HEX)

            # The schema guarantees a rule carries either a value or a
            # min/max constraint, so 'value' is set in the branches below.
            if rule['min'] is not None or rule['max'] is not None:
                if not is_numeric:
                    self.failure(
                        f"CONFIG_{name} in {rule['source']} has a min/max "
                        f"constraint, but is not an int/hex symbol. {hint}"
                    )
            elif sym.orig_type in (kconfiglib.BOOL, kconfiglib.TRISTATE):
                valid = ('y', 'n', 'm') if sym.orig_type is kconfiglib.TRISTATE else ('y', 'n')
                if rule['value'] not in valid:
                    self.failure(
                        f"CONFIG_{name} in {rule['source']} recommends value "
                        f"'{rule['value']}', which is not valid for a "
                        f"{kconfiglib.TYPE_TO_STR[sym.orig_type]} symbol. {hint}"
                    )
            elif is_numeric:
                try:
                    int(rule['value'], 0)
                except ValueError:
                    self.failure(
                        f"CONFIG_{name} in {rule['source']} recommends "
                        f"value '{rule['value']}', which is not valid "
                        f"for an int/hex symbol. {hint}"
                    )

        # The redundancy analysis resolves profile inheritance, so it can
        # only run once the profiles themselves are known to be consistent.
        if not profile_errors:
            self.check_no_redundant_hardening_rules(kconf, database)

    def check_no_redundant_hardening_rules(self, kconf, database):
        """
        Checks that no 'n' rule in the hardening database is redundant: a
        rule for a symbol that can only be enabled while violating another
        'n' rule applying to at least the same profiles adds nothing (e.g.
        FILE_SYSTEM_SHELL=n is pointless when SHELL=n is already flagged
        for the same profiles and FILE_SYSTEM_SHELL depends on SHELL).
        Rules for symbols that merely 'select' a flagged symbol are not
        redundant; they point at the actionable option.
        """
        # scripts/kconfig is on sys.path since parse_kconfig() ran
        import hardeninglib

        profiles = database['profiles']

        def applies_to(rule):
            # profiles a rule is active in, following 'extends'
            return {
                p
                for p in profiles
                if hardeninglib.profile_closure(profiles, p) & set(rule['profiles'])
            }

        off_rules = {name: rule for name, rule in database['rules'].items() if rule['value'] == 'n'}

        def required_syms(sym, seen):
            # Symbols that must be enabled for 'sym' to be enabled:
            # positive AND-branches of the direct dependencies, followed
            # transitively. Conservative: OR/NOT branches are skipped.
            out = []

            def walk(expr):
                if isinstance(expr, kconfiglib.Symbol):
                    if not expr.is_constant and expr.name not in seen:
                        seen.add(expr.name)
                        out.append(expr)
                        walk(expr.direct_dep)
                elif isinstance(expr, tuple) and expr[0] == kconfiglib.AND:
                    walk(expr[1])
                    walk(expr[2])

            walk(sym.direct_dep)
            return out

        for name, rule in off_rules.items():
            sym = kconf.syms.get(name)
            if sym is None:
                continue
            for dep in required_syms(sym, {name}):
                other = off_rules.get(dep.name)
                if other and applies_to(rule) <= applies_to(other):
                    self.failure(
                        f"CONFIG_{name} in {rule['source']} is redundant: "
                        f"it requires CONFIG_{dep.name}, which "
                        f"{other['source']} already recommends disabling "
                        "for the same profiles. Hint: remove the "
                        f"CONFIG_{name} rule."
                    )

    def check_top_menu_not_too_long(self, kconf):
        """
        Checks that there aren't too many items in the top-level menu (which
        might be a sign that stuff accidentally got added there)
        """
        max_top_items = 50

        n_top_items = 0
        node = kconf.top_node.list
        while node:
            # Only count items with prompts. Other items will never be
            # shown in the menuconfig (outside show-all mode).
            if node.prompt:
                n_top_items += 1
            node = node.next

        if n_top_items > max_top_items:
            self.failure(f"""
Expected no more than {max_top_items} potentially visible items (items with
prompts) in the top-level Kconfig menu, found {n_top_items} items. If you're
deliberately adding new entries, then bump the 'max_top_items' variable in
{__file__}.""")

    def check_no_redefined_in_defconfig(self, kconf):
        # Checks that no symbols are (re)defined in defconfigs.

        for node in kconf.node_iter():
            # 'kconfiglib' is global
            # pylint: disable=undefined-variable
            if "defconfig" in node.filename and (node.prompt or node.help):
                name = (
                    node.item.name
                    if node.item not in (kconfiglib.MENU, kconfiglib.COMMENT)
                    else str(node)
                )
                self.failure(f"""
Kconfig node '{name}' found with prompt or help in {node.filename}.
Options must not be defined in defconfig files.
""")
                continue

    def check_no_enable_in_boolean_prompt(self, kconf):
        # Checks that boolean's prompt does not start with "Enable...".

        for node in kconf.node_iter():
            # skip Kconfig nodes not in-tree (will present an absolute path)
            if os.path.isabs(node.filename):
                continue

            # 'kconfiglib' is global
            # pylint: disable=undefined-variable

            # only process boolean symbols with a prompt
            if (
                not isinstance(node.item, kconfiglib.Symbol)
                or node.item.type != kconfiglib.BOOL
                or not node.prompt
                or not node.prompt[0]
            ):
                continue

            if re.match(r"^[Ee]nable.*", node.prompt[0]):
                self.failure(f"""
Boolean option '{node.item.name}' prompt must not start with 'Enable...'. Please
check Kconfig guidelines.
""")
                continue

    def check_no_pointless_menuconfigs(self, kconf):
        # Checks that there are no pointless 'menuconfig' symbols without
        # children in the Kconfig files

        bad_mconfs = []
        for node in kconf.node_iter():
            # 'kconfiglib' is global
            # pylint: disable=undefined-variable

            # Avoid flagging empty regular menus and choices, in case people do
            # something with 'osource' (could happen for 'menuconfig' symbols
            # too, though it's less likely)
            if node.is_menuconfig and not node.list and isinstance(node.item, kconfiglib.Symbol):
                bad_mconfs.append(node)

        if bad_mconfs:
            self.failure(
                """\
Found pointless 'menuconfig' symbols without children. Use regular 'config'
symbols instead. See
https://docs.zephyrproject.org/latest/build/kconfig/tips.html#menuconfig-symbols.

"""
                + "\n".join(
                    f"{node.item.name:35} {node.filename}:{node.linenr}" for node in bad_mconfs
                )
            )

    def check_no_undef_within_kconfig(self, kconf):
        """
        Checks that there are no references to undefined Kconfig symbols within
        the Kconfig files

        kconfiglib warning format:
            "warning: undefined symbol MY_SYMBOL:\n\n- Referenced at ..."
        """
        _sym_re = re.compile(r"undefined symbol (\w+)")

        # Load list of configs to ignore for this check
        undef_kconfig_allowlist_extra = []
        if path := os.environ.get("UNDEF_KCONFIG_INSIDE_ALLOWLIST_FILE", None):
            logging.info(f"Loading allowed undefined symbols from {path}")
            undef_kconfig_allowlist_extra = get_set_from_file(path)

        def is_allowed(warning):
            m = _sym_re.search(warning)
            return m is not None and m.group(1) in undef_kconfig_allowlist_extra

        undef_ref_warnings = "\n\n\n".join(
            warning
            for warning in kconf.warnings
            if "undefined symbol" in warning and not is_allowed(warning)
        )

        if undef_ref_warnings:
            msg = f"Undefined Kconfig symbols:\n\n {undef_ref_warnings}"
            if self.UNDEF_SYMBOL_HINT:
                msg += f"\n\n{self.UNDEF_SYMBOL_HINT}"
            self.failure(msg)

    def check_soc_name_sync(self, kconf):
        root_args = argparse.Namespace(**{'soc_roots': [ZEPHYR_BASE]})
        v2_systems = list_hardware.find_v2_systems(root_args)

        soc_names = {soc.name for soc in v2_systems.get_socs()}

        soc_kconfig_names = set()
        for node in kconf.node_iter():
            # 'kconfiglib' is global
            # pylint: disable=undefined-variable
            if isinstance(node.item, kconfiglib.Symbol) and node.item.name == "SOC":
                n = node.item
                for d in n.defaults:
                    soc_kconfig_names.add(d[0].name)

        soc_name_warnings = []
        for name in soc_names:
            if name not in soc_kconfig_names:
                soc_name_warnings.append(f"soc name: {name} not found in CONFIG_SOC defaults.")

        if soc_name_warnings:
            soc_name_warning_str = '\n'.join(soc_name_warnings)
            self.failure(f'''
Missing SoC names or CONFIG_SOC vs soc.yml out of sync:

{soc_name_warning_str}
''')

    def check_no_undef_outside_kconfig(self, kconf):
        """
        Checks that there are no references to undefined Kconfig symbols
        outside Kconfig files (any CONFIG_FOO where no FOO symbol exists)
        """
        # Grep for symbol references.
        #
        # Example output line for a reference to CONFIG_FOO at line 17 of
        # foo/bar.c:
        #
        #   foo/bar.c<null>17<null>#ifdef CONFIG_FOO
        #
        # 'git grep --only-matching' would get rid of the surrounding context
        # ('#ifdef '), but it was added fairly recently (second half of 2018),
        # so we extract the references from each line ourselves instead.
        #
        # The regex uses word boundaries (\b) to isolate the reference, and
        # negative lookahead to automatically allowlist the following:
        #
        #  - ##, for token pasting (CONFIG_FOO_##X)
        #
        #  - $, e.g. for CMake variable expansion (CONFIG_FOO_${VAR})
        #
        #  - @, e.g. for CMakes's configure_file() (CONFIG_FOO_@VAR@)
        #
        #  - {, e.g. for Python scripts ("CONFIG_FOO_{}_BAR".format(...)")
        #
        #  - *, meant for comments like '#endif /* CONFIG_FOO_* */

        defined_syms = self.get_defined_syms(kconf)

        # Maps each undefined symbol to a list <filename>:<linenr> strings
        undef_to_locs = collections.defaultdict(list)

        # Warning: Needs to work with both --perl-regexp and the 're' module
        regex = r"\b" + self.CONFIG_ + r"[A-Z0-9_]+\b(?!\s*##|[$@{(.*])"

        # Skip doc/releases and doc/security/vulnerabilities, which often
        # reference removed symbols
        grep_stdout = git(
            "grep",
            "--line-number",
            "-I",
            "--null",
            "--perl-regexp",
            regex,
            "--",
            ":!/doc/releases",
            ":!/doc/develop/manifest/external",
            ":!/doc/security/vulnerabilities.rst",
            ":!/doc/security/vulnerabilities",
            cwd=GIT_TOP,
            ignore_non_zero=True,
        )

        self_folder = Path(__file__).resolve().parent

        if hasattr(self, 'UNDEF_KCONFIG_ALLOWLIST'):
            # Overridden at the class level
            undef_kconfig_allowlist = self.UNDEF_KCONFIG_ALLOWLIST
            allowlist_hint = f"{type(self).__name__}.UNDEF_KCONFIG_ALLOWLIST"
        else:
            # Load from the text file
            default_allowlist_file = self_folder / 'undef_kconfig_allowlist.txt'
            undef_kconfig_allowlist = get_set_from_file(str(default_allowlist_file))
            allowlist_hint = str(default_allowlist_file)

        # Load extensions to UNDEF_KCONFIG_ALLOWLIST
        undef_kconfig_allowlist_extra = []
        if path := os.environ.get("UNDEF_KCONFIG_OUTSIDE_ALLOWLIST_FILE", None):
            logging.info(f"Loading extra UNDEF_KCONFIG_ALLOWLIST values from {path}")
            undef_kconfig_allowlist_extra = get_set_from_file(path)

        # Load the per-file allowlist: files listed here are skipped entirely
        default_files_allowlist_file = self_folder / 'undef_kconfig_files_allowlist.txt'
        undef_kconfig_files_allowlist = get_set_from_file(str(default_files_allowlist_file))

        # Load extensions to the per-file allowlist via environment variable
        if path := os.environ.get("UNDEF_KCONFIG_FILES_ALLOWLIST_FILE", None):
            logging.info(f"Loading extra file allowlist entries from {path}")
            undef_kconfig_files_allowlist |= get_set_from_file(path)

        # splitlines() supports various line terminators
        for grep_line in grep_stdout.splitlines():
            path, lineno, line = grep_line.split("\0")

            # Skip files whose CONFIG_ references are explicitly allowlisted
            if path in undef_kconfig_files_allowlist:
                continue

            # Extract symbol references (might be more than one) within the
            # line
            for sym_name in re.findall(regex, line):
                sym_name = sym_name[len(self.CONFIG_) :]  # Strip CONFIG_
                if (
                    sym_name not in defined_syms
                    and sym_name not in undef_kconfig_allowlist
                    and sym_name not in undef_kconfig_allowlist_extra
                    and not (sym_name.endswith("_MODULE") and sym_name[:-7] in defined_syms)
                    and not sym_name.startswith("BOARD_REVISION_")
                    and not (sym_name.startswith("DT_HAS_") and sym_name.endswith("_ENABLED"))
                ):
                    undef_to_locs[sym_name].append(f"{path}:{lineno}")

        if not undef_to_locs:
            return

        # String that describes all referenced but undefined Kconfig symbols,
        # in alphabetical order, along with the locations where they're
        # referenced. Example:
        #
        #   CONFIG_ALSO_MISSING    arch/xtensa/core/fatal.c:273
        #   CONFIG_MISSING         arch/xtensa/core/fatal.c:264, subsys/fb/cfb.c:20
        undef_desc = "\n".join(
            f"{self.CONFIG_}{sym_name:35} {', '.join(locs)}"
            for sym_name, locs in sorted(undef_to_locs.items())
        )

        self.failure(f"""
Found references to undefined Kconfig symbols. If any of these are false
positives, then add them to {allowlist_hint}.

If the reference is for a comment like /* CONFIG_FOO_* */ (or
/* CONFIG_FOO_*_... */), then please use exactly that form (with the '*'). The
CI check knows not to flag it.

More generally, a reference followed by $, @, {{, (, ., *, or ## will never be
flagged.

{undef_desc}""")


class KconfigBasicCheck(KconfigCheck):
    """
    Checks if we are introducing any new warnings/errors with Kconfig,
    for example using undefined Kconfig variables.
    This runs the basic Kconfig test, which is checking only for undefined
    references inside the Kconfig tree.
    """

    name = "KconfigBasic"

    def check_no_undef_outside_kconfig(self, kconf):
        pass

    def check_hardening_data(self, kconf):
        pass


class KconfigBasicNoModulesCheck(KconfigBasicCheck):
    """
    Checks if we are introducing any new warnings/errors with Kconfig when no
    modules are available. Catches symbols used in the main repository but
    defined only in a module.
    """

    name = "KconfigBasicNoModules"
    path_hint = "<zephyr-base>"
    EMPTY_FILE_CONTENTS = "# Empty\n"

    def get_modules(self, module_dirs_file, modules_file, sysbuild_modules_file, settings_file):
        with open(module_dirs_file, 'w') as fp_module_file:
            fp_module_file.write(self.EMPTY_FILE_CONTENTS)

        with open(modules_file, 'w') as fp_module_file:
            fp_module_file.write(self.EMPTY_FILE_CONTENTS)

        with open(sysbuild_modules_file, 'w') as fp_module_file:
            fp_module_file.write(self.EMPTY_FILE_CONTENTS)


class KconfigHWMv2Check(KconfigBasicCheck):
    """
    This runs the Kconfig test for board and SoC v2 scheme.
    This check ensures that all symbols inside the v2 scheme is also defined
    within the same tree.
    This ensures the board and SoC trees are fully self-contained and reusable.
    """

    name = "KconfigHWMv2"
    doc = zephyr_doc_detail_builder("/hardware/porting/board_porting.html#write-kconfig-files")

    # Use dedicated Kconfig board / soc v2 scheme file.
    # This file sources only v2 scheme tree.
    FILENAME = os.path.join(os.path.dirname(__file__), "Kconfig.board.v2")

    UNDEF_SYMBOL_HINT = """\
This check loads only the board and SoC Kconfig trees (Kconfig.<board> and
Kconfig.soc files) without the rest of the Zephyr Kconfig tree, because those
files must be loadable standalone; for example, sysbuild also loads them.

Probable causes of the undefined symbol warnings above:
- A Kconfig.<board> or Kconfig.soc file references a symbol defined outside
  the board and SoC Kconfig trees, for example a driver or subsystem symbol.
  Move the reference to the Kconfig or Kconfig.defconfig file of the board or
  SoC instead, as those files are only loaded in the full Zephyr Kconfig tree.
- The symbol name is misspelled, or the file defining it is not sourced."""

    def run(self):
        super().run()
        self.check_redefined_board_kconfigs()
        self.check_defining_kconfigs_in_board_defconfig_files()


class SysbuildKconfigCheck(KconfigCheck):
    """
    Checks if we are introducing any new warnings/errors with sysbuild Kconfig,
    for example using undefined Kconfig variables.
    """

    name = "SysbuildKconfig"

    FILENAME = "share/sysbuild/Kconfig"
    CONFIG_ = "SB_CONFIG_"

    # A different allowlist is used for symbols prefixed with SB_CONFIG_ (omitted here).
    UNDEF_KCONFIG_ALLOWLIST = {
        # zephyr-keep-sorted-start re(^\s+")
        "FOO",
        "MY_IMAGE",  # Used in sysbuild documentation as example
        "OTHER_APP_IMAGE_NAME",  # Used in sysbuild documentation as example
        "OTHER_APP_IMAGE_PATH",  # Used in sysbuild documentation as example
        "SECOND_SAMPLE",  # Used in sysbuild documentation
        # zephyr-keep-sorted-stop
    }

    def check_hardening_data(self, kconf):
        # The hardening database references application Kconfig symbols,
        # which do not exist in the sysbuild Kconfig tree.
        pass


class SysbuildKconfigBasicCheck(SysbuildKconfigCheck, KconfigBasicCheck):
    """
    Checks if we are introducing any new warnings/errors with sysbuild Kconfig,
    for example using undefined Kconfig variables.
    This runs the basic Kconfig test, which is checking only for undefined
    references inside the sysbuild Kconfig tree.
    """

    name = "SysbuildKconfigBasic"


class SysbuildKconfigBasicNoModulesCheck(SysbuildKconfigCheck, KconfigBasicNoModulesCheck):
    """
    Checks if we are introducing any new warnings/errors with sysbuild Kconfig
    when no modules are available. Catches symbols used in the main repository
    but defined only in a module.
    """

    name = "SysbuildKconfigBasicNoModules"
    path_hint = "<zephyr-base>"


class Nits(ComplianceTest):
    """
    Checks various nits in added/modified files. Doesn't check stuff that's
    already covered by e.g. checkpatch.pl and pylint.
    """

    name = "Nits"
    doc = zephyr_doc_detail_builder("/contribute/style/index.html")

    def run(self):
        # Loop through added/modified files
        for fname in get_files(filter="d"):
            if "Kconfig" in fname:
                self.check_kconfig_header(fname)
                self.check_redundant_zephyr_source(fname)

            if fname.startswith("dts/bindings/"):
                self.check_redundant_document_separator(fname)

            if (
                fname.endswith(
                    (
                        ".c",
                        ".conf",
                        ".cpp",
                        ".dts",
                        ".overlay",
                        ".h",
                        ".ld",
                        ".py",
                        ".rst",
                        ".txt",
                        ".yaml",
                        ".yml",
                    )
                )
                or "Kconfig" in fname
                or "defconfig" in fname
                or fname == "README"
            ):
                self.check_source_file(fname)

    def check_kconfig_header(self, fname):
        # Checks for a spammy copy-pasted header format

        with open(GIT_TOP / fname, encoding="utf-8") as f:
            contents = f.read()

        # 'Kconfig - yada yada' has a copy-pasted redundant filename at the
        # top. This probably means all of the header was copy-pasted.
        if re.match(r"\s*#\s*(K|k)config[\w.-]*\s*-", contents):
            self.failure(f"""
Please use this format for the header in '{fname}' (see
https://docs.zephyrproject.org/latest/build/kconfig/tips.html#header-comments-and-other-nits):

    # <Overview of symbols defined in the file, preferably in plain English>
    (Blank line)
    # Copyright (c) 2019 ...
    # SPDX-License-Identifier: <License>
    (Blank line)
    (Kconfig definitions)

Skip the "Kconfig - " part of the first line, since it's clear that the comment
is about Kconfig from context. The "# Kconfig - " is what triggers this
failure.
""")

    def check_redundant_zephyr_source(self, fname):
        # Checks for 'source "$(ZEPHYR_BASE)/Kconfig[.zephyr]"', which can be
        # be simplified to 'source "Kconfig[.zephyr]"'

        with open(GIT_TOP / fname, encoding="utf-8") as f:
            # Look for e.g. rsource as well, for completeness
            match = re.search(
                r'^\s*(?:o|r|or)?source\s*"\$\(?ZEPHYR_BASE\)?/(Kconfig(?:\.zephyr)?)"',
                f.read(),
                re.MULTILINE,
            )

            if match:
                self.failure(
                    """
Redundant 'source "$(ZEPHYR_BASE)/{0}" in '{1}'. Just do 'source "{0}"'
instead. The $srctree environment variable already points to the Zephyr root,
and all 'source's are relative to it.""".format(match.group(1), fname)
                )

    def check_redundant_document_separator(self, fname):
        # Looks for redundant '...' document separators in bindings

        with open(GIT_TOP / fname, encoding="utf-8") as f:
            if re.search(r"^\.\.\.", f.read(), re.MULTILINE):
                self.failure(f"""\
Redundant '...' document separator in {fname}. Binding YAML files are never
concatenated together, so no document separators are needed.""")

    def check_source_file(self, fname):
        # Generic nits related to various source files

        with open(GIT_TOP / fname, encoding="utf-8") as f:
            contents = f.read()

        if not contents:
            return

        if not contents.endswith("\n"):
            self.failure(f"Missing newline at end of '{fname}'. Check your text editor settings.")

        if contents.startswith("\n"):
            self.failure(f"Please remove blank lines at start of '{fname}'")

        if contents.endswith("\n\n"):
            self.failure(f"Please remove blank lines at end of '{fname}'")


class GitDiffCheck(ComplianceTest):
    """
    Checks for conflict markers or whitespace errors with git diff --check
    """

    name = "GitDiffCheck"
    doc = "Git conflict markers and whitespace errors are not allowed in added changes"
    needs_commits = True

    def run(self):
        offending_lines = []
        # Use regex to filter out unnecessay output
        # Reason: `--check` is mutually exclusive with `--name-only` and `-s`
        p = re.compile(r"\S+\: .*\.")

        for shaidx in get_shas(COMMIT_RANGE):
            # Ignore non-zero return status code
            # Reason: `git diff --check` sets the return code to the number of offending lines
            cmd = ["diff", f"{shaidx}^!", "--check", "--", ":!*.diff", ":!*.patch"]
            diff = git(*cmd, ignore_non_zero=True)

            lines = p.findall(diff)
            lines = map(lambda x: f"{shaidx}: {x}", lines)
            offending_lines.extend(lines)

        if len(offending_lines) > 0:
            self.failure("\n".join(offending_lines))


class LicenseAndCopyrightCheck(ComplianceTest):
    """
    Verify that every file touched by the patch set has correct SPDX headers and uses allowed
    license.
    """

    name = "LicenseAndCopyrightCheck"
    doc = "Check SPDX headers and copyright lines with the reuse Python API."

    def _report_violations(
        self,
        paths: Iterable[Path],
        title: str,
        severity: str,
        desc: str | None = None,
    ) -> None:
        for p in paths:
            rel_path = os.path.relpath(str(p), GIT_TOP)
            self.fmtd_failure(severity, title, rel_path, desc=desc or "", line=1)

    def run(self) -> None:
        changed_files = get_files(filter="d")
        if not changed_files:
            return

        # Only scan text files for now, in the future we may want to leverage REUSE standard's
        # ability to also associate license/copyright info with binary files.
        filtered_files = []
        for file in changed_files:
            full_path = GIT_TOP / file
            mime_type = magic.from_file(os.fspath(full_path), mime=True)
            if mime_type.startswith("text/"):
                filtered_files.append(file)
        changed_files = filtered_files

        project = Project.from_directory(GIT_TOP)
        report = ProjectSubsetReport.generate(project, changed_files, multiprocessing=False)

        self._report_violations(
            report.files_without_licenses,
            "License missing",
            "warning",
            "File has no SPDX-License-Identifier header, consider adding one.",
        )

        self._report_violations(
            report.files_without_copyright,
            "Copyright missing",
            "warning",
            "File has no SPDX-FileCopyrightText header, consider adding one.",
        )

        for lic_id, paths in getattr(report, "missing_licenses", {}).items():
            self._report_violations(
                paths,
                "License may not be allowed",
                "warning",
                (
                    f"License file for '{lic_id}' not found in /LICENSES. Please check "
                    "https://docs.zephyrproject.org/latest/contribute/guidelines.html#components-using-other-licenses."
                ),
            )

        self._check_documented_exceptions(project, changed_files)

    def _check_documented_exceptions(self, project: Project, changed_files: Iterable) -> None:
        """Flag non-Apache-2.0 files that are not documented as an exception.

        Zephyr is Apache-2.0 as a whole; per the project charter CC-BY-4.0 is
        allowed for documentation only. Any other license, or CC-BY-4.0 on a
        non-documentation file, must be listed on the
        :ref:`licensing page <zephyr_licensing>`. That page is generated from
        the ``[[annotations]]`` blocks in ``REUSE.toml`` that carry a
        ``Zephyr-Description`` key, so such a file is considered documented if and
        only if it is matched by one of those blocks. The detection itself lives
        in ``scripts/list_undocumented_licenses.py`` and is shared with that
        tool and the docs licensing page.
        """
        for file, licenses in undocumented(project, changed_files):
            self.fmtd_failure(
                "error",
                "Undocumented license",
                file,
                line=1,
                desc=(
                    f"File is licensed as {', '.join(sorted(licenses))}, which is not "
                    "Apache-2.0. Importing code under another license has prerequisites; make "
                    "sure the steps in "
                    "https://docs.zephyrproject.org/latest/contribute/guidelines.html"
                    "#components-using-other-licenses have been followed. Then document the "
                    "component as an [[annotations]] entry with a 'Zephyr-Description' key in "
                    "REUSE.toml, so it is listed on the licensing page "
                    "(https://docs.zephyrproject.org/latest/LICENSING.html)."
                ),
            )


class GitLint(ComplianceTest):
    """
    Runs gitlint on the commits and finds issues with style and syntax

    """

    name = "Gitlint"
    doc = zephyr_doc_detail_builder("/contribute/guidelines.html#commit-guidelines")
    needs_commits = True

    def run(self):
        # By default gitlint looks for .gitlint configuration only in
        # the current directory
        try:
            subprocess.run(
                'gitlint --commits ' + COMMIT_RANGE,
                check=True,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                shell=True,
                cwd=GIT_TOP,
            )

        except subprocess.CalledProcessError as ex:
            self.failure(ex.output.decode("utf-8"))


class PyLint(ComplianceTest):
    """
    Runs pylint on all .py files, with a limited set of checks enabled. The
    configuration is in the pylintrc file.
    """

    name = "Pylint"
    doc = "See https://www.pylint.org/ for more details"

    def run(self):
        # Path to pylint configuration file
        pylintrc = os.path.abspath(os.path.join(os.path.dirname(__file__), "pylintrc"))

        # Path to additional pylint check scripts
        check_script_dir = os.path.abspath(
            os.path.join(os.path.dirname(__file__), "../pylint/checkers")
        )

        # List of files added/modified by the commit(s).
        files = get_files(filter="d")

        # Filter out everything but Python files. Keep filenames
        # relative (to GIT_TOP) to stay farther from any command line
        # limit.
        py_files = filter_py(GIT_TOP, files)
        if not py_files:
            return

        python_environment = os.environ.copy()
        if "PYTHONPATH" in python_environment:
            python_environment["PYTHONPATH"] = (
                check_script_dir + ":" + python_environment["PYTHONPATH"]
            )
        else:
            python_environment["PYTHONPATH"] = check_script_dir

        pylintcmd = [
            "pylint",
            "--output-format=json2",
            "--rcfile=" + pylintrc,
            "--load-plugins=argparse-checker",
        ] + py_files
        logger.info(cmd2str(pylintcmd))
        try:
            subprocess.run(
                pylintcmd,
                check=True,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                cwd=GIT_TOP,
                env=python_environment,
            )
        except subprocess.CalledProcessError as ex:
            output = ex.output.decode("utf-8")
            messages = json.loads(output)['messages']
            for m in messages:
                severity = 'unknown'
                if m['messageId'][0] in ('F', 'E'):
                    severity = 'error'
                elif m['messageId'][0] in ('W', 'C', 'R', 'I'):
                    severity = 'warning'
                self.fmtd_failure(
                    severity,
                    m['messageId'],
                    m['path'],
                    m['line'],
                    col=str(m['column']),
                    desc=m['message'] + f" ({m['symbol']})",
                )

            if len(messages) == 0:
                # If there are no specific messages add the whole output as a failure
                self.failure(output)


def filter_py(root, fnames):
    # PyLint check helper. Returns all Python script filenames among the
    # filenames in 'fnames', relative to directory 'root'.
    #
    # Uses the python-magic library, so that we can detect Python
    # files that don't end in .py as well. python-magic is a frontend
    # to libmagic, which is also used by 'file'.
    return [
        fname
        for fname in fnames
        if (
            fname.endswith(".py")
            or (
                not Path(fname).suffix
                and magic.from_file(os.path.join(root, fname), mime=True)
                in ("text/x-python", "text/x-script.python")
            )
        )
    ]


class CMakeStyle(StyleCheckMixin, ComplianceTest):
    """
    Checks the CMake style of added/modified files against the Zephyr CMake style
    guidelines, using scripts/cmake/cmake_style.py. Only issues on lines touched
    by the change are reported, so pre-existing style is not flagged.

    Downstream projects can extend the mixed-case command allow-list by pointing
    the CMAKE_STYLE_MIXED_CASE_FILE environment variable at an extra allow-list
    file (same format as scripts/cmake/cmake_style_mixed_case.txt).
    """

    name = "CMakeStyle"
    doc = zephyr_doc_detail_builder("/contribute/style/cmake.html")

    def run(self):
        from importlib.util import find_spec

        if any(find_spec(m) is None for m in ("tree_sitter", "tree_sitter_cmake")):
            self.skip(
                "cmake_style requires tree-sitter; install it with "
                "'pip install tree-sitter tree-sitter-cmake'"
            )

        # Load extensions to the mixed-case command allow-list
        extra_args = []
        if path := os.environ.get("CMAKE_STYLE_MIXED_CASE_FILE", None):
            logging.info(f"Loading extra mixed-case commands from {path}")
            extra_args += ["--mixed-case-file", path]

        self._check_files(
            ZEPHYR_BASE / "scripts" / "cmake" / "cmake_style.py",
            lambda file: file.endswith(".cmake") or Path(file).name == "CMakeLists.txt",
            extra_args=extra_args,
        )


class CodingGuidelines(StyleCheckMixin, ComplianceTest):
    """
    Checks added/modified C files against the subset of the coding guidelines
    that scripts/coding_guidelines/coding_guidelines.py can decide from the
    syntax of a file. Issues on lines touched by the change are reported, as
    are issues elsewhere in the file that the change introduced; issues that
    were there before the change are not.
    """

    name = "CodingGuidelines"
    doc = zephyr_doc_detail_builder("/contribute/coding_guidelines/index.html")

    def run(self):
        from importlib.util import find_spec

        if any(find_spec(m) is None for m in ("tree_sitter", "tree_sitter_c")):
            self.skip(
                "coding_guidelines requires tree-sitter; install it with "
                "'pip install tree-sitter tree-sitter-c'"
            )

        tool = ZEPHYR_BASE / "scripts" / "coding_guidelines" / "coding_guidelines.py"
        renamed = self._renamed_from()
        for file in get_files(filter="d"):
            if file.endswith((".c", ".h")):
                self._check_file(tool, file, renamed.get(file))

    def _extra_args(self, path):
        # The checker options for the file at 'path', as it is named in the tree.
        return ()

    # An issue on a line the change did not touch is still reported when the
    # change made it, as deleting the default label of a switch leaves the issue
    # on the unchanged 'switch' line, and not when the line had it before the
    # change: unchanged lines are mapped back to their place in the file before
    # the change and the issues there compared. A renamed file is compared with
    # the file it was renamed from. An include guard is a property of the
    # header, not of a line, and its issues are compared by message alone.
    GUARD_RULE = "include-guard"

    def _issues(self, tool, path, name, extra_args):
        # The issues 'tool' reports on the file at 'path' as (line, col, rule,
        # message) tuples. 'name' is the file name used in error messages.
        result = subprocess.run(
            [sys.executable, str(tool), *extra_args, str(path)],
            cwd=GIT_TOP,
            capture_output=True,
            text=True,
        )
        if result.returncode not in (0, 1) or result.stderr.strip():
            self.error(
                f"{tool.name} failed on '{name}' (exit {result.returncode}):\n{result.stderr}"
            )
        issues = []
        for line in result.stdout.splitlines():
            m = self._ISSUE_RE.match(line)
            if m:
                issues.append((int(m[1]), int(m[2]), m[3], m[4]))
        return issues

    def _renamed_from(self):
        # The files the change renamed, mapped to their path before the change.
        renamed = {}
        for line in git(
            "diff", "-M", "--name-status", "--diff-filter=R", COMMIT_RANGE
        ).splitlines():
            fields = line.split("\t")
            if len(fields) == 3:
                renamed[fields[2]] = fields[1]
        return renamed

    def _diff_lines(self, file, source):
        # The lines of 'file' the change touched, and a function mapping any
        # other line to its number before the change. 'source' is the path of
        # the file before the change if the change renamed it.
        paths = (source, file) if source else (file,)
        diff = git("diff", "-M", "-U0", "--no-color", COMMIT_RANGE, "--", *paths)
        changed = set()
        ends = []
        if diff.strip():
            for patch in unidiff.PatchSet.from_string(diff):
                for hunk in patch:
                    for line in hunk:
                        if line.is_added and line.target_line_no is not None:
                            changed.add(line.target_line_no)
                    # A pure deletion can introduce an issue on the lines now
                    # around the gap, as in StyleCheckMixin._changed_lines().
                    if hunk.removed:
                        changed.update((hunk.target_start, hunk.target_start + 1))
                    # The last line of the hunk in the new file; for a pure
                    # deletion, the line after which the lines were removed.
                    end = hunk.target_start + max(hunk.target_length, 1) - 1
                    ends.append((end, hunk.source_length - hunk.target_length))
        return changed, lambda line: line + sum(delta for end, delta in ends if end < line)

    def _check_file(self, tool, file, source=None):
        changed, old_line = self._diff_lines(file, source)
        if not changed and source is None:
            # A renamed file is checked even when unchanged: its new name can
            # make rules apply that did not before (a source file renamed to a
            # header, a file moved out of the C library).
            return
        issues = self._issues(tool, Path(GIT_TOP) / file, file, self._extra_args(file))
        if not issues:
            return
        before = collections.Counter()
        base = COMMIT_RANGE.split("..")[0]
        old_path = source or file
        old = subprocess.run(
            ("git", "show", f"{base}:{old_path}"), cwd=GIT_TOP, capture_output=True
        )
        if old.returncode == 0:
            # Checked under its own path, so that its suffix and directory
            # select the rules that applied to it.
            with tempfile.TemporaryDirectory() as tmp:
                path = Path(tmp) / old_path
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(old.stdout)
                old_issues = self._issues(tool, path, old_path, self._extra_args(old_path))
                for lineno, _, rule, message in old_issues:
                    if rule == self.GUARD_RULE:
                        before[(rule, message)] += 1
                    else:
                        before[(lineno, rule, message)] += 1
        for lineno, col, rule, message in issues:
            if rule == self.GUARD_RULE:
                key = (rule, message)
            elif lineno in changed:
                key = None
            else:
                key = (old_line(lineno), rule, message)
            if key is not None and before[key] > 0:
                before[key] -= 1
                continue
            self.fmtd_failure("error", f"{self.name} ({rule})", file, lineno, col=col, desc=message)


class BinaryFiles(ComplianceTest):
    """
    Check that the diff contains no binary files.
    """

    name = "BinaryFiles"
    doc = "No binary files allowed."

    def run(self):
        BINARY_ALLOW_PATHS = ("doc/", "boards/", "samples/", "scripts/dashboard/static/font/")
        # svg files are always detected as binary, see .gitattributes
        BINARY_ALLOW_EXT = (".jpg", ".jpeg", ".png", ".svg", ".webp", ".woff2")

        for stat in git("diff", "--numstat", "--diff-filter=A", COMMIT_RANGE).splitlines():
            added, deleted, fname = stat.split("\t")
            if added == "-" and deleted == "-":
                if fname.startswith(BINARY_ALLOW_PATHS) and fname.endswith(BINARY_ALLOW_EXT):
                    continue
                self.failure(f"Binary file not allowed: {fname}")


class TestMetadataFilename(ComplianceTest):
    """
    Check that no newly added sample or test metadata file uses the legacy
    'sample.yaml' or 'testcase.yaml' name instead of 'tests.yaml'.
    """

    name = "TestMetadataFilename"
    doc = "Sample and test metadata must be stored in a file named tests.yaml."

    def run(self):
        LEGACY_NAMES = ("sample.yaml", "testcase.yaml")

        for file in get_files(filter="A"):
            name = os.path.basename(file)
            if name in LEGACY_NAMES:
                self.failure(
                    f"New file '{file}' uses the legacy metadata filename "
                    f"'{name}'. Sample and test metadata must be stored in a "
                    f"file named 'tests.yaml'. Rename it to "
                    f"'{os.path.join(os.path.dirname(file), 'tests.yaml')}'."
                )


class ImageSize(ComplianceTest):
    """
    Check that any added image is limited in size.
    """

    name = "ImageSize"
    doc = "Check the size of image files."

    def run(self):
        SIZE_LIMIT = 250 << 10
        BOARD_SIZE_LIMIT = 100 << 10

        for file in get_files(filter="dr"):
            full_path = GIT_TOP / file
            mime_type = magic.from_file(os.fspath(full_path), mime=True)

            if not mime_type.startswith("image/"):
                continue

            size = os.path.getsize(full_path)

            limit = SIZE_LIMIT
            if file.startswith("boards/"):
                limit = BOARD_SIZE_LIMIT

            if size > limit:
                self.failure(
                    f"Image file too large: {file} reduce size to less than {limit >> 10}kB.\n"
                    "See https://docs.zephyrproject.org/latest/contribute/documentation/guidelines.html#recommended-image-formats-based-on-content"
                )


class MaintainersFormat(ComplianceTest):
    """
    Check that MAINTAINERS file parses correctly.
    """

    name = "MaintainersFormat"
    doc = "Check that MAINTAINERS file parses correctly."

    def run(self):
        MAINTAINERS_FILES = ["MAINTAINERS.yml", "MAINTAINERS.yaml"]

        for file in MAINTAINERS_FILES:
            if not os.path.exists(file):
                continue

            try:
                Maintainers(file)
            except MaintainersError as ex:
                self.failure(f"Error parsing {file}: {ex}")


class ModulesMaintainers(ComplianceTest):
    """
    Check that all modules have a MAINTAINERS entry.
    """

    name = "ModulesMaintainers"
    doc = "Check that all modules have a MAINTAINERS entry."

    def run(self):
        MAINTAINERS_FILES = ["MAINTAINERS.yml", "MAINTAINERS.yaml"]

        manifest = Manifest.from_file()

        maintainers_file = None
        for file in MAINTAINERS_FILES:
            if os.path.exists(file):
                maintainers_file = file
                break
        if not maintainers_file:
            return

        maintainers = Maintainers(maintainers_file)

        for project in manifest.get_projects([]):
            if not manifest.is_active(project):
                continue

            if isinstance(project, ManifestProject):
                continue

            area = f"West project: {project.name}"
            if area not in maintainers.areas:
                self.failure(f"Missing {maintainers_file} entry for: \"{area}\"")


class ZephyrModuleFile(ComplianceTest):
    """
    Check that no zephyr/module.yml file has been added to the Zephyr repository
    """

    name = "ZephyrModuleFile"
    doc = "Check that no zephyr/module.yml file has been added to the Zephyr repository."

    def run(self):
        module_files = [
            ZEPHYR_BASE / 'zephyr' / 'module.yml',
            ZEPHYR_BASE / 'zephyr' / 'module.yaml',
        ]

        for file in module_files:
            if os.path.exists(file):
                self.failure("A zephyr module file has been added to the Zephyr repository")
                break


class YAMLLint(ComplianceTest):
    """
    YAMLLint
    """

    name = "YAMLLint"
    doc = "Check YAML files with YAMLLint."

    def run(self):
        config_file = ZEPHYR_BASE / ".yamllint"

        for file in get_files(filter="d"):
            if Path(file).suffix not in ['.yaml', '.yml']:
                continue

            yaml_config = config.YamlLintConfig(file=config_file)

            if file.startswith(".github/"):
                # Tweak few rules for workflow files.
                yaml_config.rules["line-length"] = False
                yaml_config.rules["truthy"]["allowed-values"].extend(['on', 'off'])
            elif file == ".codecov.yml":
                yaml_config.rules["truthy"]["allowed-values"].extend(['yes', 'no'])

            with open(file) as fp:
                for p in linter.run(fp, yaml_config):
                    self.fmtd_failure(
                        'warning', f'YAMLLint ({p.rule})', file, p.line, col=p.column, desc=p.desc
                    )


class SphinxLint(ComplianceTest):
    """
    SphinxLint
    """

    name = "SphinxLint"
    doc = "Check Sphinx/reStructuredText files with sphinx-lint."

    # Checkers added/removed to sphinx-lint's default set
    DISABLE_CHECKERS = [
        "horizontal-tab",
        "missing-space-before-default-role",
        "trailing-whitespace",
    ]
    ENABLE_CHECKERS = ["default-role"]

    def run(self):
        for file in get_files():
            if not file.endswith(".rst"):
                continue

            try:
                # sphinx-lint does not expose a public API so interaction is done via CLI
                disable_checkers = ','.join(self.DISABLE_CHECKERS)
                enable_checkers = ','.join(self.ENABLE_CHECKERS)
                subprocess.run(
                    f"sphinx-lint -d {disable_checkers} -e {enable_checkers} {file}",
                    check=True,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.STDOUT,
                    shell=True,
                    cwd=GIT_TOP,
                )

            except subprocess.CalledProcessError as ex:
                for line in ex.output.decode("utf-8").splitlines():
                    match = re.match(r"^(.*):(\d+): (.*)$", line)

                    if match:
                        self.fmtd_failure(
                            "error",
                            "SphinxLint",
                            match.group(1),
                            int(match.group(2)),
                            desc=match.group(3),
                        )


class KeepSorted(ComplianceTest):
    """
    Check for blocks of code or config that should be kept sorted.
    """

    name = "KeepSorted"
    doc = "Check for blocks of code or config that should be kept sorted."

    MARKER = "zephyr-keep-sorted"

    def block_check_sorted(self, block_data, *, regex, strip, fold, icase):
        def _is_continuation(txt: str):
            return txt.startswith((" ", "\t")) or txt.rstrip() == ")"

        if regex is None:
            block_data = textwrap.dedent(block_data)

        lines = block_data.splitlines()
        last = ''

        for idx, line in enumerate(lines):
            if not line.strip():
                # Ignore blank lines
                continue

            if strip is not None:
                line = line.strip(strip)

            if regex:
                # check for regex
                if not re.match(regex, line):
                    continue
            else:
                if _is_continuation(line):
                    continue

                if fold:
                    # Fold back indented lines after the current one
                    for cont in takewhile(_is_continuation, lines[idx + 1 :]):
                        line += cont.strip()

            if icase:
                line = line.casefold()

            if line < last:
                return idx

            last = line

        return -1

    def check_file(self, file, fp):
        block_data = ""
        in_block = False

        start_marker = f"{self.MARKER}-start"
        stop_marker = f"{self.MARKER}-stop"
        regex_marker = r"re\(([^)]+)\)"
        strip_marker = r"strip\(([^)]+)\)"
        nofold_marker = "nofold"
        ignorecase_marker = "ignorecase"
        start_line = 0
        regex = None
        strip = None
        fold = True
        icase = False

        for line_num, line in enumerate(fp.readlines(), start=1):
            if start_marker in line:
                if in_block:
                    desc = f"nested {start_marker}"
                    self.fmtd_failure("error", "KeepSorted", file, line_num, desc=desc)
                in_block = True
                block_data = ""
                start_line = line_num + 1

                # Test for a regex block
                match = re.search(regex_marker, line)
                regex = match.group(1) if match else None

                match = re.search(strip_marker, line)
                strip = match.group(1) if match else None

                fold = nofold_marker not in line
                icase = ignorecase_marker in line
            elif stop_marker in line:
                if not in_block:
                    desc = f"{stop_marker} without {start_marker}"
                    self.fmtd_failure("error", "KeepSorted", file, line_num, desc=desc)
                in_block = False

                idx = self.block_check_sorted(
                    block_data, regex=regex, strip=strip, fold=fold, icase=icase
                )
                if idx >= 0:
                    desc = f"sorted block has out-of-order line at {start_line + idx}"
                    self.fmtd_failure("error", "KeepSorted", file, line_num, desc=desc)
            elif in_block:
                block_data += line

        if in_block:
            self.failure(f"unterminated {start_marker} in {file}")

    def run(self):
        for file in get_files(filter="d"):
            file_path = GIT_TOP / file

            mime_type = magic.from_file(os.fspath(file_path), mime=True)
            if not mime_type.startswith("text/"):
                continue

            # Text in the Zephyr tree is UTF-8. On Windows, the default text
            # encoding depends on the active code page (e.g. GBK), which can
            # break local runs with UnicodeDecodeError.
            with open(file_path, encoding="utf-8", errors="surrogateescape") as fp:
                self.check_file(file, fp)


class Ruff(ComplianceTest):
    """
    Ruff
    """

    name = "Ruff"
    doc = "Check python files with ruff."

    def run(self):
        if (ruff := shutil.which("ruff")) is None:
            raise FileNotFoundError("ruff is not installed")

        files = get_files(filter="d")
        py_files = filter_py(GIT_TOP, files)
        script_files = filter_py(
            GIT_TOP,
            [file for file in git("ls-files").splitlines() if not Path(file).suffix],
        )

        try:
            subprocess.run(
                [ruff, "check", "--output-format=json", ".", *script_files],
                check=True,
                stdout=subprocess.PIPE,
                stderr=subprocess.DEVNULL,
                cwd=GIT_TOP,
            )
        except subprocess.CalledProcessError as ex:
            try:
                output = ex.output.decode("utf-8")
            except UnicodeDecodeError as exc:
                print("Decode error:", exc)
                raise
            try:
                messages = json.loads(output)
            except json.decoder.JSONDecodeError:
                print(
                    "Cannot parse output from ruff check, output is not valid JSON format:\n"
                    f"{output}"
                )
                raise
            for m in messages:
                self.fmtd_failure(
                    "error",
                    f'Python lint error ({m.get("code")}) see {m.get("url")} ',
                    m.get("filename"),
                    line=m.get("location", {}).get("row"),
                    col=m.get("location", {}).get("column"),
                    end_line=m.get("end_location", {}).get("row"),
                    end_col=m.get("end_location", {}).get("column"),
                    desc=m.get("message"),
                )

        for file in [*py_files, *(file for file in files if file.endswith(".pyi"))]:
            try:
                subprocess.run(
                    [ruff, "format", "--force-exclude", "--diff", file],
                    check=True,
                    cwd=GIT_TOP,
                )
            except subprocess.CalledProcessError:
                desc = f"Run 'ruff format {file}'"
                self.fmtd_failure("error", "Python format error", file, desc=desc)


class PythonCompatCheck(ComplianceTest):
    """
    Python Compatibility Check
    """

    name = "PythonCompat"
    doc = "Check that Python files are compatible with Zephyr minimum supported Python version."

    MAX_VERSION = (3, 12)
    MAX_VERSION_STR = f"{MAX_VERSION[0]}.{MAX_VERSION[1]}"

    def run(self):
        py_files = filter_py(GIT_TOP, get_files(filter="d"))
        if not py_files:
            return
        cmd = [
            "vermin",
            "-f",
            "parsable",
            "--violations",
            f"-t={self.MAX_VERSION_STR}",
            "--no-make-paths-absolute",
        ] + py_files
        try:
            result = subprocess.run(cmd, check=False, capture_output=True, cwd=GIT_TOP)
        except Exception as ex:  # noqa: BLE001
            # blind-except + check=False!? FIXME
            self.error(f"Failed to run vermin: {ex}")
        output = result.stdout.decode("utf-8")
        failed = False
        for line in output.splitlines():
            parts = line.split(":")
            if len(parts) < 6:
                continue
            filename, line_number, column, _, py3ver, feature = parts[:6]
            if not line_number:
                # Ignore all file-level messages
                continue

            desc = None
            if py3ver.startswith('!'):
                desc = f"{feature} is known to be incompatible with Python 3."
            elif py3ver.startswith('~'):
                # "no known reason it won't work", just skip
                continue
            else:
                major, minor = map(int, py3ver.split(".")[:2])
                if (major, minor) > self.MAX_VERSION:
                    desc = (
                        f"{feature} requires Python {major}.{minor}, which is higher than "
                        f"Zephyr's minimum supported Python version ({self.MAX_VERSION_STR})."
                    )

            if desc is not None:
                self.fmtd_failure(
                    "error",
                    "PythonCompat",
                    filename,
                    line=int(line_number),
                    col=int(column) if column else None,
                    desc=desc,
                )
                failed = True
        if failed:
            self.failure(
                "Some Python files use features that are not compatible with Python "
                f"{self.MAX_VERSION_STR}."
            )


class DeviceMmioCheck(ComplianceTest):
    """
    Check that drivers use the device MMIO API instead of raw DT_REG_ADDR()
    for register access.

    Only lines added or modified in the current changeset are checked, so
    pre-existing violations do not block unrelated changes to the same file.

    Drivers that cast DT_INST_REG_ADDR() or DT_REG_ADDR() to a pointer and
    store it directly will fail on systems with an MMU, where physical
    addresses must be mapped before access.
    """

    name = "DeviceMmioCheck"
    doc = zephyr_doc_detail_builder("/hardware/peripherals/index.html")

    # Pattern: cast DT_[INST_]REG_ADDR[_BY_NAME] to a pointer type,
    # e.g. (struct foo_regs *)DT_INST_REG_ADDR(n)
    RAW_REG_ADDR_RE = re.compile(r'\([^)]*\*\s*\)\s*DT_(INST_)?REG_ADDR(_BY_NAME)?\b')

    MMIO_API_RE = re.compile(
        r'DEVICE_MMIO_ROM\b|DEVICE_MMIO_MAP\b|DEVICE_MMIO_NAMED|'
        r'DEVICE_MMIO_TOPLEVEL\b|device_map\s*\('
    )

    # Parses unified diff hunk headers: @@ -old,count +new,count @@
    HUNK_RE = re.compile(r'^@@ -\d+(?:,\d+)? \+(\d+)(?:,(\d+))? @@')

    @staticmethod
    def _added_lines(fname):
        """Return the set of line numbers that were added in COMMIT_RANGE."""
        added = set()
        diff_output = git('diff', '-U0', '--no-ext-diff', COMMIT_RANGE, '--', fname)
        for line in diff_output.splitlines():
            m = DeviceMmioCheck.HUNK_RE.match(line)
            if m:
                start = int(m.group(1))
                count = int(m.group(2)) if m.group(2) is not None else 1
                added.update(range(start, start + count))
        return added

    def run(self):
        self.skip(
            "Check disabled pending documentation and community discussion. "
            "See https://github.com/zephyrproject-rtos/zephyr/issues/106966"
        )

        for fname in get_files(filter='d'):
            if not fname.startswith('drivers/') or not fname.endswith(('.c', '.h')):
                continue

            added = self._added_lines(fname)
            if not added:
                continue

            path = GIT_TOP / fname
            raw_match_line = None
            has_mmio_api = False

            with open(path, encoding='utf-8', errors='ignore') as f:
                for line_no, line in enumerate(f, start=1):
                    if self.MMIO_API_RE.search(line):
                        has_mmio_api = True
                        break
                    if (
                        raw_match_line is None
                        and line_no in added
                        and self.RAW_REG_ADDR_RE.search(line)
                    ):
                        raw_match_line = line_no

            if raw_match_line is not None and not has_mmio_api:
                self.fmtd_failure(
                    'warning',
                    'DeviceMmioCheck',
                    fname,
                    line=raw_match_line,
                    desc=(
                        "Driver casts DT_REG_ADDR() to a pointer without "
                        "using the device MMIO API. On systems with an MMU, "
                        "physical addresses must be mapped before access. "
                        "Use DEVICE_MMIO_ROM / DEVICE_MMIO_MAP instead of "
                        "storing raw DT_REG_ADDR() in the config struct."
                    ),
                )


def added_lines(fname):
    """Return the set of line numbers that were added in COMMIT_RANGE.

    Parses ``git diff -U0`` hunk headers to determine which lines are new.
    Useful for compliance checks that should only flag newly introduced code.
    """
    hunk_re = re.compile(r'^@@ -\d+(?:,\d+)? \+(\d+)(?:,(\d+))? @@')
    added = set()
    diff_output = git('diff', '-U0', '--no-ext-diff', COMMIT_RANGE, '--', fname)
    for line in diff_output.splitlines():
        m = hunk_re.match(line)
        if m:
            start = int(m.group(1))
            count = int(m.group(2)) if m.group(2) is not None else 1
            added.update(range(start, start + count))
    return added


@dataclass(frozen=True)
class FirstStructMemberRule:
    member_re: re.Pattern
    desc: str
    file_re: re.Pattern


@dataclass
class _PreprocessorConditionalFrame:
    entry_states: set[bool]
    branch_states: list[set[bool]] = field(default_factory=list)
    saw_else: bool = False


def first_struct_member_type_re(type_name: str, *, allow_const: bool = True) -> re.Pattern:
    const_prefix = r'(?:const\s+)?' if allow_const else ''
    return re.compile(rf'^\s*{const_prefix}{re.escape(type_name)}\s+\w+\s*;')


class FirstStructMemberCheck(ComplianceTest):
    """
    Check that selected struct members are introduced only in first position.

    The rules are intentionally data-driven so additional first-member
    requirements can be added by appending to RULES.
    """

    name = "FirstStructMemberCheck"
    doc = zephyr_doc_detail_builder("/hardware/peripherals/index.html")

    PP_CONDITIONAL_RE = re.compile(r'^\s*#\s*(if|ifdef|ifndef|elif|else|endif)\b')
    STRUCT_START_RE = re.compile(r'\b(?:typedef\s+)?struct\b[^{;]*\{')
    STRUCT_ATTRIBUTE_RE = re.compile(r'^\s*__\w+(?:\s*\([^)]*\))?\s*$')

    RULES = (
        FirstStructMemberRule(
            member_re=re.compile(r'^\s*DEVICE_MMIO_(ROM|RAM)\s*;'),
            desc="DEVICE_MMIO_ROM and DEVICE_MMIO_RAM must be the first member of their struct.",
            file_re=re.compile(r'^drivers/.*\.(c|h)$'),
        ),
        FirstStructMemberRule(
            member_re=first_struct_member_type_re('struct gpio_driver_config'),
            desc="struct gpio_driver_config must be the first member of its struct.",
            file_re=re.compile(r'^drivers/gpio/.*\.(c|h)$'),
        ),
        FirstStructMemberRule(
            member_re=first_struct_member_type_re('struct gpio_driver_data'),
            desc="struct gpio_driver_data must be the first member of its struct.",
            file_re=re.compile(r'^drivers/gpio/.*\.(c|h)$'),
        ),
        FirstStructMemberRule(
            member_re=first_struct_member_type_re('struct counter_config_info'),
            desc="struct counter_config_info must be the first member of its struct.",
            file_re=re.compile(r'^drivers/counter/.*\.(c|h)$'),
        ),
        FirstStructMemberRule(
            member_re=first_struct_member_type_re('struct dma_context'),
            desc="struct dma_context must be the first member of its struct.",
            file_re=re.compile(r'^drivers/dma/.*\.(c|h)$'),
        ),
    )

    @staticmethod
    def _strip_comments(line, in_block_comment):
        """Strip C comments from a single line."""
        out = []
        idx = 0

        while idx < len(line):
            if in_block_comment:
                end = line.find('*/', idx)
                if end == -1:
                    return ''.join(out), True
                idx = end + 2
                in_block_comment = False
                continue

            if line.startswith('/*', idx):
                in_block_comment = True
                idx += 2
                continue

            out.append(line[idx])
            idx += 1

        return ''.join(out), in_block_comment

    @classmethod
    def _is_ignorable_struct_line(cls, line):
        stripped = line.strip()
        return (
            not stripped
            or stripped.startswith('#')
            or stripped.startswith('}')
            or cls.STRUCT_ATTRIBUTE_RE.fullmatch(stripped) is not None
        )

    @classmethod
    def _handle_preprocessor_line(cls, line, context):
        match = cls.PP_CONDITIONAL_RE.match(line)
        if not match:
            return False

        directive = match.group(1)
        pp_stack = context['pp_stack']

        if directive in ('if', 'ifdef', 'ifndef'):
            pp_stack.append(_PreprocessorConditionalFrame(set(context['states'])))
            return True

        if not pp_stack:
            return True

        frame = pp_stack[-1]

        if directive == 'elif':
            frame.branch_states.append(set(context['states']))
            context['states'] = set(frame.entry_states)
        elif directive == 'else':
            frame.branch_states.append(set(context['states']))
            frame.saw_else = True
            context['states'] = set(frame.entry_states)
        elif directive == 'endif':
            frame = pp_stack.pop()
            merged_states = set(context['states'])
            for branch_states in frame.branch_states:
                merged_states.update(branch_states)
            if not frame.saw_else:
                merged_states.update(frame.entry_states)
            context['states'] = merged_states

        return True

    @classmethod
    def _process_struct_line(cls, line, line_no, added, context, violations):
        if cls._handle_preprocessor_line(line, context):
            return

        if cls._is_ignorable_struct_line(line):
            return

        matched = [rule for rule in context['rules'] if rule.member_re.match(line)]
        if matched:
            if line_no in added and any(context['states']):
                for rule in matched:
                    violations.append((line_no, rule))
            context['states'] = {True}
            return

        context['states'] = {True}

    @classmethod
    def _find_first_member_violations(cls, lines, added, rules):
        """Return added first-member violations for the provided rules."""
        violations = []
        struct_stack = []
        brace_depth = 0
        in_block_comment = False

        for line_no, raw_line in enumerate(lines, start=1):
            line, in_block_comment = cls._strip_comments(raw_line, in_block_comment)
            current_depth = brace_depth

            if struct_stack and current_depth == struct_stack[-1]['body_depth']:
                cls._process_struct_line(line, line_no, added, struct_stack[-1], violations)

            for match in cls.STRUCT_START_RE.finditer(line):
                brace_pos = line.find('{', match.start(), match.end())
                if brace_pos == -1:
                    continue

                body_depth = (
                    current_depth
                    + line[: brace_pos + 1].count('{')
                    - line[: brace_pos + 1].count('}')
                )
                context = {
                    'body_depth': body_depth,
                    'states': {False},
                    'pp_stack': [],
                    'rules': rules,
                }
                struct_stack.append(context)
                cls._process_struct_line(line[brace_pos + 1 :], line_no, added, context, violations)

            brace_depth = current_depth + line.count('{') - line.count('}')
            while struct_stack and brace_depth < struct_stack[-1]['body_depth']:
                struct_stack.pop()

        return violations

    @classmethod
    def _rules_for_file(cls, fname):
        return [rule for rule in cls.RULES if rule.file_re.match(fname)]

    def run(self):
        for fname in get_files(filter='d'):
            rules = self._rules_for_file(fname)
            if not rules:
                continue

            added = added_lines(fname)
            if not added:
                continue

            path = GIT_TOP / fname
            with open(path, encoding='utf-8', errors='ignore') as f:
                lines = list(f)

            for line_no, rule in self._find_first_member_violations(lines, added, rules):
                self.fmtd_failure(
                    "error",
                    'FirstStructMemberCheck',
                    fname,
                    line=line_no,
                    desc=rule.desc,
                )


class MmuRegionsCheck(ComplianceTest):
    """
    Check that mmu_regions.c files do not add new static MMU region entries.

    Only lines added in the current changeset are checked, so pre-existing
    entries do not block unrelated changes to the same file.

    Device MMIO regions should use the device MMIO API (DEVICE_MMIO_ROM /
    DEVICE_MMIO_MAP). Memory regions (DRAM, SRAM) should use the
    zephyr,memory-attr devicetree property instead of static mmu_regions.c
    entries.

    On arm64 the GIC register banks are mapped by the arch core (see
    arch/arm64/core/mmu.c), so GIC entries there are redundant and are
    flagged as well. The GICv3 ITS is a separate node, but it is mapped by
    its own driver through the device MMIO API, so ITS entries are redundant
    too. On aarch32 the GIC still has to be mapped in mmu_regions.c, so GIC
    entries are left untouched there.
    """

    name = "MmuRegionsCheck"
    doc = zephyr_doc_detail_builder("/hardware/peripherals/index.html")

    COMPAT_FOREACH_RE = re.compile(r'MMU_REGION_DT_COMPAT_FOREACH_FLAT_ENTRY\s*\(')
    FLAT_ENTRY_RE = re.compile(r'MMU_REGION_FLAT_ENTRY\s*\(')
    GIC_RE = re.compile(
        r'"(?:[Gg][Ii][Cc][^"]*|[Ii][Tt][Ss])|'
        r'DT_NODELABEL\s*\(\s*(?:gic(?:\b|_)|its\b)|'
        r'arm_gic|gic[-_]v3[-_]its'
    )
    DEVICE_ATTR_RE = re.compile(r'MT_DEVICE|DEVICE_ATTR')
    # arm64 maps the GIC in the arch core; aarch32 still needs it in the SoC.
    ARM64_MMU_INCLUDE_RE = re.compile(r'arch/arm64/arm_mmu\.h')

    DESC_COMPAT_ENTRY = (
        "Driver compat MMU region entry. Use the device MMIO API "
        "(DEVICE_MMIO_ROM / DEVICE_MMIO_MAP) instead of mapping "
        "driver peripherals through mmu_regions.c."
    )
    DESC_DEVICE_ENTRY = (
        "Non-GIC device MMU region entry. Drivers should use the "
        "device MMIO API (DEVICE_MMIO_ROM / DEVICE_MMIO_MAP) instead "
        "of static MMU region entries. If this is SoC infrastructure "
        "without a struct device (e.g. clock control, IOMUXC), "
        "document the reason in a comment."
    )
    DESC_MEMORY_ENTRY = (
        "Non-GIC memory MMU region entry. Use the zephyr,memory-attr "
        "devicetree property to describe memory regions instead of "
        "static mmu_regions.c entries."
    )
    DESC_GIC_ENTRY = (
        "Redundant GIC/ITS MMU region entry. On arm64 the GIC register banks "
        "are mapped automatically by the arch core (arch/arm64/core/mmu.c), "
        "and GICv3 ITS nodes are mapped by their own driver through the "
        "device MMIO API, so this entry is no longer needed and should be "
        "removed."
    )

    @staticmethod
    def _extract_entry(text, start):
        """Extract the full macro invocation starting at 'start'."""
        depth = 0
        for i in range(start, len(text)):
            if text[i] == '(':
                depth += 1
            elif text[i] == ')':
                depth -= 1
                if depth == 0:
                    return text[start : i + 1]
        return text[start:]

    def _report(self, fname, text, match, desc):
        """Emit a formatted failure for a match in text."""
        line_no = text[: match.start()].count('\n') + 1
        self.fmtd_failure('warning', 'MmuRegionsCheck', fname, line=line_no, desc=desc)

    def _check_file(self, fname, text, added_set):
        """Check a single mmu_regions file for redundant entries on added lines."""
        # On arm64 the GIC is mapped by the arch core, so GIC entries are
        # redundant there. aarch32 still maps it in the SoC, so leave those.
        gic_mapped_by_arch = bool(self.ARM64_MMU_INCLUDE_RE.search(text))

        for m in self.COMPAT_FOREACH_RE.finditer(text):
            line_no = text[: m.start()].count('\n') + 1
            if line_no in added_set:
                self._report(fname, text, m, self.DESC_COMPAT_ENTRY)

        for m in self.FLAT_ENTRY_RE.finditer(text):
            entry = self._extract_entry(text, m.start())
            line_no = text[: m.start()].count('\n') + 1
            if line_no not in added_set:
                continue
            if self.GIC_RE.search(entry):
                if gic_mapped_by_arch:
                    self._report(fname, text, m, self.DESC_GIC_ENTRY)
                continue
            if self.DEVICE_ATTR_RE.search(entry):
                self._report(fname, text, m, self.DESC_DEVICE_ENTRY)
            else:
                self._report(fname, text, m, self.DESC_MEMORY_ENTRY)

    def run(self):
        for fname in get_files(filter='d'):
            if not (fname.endswith('mmu_regions.c') or fname.endswith('arm_mmu_regions.c')):
                continue

            added_set = added_lines(fname)
            if not added_set:
                continue

            path = GIT_TOP / fname
            text = path.read_text(encoding='utf-8', errors='ignore')
            self._check_file(fname, text, added_set)


class TextEncoding(ComplianceTest):
    """
    Check that any text file is encoded in ascii or utf-8.
    """

    name = "TextEncoding"
    doc = "Check the encoding of text files."

    ALLOWED_CHARSETS = ["us-ascii", "utf-8"]

    def run(self):
        m = magic.Magic(mime=True, mime_encoding=True)

        for file in get_files(filter="d"):
            full_path = GIT_TOP / file
            mime_type = m.from_file(os.fspath(full_path))

            if not mime_type.startswith("text/"):
                continue

            # format is "text/<type>; charset=<charset>"
            if mime_type.rsplit('=')[-1] not in self.ALLOWED_CHARSETS:
                desc = f"Text file with unsupported encoding: {file} has mime type {mime_type}"
                self.fmtd_failure("error", "TextEncoding", file, desc=desc)


class DeviceAPICheck(ComplianceTest):
    """
    Checks that driver API structs use the DEVICE_API() macro instead of
    being declared as plain variables, so they are placed into iterable
    sections.
    """

    name = "DeviceAPI"
    doc = zephyr_doc_detail_builder("/kernel/drivers/index.html#subsystems-and-api-structures")

    # Matches variable definitions like:
    #   static const struct foo_driver_api my_api = {
    #   const struct foo_driver_api my_api = {
    DEVICE_API_DEF_RE = re.compile(
        r"[^*/{]*\bstruct\s+(\w+_driver_api)\s+(\w+)\s*=",
    )

    def run(self):
        for fname in get_files(filter="d"):
            if not fname.endswith(".c"):
                continue
            if not fname.startswith("drivers/"):
                continue

            with open(GIT_TOP / fname, encoding="utf-8") as f:
                for line_no, line in enumerate(f, start=1):
                    match = self.DEVICE_API_DEF_RE.match(line)

                    # Ignore emulation driver backends
                    if match and "emul" not in match.group(1):
                        self.fmtd_failure(
                            "error",
                            "DEVICE_API",
                            fname,
                            line=line_no,
                            desc=f"Use DEVICE_API() to define '{match.group(2)}' "
                            f"(type: {match.group(1)}) so it is placed in an iterable section.",
                        )


class DevicetreeClassCheck(ComplianceTest):
    """
    Checks that the device classes that devicetree bindings declare with
    the "class" key are device API classes, declared as "__subsystem struct
    <class>_driver_api".
    """

    name = "DevicetreeClasses"
    doc = zephyr_doc_detail_builder("/build/dts/bindings-syntax.html#class")

    BINDINGS_DIR = "dts/bindings/"
    TEST_BINDINGS_DIR = "dts/bindings/test/"

    @staticmethod
    def api_classes():
        """
        Returns the device API classes: the "__subsystem struct
        <class>_driver_api" declarations that the build collects into its
        list of device classes, in the headers of the repository and, for a
        repository other than Zephyr, under include/ of Zephyr.
        """
        from glob import glob

        sys.path.insert(0, os.fspath(ZEPHYR_BASE / "scripts" / "build"))
        import parse_syscalls

        found = git("grep", "-l", "__subsystem", "--", "*.h", cwd=GIT_TOP, ignore_non_zero=True)
        headers = [GIT_TOP / fname for fname in found.splitlines()]
        if not ZEPHYR_BASE.samefile(GIT_TOP):
            headers += glob(f"{os.fspath(ZEPHYR_BASE / 'include')}/**/*.h", recursive=True)

        structs = []
        for fname in headers:
            with open(fname, encoding="utf-8", errors="replace") as f:
                parse_syscalls.tagged_struct_update(structs, "__subsystem", f.read())
        suffix = "_driver_api"
        return {name[: -len(suffix)] for name in structs if name.endswith(suffix)}

    def run(self):
        bindings = [
            fname
            for fname in get_files(filter="d")
            if fname.endswith(".yaml")
            and self.BINDINGS_DIR in fname
            and self.TEST_BINDINGS_DIR not in fname
        ]
        if not bindings:
            self.skip("no changes to devicetree bindings were made")

        api_classes = self.api_classes()
        for fname in bindings:
            try:
                with open(GIT_TOP / fname, encoding="utf-8") as f:
                    binding = yaml.load(f, Loader=SafeLoader)
            except yaml.YAMLError:
                # Reported by the DevicetreeBindings check.
                continue

            # A binding declares classes for its nodes and, in its child
            # bindings, for their child nodes.
            while isinstance(binding, dict):
                classes = binding.get("class") or []
                for cls in [classes] if isinstance(classes, str) else classes:
                    ident = str(cls).replace("-", "_")
                    if ident not in api_classes:
                        self.fmtd_failure(
                            "error",
                            "DevicetreeClasses",
                            fname,
                            desc=f"unknown device class '{cls}': no '__subsystem "
                            f"struct {ident}_driver_api' declaration exists.",
                        )
                binding = binding.get("child-binding")


def init_logs(cli_arg):
    # Initializes logging

    global logger

    level = os.environ.get('LOG_LEVEL', "WARN")

    console = logging.StreamHandler()
    console.setFormatter(logging.Formatter('%(levelname)-8s: %(message)s'))

    logger = logging.getLogger('')
    logger.addHandler(console)
    logger.setLevel(cli_arg or level)

    logger.info("Log init completed, level=%s", logging.getLevelName(logger.getEffectiveLevel()))


def inheritors(klass):
    subclasses = set()
    work = [klass]
    while work:
        parent = work.pop()
        for child in parent.__subclasses__():
            if child not in subclasses:
                subclasses.add(child)
                work.append(child)
    return subclasses


def annotate(res, doc=None):
    """
    https://docs.github.com/en/actions/using-workflows/workflow-commands-for-github-actions#about-workflow-commands
    """

    def _esc(msg: str) -> str:
        return msg.replace('%', '%25').replace('\n', '%0A').replace('\r', '%0D')

    msg = _esc(res.message)
    if doc:
        msg += '%0A' + _esc(doc)

    notice = (
        f'::{res.severity} file={res.file}'
        + (f',line={res.line}' if res.line else '')
        + (f',col={res.col}' if res.col else '')
        + (f',endLine={res.end_line}' if res.end_line else '')
        + (f',endColumn={res.end_col}' if res.end_col else '')
        + f',title={res.title}::{msg}'
    )
    print(notice)


# GitHub rejects a job summary over 1 MiB. Leave room for the overview table.
SUMMARY_MAX_BYTES = 900 * 1024
SUMMARY_MAX_CASE_BYTES = 64 * 1024


def _md_cell(text):
    # Escapes 'text' for use in one cell of a Markdown table.
    text = html.escape(str(text), quote=False).replace('|', '\\|')
    return '<br>'.join(line.strip() for line in text.strip().splitlines())


def _md_code_block(text):
    # Returns 'text' as a fenced code block, with a fence longer than any run of
    # backticks within it.
    runs = re.findall(r'`+', text)
    fence = '`' * max(3, max((len(run) for run in runs), default=0) + 1)
    return f'{fence}text\n{text}\n{fence}\n'


def _truncate(text, max_bytes):
    data = text.encode('utf-8')
    if len(data) <= max_bytes:
        return text
    return data[:max_bytes].decode('utf-8', errors='ignore') + '\n[...truncated]'


def _case_details(case, fmtd_failures, doc):
    # Returns the Markdown details of the failures and warnings of 'case',
    # within SUMMARY_MAX_CASE_BYTES. Rows and text are cut before they are put
    # in Markdown, so that no table or code block is left unterminated.
    out = []
    used = 0

    def add(text):
        nonlocal used
        out.append(text)
        used += len(text.encode('utf-8'))

    if doc:
        add(f'{doc}\n\n')

    if fmtd_failures:
        add('| Severity | Location | Issue |\n| --- | --- | --- |\n')
        for i, f in enumerate(fmtd_failures):
            loc = f.file + (f':{f.line}' if f.line else '') + (f':{f.col}' if f.col else '')
            issue = f'**{_md_cell(f.title)}**' + (f'<br>{_md_cell(f.desc)}' if f.desc else '')
            row = f'| {f.severity} | `{_md_cell(loc)}` | {issue} |\n'
            if used + len(row.encode('utf-8')) > SUMMARY_MAX_CASE_BYTES:
                add(f'\n{len(fmtd_failures) - i} more issue(s) left out, see the log of the job.\n')
                break
            add(row)
        add('\n')

    # Results reported with failure() and error() carry free-form text.
    fmtd_texts = {f.text.strip() for f in fmtd_failures}
    texts = [
        res.text.strip() for res in case.result if res.text and res.text.strip() not in fmtd_texts
    ]
    if texts:
        text = _truncate('\n\n'.join(texts), max(0, SUMMARY_MAX_CASE_BYTES - used))
        add(_md_code_block(text))

    return ''.join(out)


def write_summary(path, suite, fmtd_failures_by_name, name2doc):
    """
    Appends a Markdown summary of the results in 'suite' to 'path', in the
    format of a GitHub Actions job summary.
    """
    rows = []
    details = []
    counts = {'failed': 0, 'warning': 0}

    for case in suite:
        fmtd_failures = fmtd_failures_by_name.get(case.name, [])
        if not case.result:
            status = 'passed'
        elif case.is_skipped:
            status = 'skipped'
        elif any(res.type in ('error', 'failure') for res in case.result):
            status = 'failed'
        else:
            status = 'warning'

        if status in counts:
            counts[status] += 1
            n_issues = len(fmtd_failures) or len(case.result)
            rows.append((status, case.name, n_issues))
            details.append(
                (
                    status != 'failed',
                    case.name,
                    f'<details{" open" if status == "failed" else ""}>\n'
                    f'<summary><b>{html.escape(case.name)}</b> ({status}, {n_issues} issue(s))'
                    '</summary>\n\n'
                    f'{_case_details(case, fmtd_failures, name2doc.get(case.name))}\n'
                    '</details>\n\n',
                )
            )
        else:
            rows.append((status, case.name, None))

    icon = {
        'passed': ':white_check_mark:',
        'skipped': ':fast_forward:',
        'failed': ':x:',
        'warning': ':warning:',
    }

    out = ['## Compliance checks\n\n']
    if counts['failed']:
        out.append(f'**{counts["failed"]} check(s) failed.**')
    else:
        out.append('**All checks passed.**')
    if counts['warning']:
        out.append(f' {counts["warning"]} check(s) reported warnings.')
    out.append(
        '\n\nRun the checks locally with `./scripts/ci/check_compliance.py -c <base>..HEAD`.\n\n'
    )

    # Failed checks first, then warnings, then the rest.
    order = {'failed': 0, 'warning': 1, 'skipped': 2, 'passed': 3}
    out.append('| | Check | Result | Issues |\n| --- | --- | --- | --- |\n')
    for status, name, n_issues in sorted(rows, key=lambda r: (order[r[0]], r[1])):
        out.append(f'| {icon[status]} | {name} | {status} | {n_issues if n_issues else ""} |\n')
    out.append('\n')

    used = len(''.join(out).encode('utf-8'))
    for _, _, detail in sorted(details, key=lambda d: d[:2]):
        size = len(detail.encode('utf-8'))
        if used + size > SUMMARY_MAX_BYTES:
            out.append(
                'Details of the remaining checks were left out to stay within the '
                'size limit of the summary. See the log of the job.\n'
            )
            break
        out.append(detail)
        used += size

    with open(path, 'a', encoding='utf-8') as f:
        f.write(''.join(out))


def resolve_path_hint(hint):
    if hint == "<zephyr-base>":
        return ZEPHYR_BASE
    elif hint == "<git-top>":
        return GIT_TOP
    else:
        return hint


def _run_test(testcase):
    # Runs a single compliance test. Returns the test instance, whose 'case'
    # and 'fmtd_failures' attributes hold the results.
    test = testcase()
    try:
        if test.needs_commits and COMMIT_RANGE == EMPTY_TREE:
            test.skip("No commits to check with --all-files")
        test.run()
    except EndTest:
        pass
    except KeyboardInterrupt:
        # Let Ctrl-C (SIGINT) abort the whole run instead of being turned into
        # a failure for the current check.
        raise
    except BaseException:  # noqa: BLE001
        # Even ruff >= 0.16 cannot understand: test.failure({traceback})
        test.failure(f"An exception occurred in {test.name}:\n{traceback.format_exc()}")
    return test


def _run_tests_sequential(testcases):
    # Runs 'testcases' one after the other. Returns a list of
    # (testcase, case, fmtd_failures) tuples.
    results = []
    for testcase in testcases:
        print(f"Running {testcase.name:30} tests in {resolve_path_hint(testcase.path_hint)} ...")
        test = _run_test(testcase)
        results.append((testcase, test.case, test.fmtd_failures))
    return results


def _init_worker(git_top, commit_range, loglevel):
    # Recreates the global state set up by _main(): 'spawn' and 'forkserver'
    # workers do not inherit it, and with 'fork' the inherited logging handler
    # must be dropped so that init_logs() does not duplicate log output.
    global GIT_TOP, COMMIT_RANGE
    GIT_TOP = git_top
    COMMIT_RANGE = commit_range

    # Ctrl-C is dealt with by the parent process, which terminates the pool.
    signal.signal(signal.SIGINT, signal.SIG_IGN)

    root_logger = logging.getLogger('')
    # Iterate over a copy: removeHandler() mutates root_logger.handlers.
    for handler in root_logger.handlers[:]:
        root_logger.removeHandler(handler)
    init_logs(loglevel)


def _run_test_in_worker(name):
    # Runs the compliance test named 'name', capturing its stdout/stderr so
    # that concurrently running checks do not interleave their output. The
    # results are returned in picklable form: junitparser's TestCase wraps an
    # XML element, so it crosses the process boundary as XML.
    testcase = next(tc for tc in inheritors(ComplianceTest) if tc.name == name)

    # Redirect the file descriptors themselves, not just sys.stdout/sys.stderr,
    # so that output written directly to them by child processes is captured.
    with tempfile.TemporaryFile(mode='w+', encoding='utf-8', errors='backslashreplace') as capture:
        sys.stdout.flush()
        sys.stderr.flush()
        stdout_fd = os.dup(1)
        stderr_fd = os.dup(2)
        os.dup2(capture.fileno(), 1)
        os.dup2(capture.fileno(), 2)
        try:
            test = _run_test(testcase)
        finally:
            sys.stdout.flush()
            sys.stderr.flush()
            os.dup2(stdout_fd, 1)
            os.dup2(stderr_fd, 2)
            os.close(stdout_fd)
            os.close(stderr_fd)
        capture.seek(0)
        output = capture.read()

    return {
        'name': name,
        'case_xml': test.case.tostring(),
        'fmtd_failures': [
            {
                'severity': f.severity,
                'title': f.title,
                'file': f.file,
                'line': f.line,
                'col': f.col,
                'desc': f.desc,
                'end_line': f.end_line,
                'end_col': f.end_col,
            }
            for f in test.fmtd_failures
        ],
        'output': output,
    }


def _run_tests_parallel(testcases, jobs, loglevel):
    # Runs 'testcases' in a pool of 'jobs' worker processes (one per CPU if
    # 'jobs' is 0). Returns the same tuples as _run_tests_sequential().
    jobs = jobs or os.cpu_count() or 1
    jobs = min(jobs, len(testcases)) or 1
    if jobs == 1:
        return _run_tests_sequential(testcases)

    # Start the slowest checks first so that they are not left running alone at
    # the end. The Kconfig-based checks each parse a full Kconfig tree.
    testcases = sorted(testcases, key=lambda tc: (not issubclass(tc, KconfigCheck), tc.name))
    by_name = {tc.name: tc for tc in testcases}

    print(f"Running {len(testcases)} checks using {jobs} parallel workers")

    # Ignore SIGINT while the workers are being started, so that they inherit
    # SIG_IGN with the 'fork' start method too and Ctrl-C is left for this
    # process to act on.
    sigint = signal.signal(signal.SIGINT, signal.SIG_IGN)
    try:
        pool = multiprocessing.Pool(
            processes=jobs,
            initializer=_init_worker,
            initargs=(GIT_TOP, COMMIT_RANGE, loglevel),
        )
    finally:
        signal.signal(signal.SIGINT, sigint)

    results = {}
    try:
        for res in pool.imap_unordered(_run_test_in_worker, [tc.name for tc in testcases]):
            testcase = by_name[res['name']]
            print(f"Completed {testcase.name:30} tests in {resolve_path_hint(testcase.path_hint)}")

            if res['output']:
                print(res['output'], end='' if res['output'].endswith('\n') else '\n')

            case = TestCase.fromstring(res['case_xml'])
            fmtd_failures = [FmtdFailure(**f) for f in res['fmtd_failures']]
            results[testcase.name] = (testcase, case, fmtd_failures)
        pool.close()
    except BaseException:
        # On Ctrl-C (or any other error), kill the workers straight away
        # instead of waiting for the checks that are still running.
        pool.terminate()
        raise
    finally:
        pool.join()

    # Return results in submission order, so that annotations and the JUnit
    # output are deterministic.
    return [results[tc.name] for tc in testcases]


def parse_args(argv):
    default_range = 'HEAD~1..HEAD'
    parser = argparse.ArgumentParser(
        description="Check for coding style and documentation warnings.", allow_abbrev=False
    )
    group = parser.add_mutually_exclusive_group()
    group.add_argument(
        '-c',
        '--commits',
        default=default_range,
        help=f'''Commit range in the form: a..[b], default is
                        {default_range}''',
    )
    group.add_argument(
        '--all-commits',
        action='store_const',
        dest='commits',
        const=f'{EMPTY_TREE}..HEAD',
        help="""The full history commit range. Useful for testing purposes.
                WARNING: Should not be set for checks that perform per-commit actions, such as
                GitDiffCheck/GitLint.""",
    )
    group.add_argument(
        '--all-files',
        action='store_const',
        dest='commits',
        const=EMPTY_TREE,
        help="""Check all tracked files in the working tree, including uncommitted changes,
                by comparing them against the empty tree. Checks that need commits, such as
                GitDiffCheck/GitLint, are skipped. Useful for testing purposes.""",
    )
    parser.add_argument(
        '-o',
        '--output',
        default="compliance.xml",
        help='''Name of outfile in JUnit format,
                        default is ./compliance.xml''',
    )
    parser.add_argument(
        '-n',
        '--no-case-output',
        action="store_true",
        help="Do not store the individual test case output.",
    )
    parser.add_argument('-l', '--list', action="store_true", help="List all checks and exit")
    parser.add_argument(
        "-v",
        "--loglevel",
        choices=['DEBUG', 'INFO', 'WARNING', 'ERROR', 'CRITICAL'],
        help="python logging level",
    )
    parser.add_argument(
        '-m',
        '--module',
        action="append",
        default=[],
        help="Checks to run. All checks by default. (case insensitive)",
    )
    parser.add_argument(
        '-e',
        '--exclude-module',
        action="append",
        default=[],
        help="Do not run the specified checks (case insensitive)",
    )
    parser.add_argument(
        '-j',
        '--previous-run',
        default=None,
        help='''Pre-load JUnit results in XML format
                        from a previous run and combine with new results.''',
    )
    parser.add_argument(
        '--annotate', action="store_true", help="Print GitHub Actions-compatible annotations."
    )
    parser.add_argument(
        '--summary',
        metavar='FILE',
        help='''Append a Markdown summary of the failures and warnings to FILE,
                for example $GITHUB_STEP_SUMMARY in GitHub Actions.''',
    )
    parser.add_argument(
        '-p',
        '--parallel',
        nargs='?',
        type=int,
        const=0,
        default=0,
        metavar='N',
        help='''Run the checks in parallel, using N worker processes (one per
                CPU if N is 0 or omitted, which is the default). Pass 1 to run
                the checks sequentially.''',
    )

    args = parser.parse_args(argv)

    if args.parallel < 0:
        parser.error("argument -p/--parallel: N must be >= 0")

    return args


def _main(args):
    # The "real" main(), which is wrapped to catch exceptions and report them
    # to GitHub. Returns the number of test failures.

    # The absolute path of the top-level git directory. Initialize it here so
    # that issues running Git can be reported to GitHub.
    global GIT_TOP
    GIT_TOP = Path(git("rev-parse", "--show-toplevel"))

    # The commit range passed in --commit, e.g. "HEAD~3"
    global COMMIT_RANGE
    COMMIT_RANGE = args.commits

    init_logs(args.loglevel)

    logger.info(f'Running tests on commit range {COMMIT_RANGE}')

    if args.list:
        for testcase in sorted(inheritors(ComplianceTest), key=lambda x: x.name):
            print(testcase.name)
        return 0

    # Load saved test results from an earlier run, if requested
    if args.previous_run:
        if not os.path.exists(args.previous_run):
            # This probably means that an earlier pass had an internal error
            # (the script is currently run multiple times by the ci-pipelines
            # repo). Since that earlier pass might've posted an error to
            # GitHub, avoid generating a GitHub comment here, by avoiding
            # sys.exit() (which gets caught in main()).
            print(f"error: '{args.previous_run}' not found", file=sys.stderr)
            return 1

        logging.info(f"Loading previous results from {args.previous_run}")
        for loaded_suite in JUnitXml.fromfile(args.previous_run):
            suite = loaded_suite
            break
    else:
        suite = TestSuite("Compliance")

    included = list(map(lambda x: x.lower(), args.module))
    excluded = list(map(lambda x: x.lower(), args.exclude_module))

    testcases = []
    for testcase in inheritors(ComplianceTest):
        # "Modules" and "testcases" are the same thing. Better flags would have
        # been --tests and --exclude-tests or the like, but it's awkward to
        # change now.

        if included and testcase.name.lower() not in included:
            continue

        if testcase.name.lower() in excluded:
            print("Skipping " + testcase.name)
            continue

        testcases.append(testcase)

    if args.parallel == 1:
        results = _run_tests_sequential(testcases)
    else:
        results = _run_tests_parallel(testcases, args.parallel, args.loglevel)

    for testcase, case, fmtd_failures in results:
        # Annotate if required
        if args.annotate:
            for res in fmtd_failures:
                annotate(res, testcase.doc)

        suite.add_testcase(case)

    if args.output:
        xml = JUnitXml()
        xml.add_testsuite(suite)
        xml.update_statistics()
        xml.write(args.output, pretty=True)

    failed_cases = []
    warning_cases = []
    name2doc = {testcase.name: testcase.doc for testcase in inheritors(ComplianceTest)}

    if args.summary:
        fmtd_failures_by_name = {case.name: fmtd for _, case, fmtd in results}
        write_summary(args.summary, suite, fmtd_failures_by_name, name2doc)

    for case in suite:
        if case.result:
            if case.is_skipped:
                logging.warning(f"Skipped {case.name}")
            else:
                if any(res.type in ('error', 'failure') for res in case.result):
                    failed_cases.append(case)
                else:
                    warning_cases.append(case)
        else:
            # Some checks can produce no .result
            logging.info(f"No JUnit result for {case.name}")

    n_fails = len(failed_cases)
    n_warnings = len(warning_cases)

    if n_fails or n_warnings:
        if n_fails:
            print(f"{n_fails} check(s) failed")
        if n_warnings:
            print(f"{n_warnings} check(s) with warnings only")

        for case in failed_cases + warning_cases:
            for res in case.result:
                errmsg = res.text.strip()
                if res.type in ('error', 'failure'):
                    logging.error(f"Test {case.name} failed: \n{errmsg}")
                else:
                    logging.warning(f"Test {case.name} warning: \n{errmsg}")

            if args.no_case_output:
                continue
            with open(f"{case.name}.txt", "w") as f:
                docs = name2doc.get(case.name)
                f.write(f"{docs}\n")
                for res in case.result:
                    errmsg = res.text.strip()
                    f.write(f'\n {errmsg}')

    if args.output:
        print(f"\nComplete results in {args.output}")
    return n_fails


def main(argv=None):
    args = parse_args(argv)

    try:
        n_fails = _main(args)
    except KeyboardInterrupt:
        # Abort cleanly on Ctrl-C rather than dumping a traceback.
        sys.exit("Interrupted")
    except BaseException:
        # Catch BaseException instead of Exception to include stuff like
        # SystemExit (raised by sys.exit())
        msg = f"Python exception in `{__file__}`:\n\n```\n{traceback.format_exc()}\n```"
        print(msg)
        if args.summary:
            with open(args.summary, 'a', encoding='utf-8') as f:
                f.write(f'## Compliance checks\n\n{msg}\n')

        raise

    sys.exit(n_fails)


def cmd2str(cmd):
    # Formats the command-line arguments in the iterable 'cmd' into a string,
    # for error messages and the like

    return " ".join(shlex.quote(word) for word in cmd)


def err(msg):
    cmd = sys.argv[0]  # Empty if missing
    if cmd:
        cmd += ": "
    sys.exit(f"{cmd} error: {msg}")


if __name__ == "__main__":
    main(sys.argv[1:])
