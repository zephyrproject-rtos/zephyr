# Copyright (c) 2024 Tenstorrent AI ULC
#
# SPDX-License-Identifier: Apache-2.0

import argparse
import hashlib
import os
import re
import shlex
import subprocess
import sys
import textwrap
import urllib.request
from pathlib import Path

import pykwalify.core
import yaml
from west.commands import WestCommand
from west.manifest import MANIFEST_PROJECT_INDEX

sys.path.append(os.fspath(Path(__file__).parent.parent))
import zephyr_module

from zephyr_ext_common import ZEPHYR_BASE

try:
    from yaml import CSafeDumper as SafeDumper
    from yaml import CSafeLoader as SafeLoader
except ImportError:
    from yaml import SafeDumper, SafeLoader

WEST_PATCH_SCHEMA_PATH = Path(__file__).parents[1] / "schemas" / "patch-schema.yml"
with open(WEST_PATCH_SCHEMA_PATH) as f:
    patches_schema = yaml.load(f, Loader=SafeLoader)

WEST_PATCH_BASE = Path("zephyr") / "patches"
WEST_PATCH_YAML = Path("zephyr") / "patches.yml"


class Patch(WestCommand):
    def __init__(self):
        super().__init__(
            "patch",
            "",
            description="Apply patches to the west workspace",
            accepts_unknown_args=False,
        )

    def do_add_parser(self, parser_adder):
        parser = parser_adder.add_parser(
            self.name,
            formatter_class=argparse.RawDescriptionHelpFormatter,
            description=self.description,
            epilog=textwrap.dedent("""\
            Applying Patches:

                Run "west patch apply" to apply patches.
                See "west patch apply --help" for details.

                Use "--all" to apply the patches.yml of every west project.

            Reversing Patches:

                Run "west patch reverse" to reverse patches.
                See "west patch reverse --help" for details.

            Cleaning Patches:

                Run "west patch clean" to clean patches.
                See "west patch clean --help" for details.

            Listing Patches:

                Run "west patch list" to list patches.
                See "west patch list --help" for details.

            Fetching Patches:

                Run "west patch gh-fetch" to fetch patches from Github.
                See "west patch gh-fetch --help" for details.

            Modules:

                A "module" is the directory where a patch is applied. It is one of:
                - a path relative to the west workspace, e.g. bootloader/mcuboot
                - an absolute path inside the west workspace
                - the name of a Zephyr module, e.g. mcuboot
                Paths are tried first. A path does not need to be a Zephyr module
                or a west project.

            YAML File Format:

            The patches.yml syntax is described in "scripts/schemas/patch-schema.yml".

            patches:
              - path: zephyr/kernel-pipe-fix-not-k-no-wait-and-ge-min-xfer-bytes.patch
                sha256sum: e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855
                module: zephyr
                author: Kermit D. Frog
                email: itsnoteasy@being.gr
                date: 2020-04-20
                upstreamable: true
                merge-pr: https://github.com/zephyrproject-rtos/zephyr/pull/24486
                issue: https://github.com/zephyrproject-rtos/zephyr/issues/24485
                merge-status: true
                merge-commit: af926ae728c78affa89cbc1de811ab4211ed0f69
                merge-date: 2020-04-27
                apply-command: git apply
                comments: |
                  Songs about rainbows - why are there so many??
                custom:
                  possible-muppets-to-ask-for-clarification-with-the-above-question:
                    - Miss Piggy
                    - Gonzo
                    - Fozzie Bear
                    - Animal
            """),
        )

        parser.add_argument(
            "-b",
            "--patch-base",
            help=f"""
                Directory containing patch files (absolute or relative to module dir,
                default: {WEST_PATCH_BASE})""",
            metavar="DIR",
            type=Path,
        )
        parser.add_argument(
            "-l",
            "--patch-yml",
            help=f"""
                Path to patches.yml file (absolute or relative to module dir,
                default: {WEST_PATCH_YAML})""",
            metavar="FILE",
            type=Path,
        )
        parser.add_argument(
            "-w",
            "--west-workspace",
            help="West workspace",
            metavar="DIR",
            type=Path,
        )
        parser.add_argument(
            "-sm",
            "--src-module",
            dest="src_module",
            metavar="MODULE",
            type=str,
            help="""
                Zephyr module containing the patch definition (name, absolute path or
                path relative to west-workspace)""",
        )
        parser.add_argument(
            "-dm",
            "--dst-module",
            action="append",
            dest="dst_modules",
            metavar="MODULE",
            type=str,
            help="""
                Zephyr module to run the 'patch' command for.
                Option can be passed multiple times.
                If this option is not given, the 'patch' command will run for Zephyr
                and all modules.""",
        )

        subparsers = parser.add_subparsers(
            dest="subcommand",
            metavar="<subcommand>",
            help="select a subcommand. If omitted treat it as 'list'",
        )

        apply_arg_parser = subparsers.add_parser(
            "apply",
            help="Apply patches",
            formatter_class=argparse.RawDescriptionHelpFormatter,
            epilog=textwrap.dedent(
                """
            Applying Patches:

                Run "west patch apply" to apply patches.
            """
            ),
        )
        apply_arg_parser.add_argument(
            "-r",
            "--roll-back",
            action="store_true",
            default=False,
            help="""
                clean all changes from patched modules if a patch fails to apply.
                All changes in the module will be lost, including changes that
                are not part of any patch.""",
        )
        apply_arg_parser.add_argument(
            "--all",
            help="""
                Apply the patches.yml of every west project.
                The manifest repository goes last.
                Cannot be used with -sm/--src-module.""",
            action="store_true",
            default=False,
        )

        reverse_arg_parser = subparsers.add_parser(
            "reverse",
            help="Reverse patches",
            formatter_class=argparse.RawDescriptionHelpFormatter,
            epilog=textwrap.dedent(
                """
            Reversing Patches:

                Run "west patch reverse" to reverse patches. Changes in the module
                that are not part of a patch will be left in place. Patches are
                processed in reverse order of apply.
            """
            ),
        )
        reverse_arg_parser.add_argument(
            "--all",
            help="""
                Reverse the patches.yml of every west project,
                in the opposite order of "apply --all".
                Cannot be used with -sm/--src-module.""",
            action="store_true",
            default=False,
        )

        subparsers.add_parser(
            "clean",
            help="Clean patches",
            formatter_class=argparse.RawDescriptionHelpFormatter,
            epilog=textwrap.dedent(
                """
            Cleaning Patches:

                Run "west patch clean" to clean patches. All changes in the
                module will be lost, including changes that are not part of
                a patch.
            """
            ),
        )

        gh_fetch_arg_parser = subparsers.add_parser(
            "gh-fetch",
            help="Fetch patch from Github",
            formatter_class=argparse.RawDescriptionHelpFormatter,
            epilog=textwrap.dedent(
                """
            Fetching Patches from Github:

                Run "west patch gh-fetch" to fetch a PR from Github and store it as a patch.
                The meta data is generated and appended to the provided patches.yml file.

                If no patches.yml file exists, it will be created.
            """
            ),
        )
        gh_fetch_arg_parser.add_argument(
            "-o",
            "--owner",
            action="store",
            default="zephyrproject-rtos",
            help="Github repository owner",
        )
        gh_fetch_arg_parser.add_argument(
            "-r",
            "--repo",
            action="store",
            default="zephyr",
            help="Github repository",
        )
        gh_fetch_arg_parser.add_argument(
            "-pr",
            "--pull-request",
            metavar="ID",
            action="store",
            required=True,
            type=int,
            help="Github Pull Request ID",
        )
        gh_fetch_arg_parser.add_argument(
            "-m",
            "--module",
            metavar="DIR",
            action="store",
            required=True,
            type=Path,
            help="Module path",
        )
        gh_fetch_arg_parser.add_argument(
            "-s",
            "--split-commits",
            action="store_true",
            help="Create patch files for each commit instead of a single patch for the entire PR",
        )
        gh_fetch_arg_parser.add_argument(
            '-t',
            '--token',
            metavar='FILE',
            dest='tokenfile',
            help='File containing GitHub token (alternatively, use GITHUB_TOKEN env variable)',
        )

        subparsers.add_parser(
            "list",
            help="List patches",
            formatter_class=argparse.RawDescriptionHelpFormatter,
            epilog=textwrap.dedent(
                """
            Listing Patches:

                Run "west patch list" to list patches.
            """
            ),
        )

        return parser

    def filter_args(self, args):
        """Fill in the paths in args.

        Paths default to the manifest repository, or to args.src_module if set.
        """
        try:
            manifest_path = self.config.get("manifest.path")
        except BaseException:
            self.die("could not retrieve manifest path from west configuration")

        topdir = Path(self.topdir)

        if args.src_module is not None:
            mod_path = self.get_module_path(args.src_module)
            if mod_path is None:
                self.die(f'Source module "{args.src_module}" not found')
            if args.patch_base is not None and args.patch_base.is_absolute():
                self.die("patch-base must not be an absolute path in combination with src-module")
            if args.patch_yml is not None and args.patch_yml.is_absolute():
                self.die("patch-yml must not be an absolute path in combination with src-module")
            manifest_dir = topdir / mod_path
        else:
            manifest_dir = topdir / manifest_path

        if args.patch_base is None:
            args.patch_base = manifest_dir / WEST_PATCH_BASE
        if not args.patch_base.is_absolute():
            args.patch_base = manifest_dir / args.patch_base

        if args.patch_yml is None:
            args.patch_yml = manifest_dir / WEST_PATCH_YAML
        elif not args.patch_yml.is_absolute():
            args.patch_yml = manifest_dir / args.patch_yml

        self.resolve_west_workspace(args)

        if args.dst_modules is not None:
            args.dst_modules = [self.get_module_path(m) for m in args.dst_modules]

    def load_yml(self, args, allow_missing):
        if not os.path.isfile(args.patch_yml):
            if not allow_missing:
                self.inf(f"no patches to apply: {args.patch_yml} not found")
                return None

            # Return the schema defaults
            return pykwalify.core.Core(source_data={}, schema_data=patches_schema).validate()

        try:
            with open(args.patch_yml) as f:
                yml = yaml.load(f, Loader=SafeLoader)
            return pykwalify.core.Core(source_data=yml, schema_data=patches_schema).validate()
        except (yaml.YAMLError, pykwalify.errors.SchemaError) as e:
            self.die(f"ERROR: Malformed yaml {args.patch_yml}: {e}")

    def do_run(self, args, _):
        if args.subcommand in ("apply", "reverse") and args.all:
            self.patch_all_west_projects(args)
            return

        self.filter_args(args)

        yml = self.load_yml(args, args.subcommand in ["gh-fetch"])
        if yml is None:
            return

        if not args.subcommand:
            args.subcommand = "list"

        method = {
            "apply": self.apply,
            "reverse": self.reverse,
            "clean": self.clean,
            "list": self.list,
            "gh-fetch": self.gh_fetch,
        }

        method[args.subcommand](args, yml, args.dst_modules)

    def execute_on_patch(self, args, patch_info, command, squelch_errors=False):
        """
        Execute an arbitrary command given the patch information.

        Arguments:
            - args: Patch command arguments
            - patch_info: Patch information from the patches.yml file
            - command: Command to execute (e.g. "git apply")

        Returns:
            - True: The command executed successfully
            - False: The command failed to execute, the patch file cannot be read,
                     or the hash check failed
        """
        mod = self.get_module_path(patch_info["module"])
        if mod is None:
            return False

        mod_path = Path(args.west_workspace) / mod

        pth = patch_info["path"]
        patch_path = Path(args.patch_base / pth).resolve()

        self.dbg(f"reading patch file {pth}")
        expect_sha256 = patch_info["sha256sum"]
        try:
            actual_sha256 = self.get_file_sha256sum(patch_path)
        except OSError as e:
            if not squelch_errors:
                self.err(f"failed to read {pth}: {e}")
            return False

        if actual_sha256 != expect_sha256:
            self.dbg("FAIL")
            self.err(
                f"sha256 mismatch for {pth}:\n"
                f"expect: {expect_sha256}\n"
                f"actual: {actual_sha256}"
            )
            return False
        self.dbg("OK")

        self.dbg(f"executing '{command}' for patch {pth} in module {mod}... ")
        command_list = shlex.split(command)
        command_list.append(patch_path)
        try:
            proc = subprocess.run(
                command_list, capture_output=True, cwd=mod_path, encoding="utf-8"
            )
        except OSError as e:
            if not squelch_errors:
                self.err(f"Unable to execute '{command}' for patch {pth} in module {mod}: {e}")
            return False
        if proc.returncode:
            if not squelch_errors:
                self.err(f"Unable to execute '{command}' for patch {pth} in module {mod}")
                self.err(proc.stderr)
            return False

        self.dbg("OK")
        return True

    def patch(self, args, yml, patch_cmd, test_cmd,
              reverse_order=False, dst_mods=None):
        """
        Execute a patching command for all patches in the patches.yml file.

        Arguments:
            - args: Patch command arguments
            - yml: Parsed patches.yml file
            - patch_cmd: Command tag in the yml file to execute for patching (e.g. "apply-command")
            - test_cmd: Command tag in the yml file to execute for checking if the patch
                         has already been applied (e.g. "reverse-test-command")
            - reverse_order: If True, apply patches in reverse order
            - dst_mods: List of modules to apply the patch command to. If None, apply to all

        Returns:
            - True: All patches were processed successfully
            - False: A patch failed to process
        """
        patches = yml.get("patches", [])
        if not patches:
            return True

        processed_patch_count, failed_patch, patched_modules = self.process_patches(
            args, yml, patch_cmd, test_cmd, reverse_order, dst_mods
        )

        if not failed_patch:
            self.inf(f"{processed_patch_count} patches processed successfully \\o/")
            return True

        # Only the apply subcommand has the --roll-back option, so we need to check for it first
        if hasattr(args, "roll_back") and args.roll_back:
            self.clean(args, yml, patched_modules)

        self.err(f"failed to process patch {failed_patch}, is there a conflict?")
        return False

    def process_patches(self, args, yml, patch_cmd, test_cmd,
                        reverse_order=False, dst_mods=None):
        """
        Run patch_cmd for each patch. Stop at the first failure.

        Arguments: same as patch()

        Returns (patch_count, failed_patch, patched_mods):
            - patch_count: number of patches processed
            - failed_patch: the patch that failed, or None
            - patched_mods: modules the command ran in
        """
        patches = yml.get("patches", [])

        patch_count = 0
        failed_patch = None
        patched_mods = set()

        for patch_info in (reversed(patches) if reverse_order else patches):
            mod = self.get_module_path(patch_info["module"])
            if mod is None:
                continue

            if dst_mods and mod not in dst_mods:
                continue

            patched_mods.add(mod)

            # Do our best to see if the working directory is in an appropriate
            # state before trying to apply or reverse the patch. This is a best
            # effort check and may not be totally accurate. Errors are squelched
            # because we expect to fail if the directory is in the correct state.
            if self.execute_on_patch(
                args, patch_info, patch_info[test_cmd], squelch_errors=True
            ):
                self.inf(f"Skipping {patch_info['path']}: "
                         f"{'patch already reversed, or never applied' if reverse_order
                         else 'patch already applied'}")
                continue

            if not self.execute_on_patch(
                args, patch_info, patch_info[patch_cmd], squelch_errors=False
            ):
                failed_patch = patch_info["path"]
                break

            patch_count += 1

        return patch_count, failed_patch, patched_mods

    def apply(self, args, yml, dst_mods=None):
        success = self.patch(
            args, yml,
            patch_cmd="apply-command",
            test_cmd="reverse-test-command",
            reverse_order=False,
            dst_mods=dst_mods
        )

        if not success:
            self.die("failed to apply patches")

    def reverse(self, args, yml, dst_mods=None):
        success = self.patch(
            args, yml,
            patch_cmd="reverse-command",
            test_cmd="apply-test-command",
            reverse_order=True,
            dst_mods=dst_mods
        )

        if not success:
            self.die("failed to reverse patches")

    def patch_all_west_projects(self, args):
        """Run "apply" or "reverse" for every west project.

        "apply" goes in reverse manifest order, so the manifest repository goes last.
        "reverse" goes in manifest order.
        With --roll-back, a failure cleans all modules patched so far.
        """
        if args.src_module is not None:
            self.die(f"-sm/--src-module cannot be used with '{args.subcommand} --all'")

        self.resolve_west_workspace(args)

        if args.subcommand == "apply":
            patch_cmd, test_cmd, reverse_order = "apply-command", "reverse-test-command", False
        else:
            patch_cmd, test_cmd, reverse_order = "reverse-command", "apply-test-command", True

        # NOTE: this needs the manifest repository in manifest.projects. If
        # https://github.com/zephyrproject-rtos/west/issues/327 is fixed, add it back here.
        projects = [
            p for p in self.manifest.projects
            if self.manifest.is_active(p) and p.abspath and Path(p.abspath).is_dir()
        ]
        if not reverse_order:
            projects.reverse()

        # Load every patches.yml first, so a malformed one fails before anything is patched
        loaded = [(p, *self.load_project_yml(args, p)) for p in projects]

        # (args, yml, modules) of each patched project, to roll back all of them on failure
        patched = []
        error = None

        for project, project_args, yml in loaded:
            if yml is None:
                continue

            failed_patch, patched_modules = self.patch_one_west_project(
                project, project_args, yml, patch_cmd, test_cmd, reverse_order
            )
            # Skip projects that patched nothing: clean() with no modules would clean
            # every module of the patches.yml.
            if patched_modules:
                patched.append((project_args, yml, patched_modules))

            if failed_patch:
                error = f"{project.name}: failed to process patch {failed_patch}"
                break

        if error is None:
            return

        # Only the apply subcommand has the --roll-back option
        if getattr(args, "roll_back", False):
            self.clean_all(patched)

        self.die(f"{error}, is there a conflict?")

    def patch_one_west_project(self, project, project_args, yml, patch_cmd, test_cmd,
                               reverse_order):
        """Run patch_cmd for the patches of one west project. Does not roll back.

        Arguments:
            - project: the west project that has the patches.yml
            - project_args, yml: from load_project_yml()
            - patch_cmd, test_cmd, reverse_order: same as patch()

        Returns (failed_patch, patched_modules):
            - failed_patch: the patch that failed, or None
            - patched_modules: modules the command ran in
        """
        self.inf(f"Processing patches of {project.name}")
        processed_patch_count, failed_patch, patched_modules = self.process_patches(
            project_args, yml, patch_cmd, test_cmd, reverse_order, project_args.dst_modules
        )

        if not failed_patch:
            self.inf(f"{processed_patch_count} patches processed successfully \\o/")

        return failed_patch, patched_modules

    def resolve_west_workspace(self, args):
        if args.west_workspace is None:
            args.west_workspace = Path(self.topdir)
        elif not args.west_workspace.is_absolute():
            args.west_workspace = Path(self.topdir) / args.west_workspace

        west_config = Path(args.west_workspace) / ".west" / "config"
        if not west_config.is_file():
            self.die(f"{args.west_workspace} is not a valid west workspace")

    def load_project_yml(self, args, project):
        """Load the patches.yml of one west project.

        Uses a copy of args, with src_module set to the project.
        Drops patches for modules that are not found. Drops patches for the manifest
        repository, unless they come from the manifest repository itself.

        Returns (project args, yml). yml is None if there is nothing to do.
        """
        project_args = argparse.Namespace(**vars(args))
        project_args.src_module = project.abspath

        self.filter_args(project_args)

        if not project_args.patch_yml.is_file():
            return project_args, None

        yml = self.load_yml(project_args, False)
        if yml is None or not yml.get("patches", []):
            return project_args, None

        is_manifest_project = project is self.manifest.projects[MANIFEST_PROJECT_INDEX]
        manifest_repo = Path(self.manifest.repo_abspath).resolve()

        patches = []
        not_found = []
        manifest_repo_patches = []
        for patch_info in yml["patches"]:
            mod = self.get_module_path(patch_info["module"])
            if mod is None:
                not_found.append(patch_info)
            elif (
                not is_manifest_project
                and (Path(self.topdir) / mod).resolve().is_relative_to(manifest_repo)
            ):
                manifest_repo_patches.append(patch_info)
            else:
                patches.append(patch_info)

        if not_found:
            self.wrn(f"{project.name}: skipping {len(not_found)} patches, module not found: "
                     f"{', '.join(sorted({p['module'] for p in not_found}))}")
        if manifest_repo_patches:
            self.wrn(f"{project.name}: skipping {len(manifest_repo_patches)} patches for "
                     "the manifest repository, only the manifest repository can patch itself")

        if not patches:
            return project_args, None

        return project_args, dict(yml, patches=patches)

    def clean_all(self, patched):
        """Clean all patched modules, last patched first."""
        for project_args, yml, patched_modules in reversed(patched):
            self.clean(project_args, yml, patched_modules)

    def clean(self, args, yml, dst_mods=None):
        clean_cmd = yml["clean-command"]
        checkout_cmd = yml["checkout-command"]

        if not clean_cmd and not checkout_cmd:
            self.dbg("no clean or checkout commands specified")
            return

        clean_cmd_list = shlex.split(clean_cmd)
        checkout_cmd_list = shlex.split(checkout_cmd)

        for mod in dict.fromkeys(p.get("module") for p in yml.get("patches", [])):
            m = self.get_module_path(mod)
            if m is None:
                continue
            if dst_mods and m not in dst_mods:
                continue
            mod_path = Path(args.west_workspace) / m

            try:
                if checkout_cmd:
                    self.dbg(f"Running '{checkout_cmd}' in {mod}.. ", end="")
                    proc = subprocess.run(
                        checkout_cmd_list, capture_output=True, cwd=mod_path, encoding="utf-8"
                    )
                    if proc.returncode:
                        self.dbg("FAIL")
                        self.err(f"{checkout_cmd} failed for {mod}\n{proc.stderr}")
                    else:
                        self.dbg("OK")

                if clean_cmd:
                    self.dbg(f"Running '{clean_cmd}' in {mod}.. ", end="")
                    proc = subprocess.run(
                        clean_cmd_list, capture_output=True, cwd=mod_path, encoding="utf-8"
                    )
                    if proc.returncode:
                        self.dbg("FAIL")
                        self.err(f"{clean_cmd} failed for {mod}\n{proc.stderr}")
                    else:
                        self.dbg("OK")

            except Exception as e:
                # If this fails for some reason, just log it and continue
                self.err(f"failed to clean up {mod}: {e}")

    def list(self, args, yml, dst_mods=None):
        patches = yml.get("patches", [])
        if not patches:
            return

        for patch_info in patches:
            if dst_mods and self.get_module_path(patch_info["module"]) not in dst_mods:
                continue
            self.inf(patch_info)

    def gh_fetch(self, args, yml, mods=None):
        if mods:
            self.die(
                "Module filters are not available for the gh-fetch subcommand, "
                "pass a single -m/--module argument after the subcommand."
            )

        try:
            from github import Auth, Github
        except ImportError:
            self.die("PyGithub not found; can be installed with 'pip install PyGithub'")

        gh = Github(auth=Auth.Token(args.tokenfile) if args.tokenfile else None)
        pr = gh.get_repo(f"{args.owner}/{args.repo}").get_pull(args.pull_request)
        args.patch_base.mkdir(parents=True, exist_ok=True)

        if args.split_commits:
            for cm in pr.get_commits():
                subject = cm.commit.message.splitlines()[0]
                filename = "-".join(filter(None, re.split("[^a-zA-Z0-9]+", subject))) + ".patch"

                # No patch URL is provided by the API, but appending .patch to the HTML works too
                urllib.request.urlretrieve(f"{cm.html_url}.patch", args.patch_base / filename)

                patch_info = {
                    "path": filename,
                    "sha256sum": self.get_file_sha256sum(args.patch_base / filename),
                    "module": str(args.module),
                    "author": cm.commit.author.name or "Hidden",
                    "email": cm.commit.author.email or "hidden@github.com",
                    "date": cm.commit.author.date.strftime("%Y-%m-%d"),
                    "upstreamable": True,
                    "merge-pr": pr.html_url,
                    "merge-status": pr.merged,
                }

                yml.setdefault("patches", []).append(patch_info)
        else:
            filename = "-".join(filter(None, re.split("[^a-zA-Z0-9]+", pr.title))) + ".patch"
            urllib.request.urlretrieve(pr.patch_url, args.patch_base / filename)

            patch_info = {
                "path": filename,
                "sha256sum": self.get_file_sha256sum(args.patch_base / filename),
                "module": str(args.module),
                "author": pr.user.name or "Hidden",
                "email": pr.user.email or "hidden@github.com",
                "date": pr.created_at.strftime("%Y-%m-%d"),
                "upstreamable": True,
                "merge-pr": pr.html_url,
                "merge-status": pr.merged,
            }

            yml.setdefault("patches", []).append(patch_info)

        args.patch_yml.parent.mkdir(parents=True, exist_ok=True)
        with open(args.patch_yml, "w") as f:
            yaml.dump(yml, f, Dumper=SafeDumper)

    @staticmethod
    def get_file_sha256sum(filename: Path) -> str:
        # Read as text to normalize line endings
        with open(filename, encoding="utf-8", newline=None) as fp:
            content = fp.read()

        # NOTE: If python 3.11 is the minimum, the following can be replaced with:
        # digest = hashlib.file_digest(BytesIO(content_bytes), "sha256")
        digest = hashlib.new("sha256")
        digest.update(content.encode("utf-8"))

        return digest.hexdigest()

    def get_module_path(self, module_name_or_path):
        if module_name_or_path is None:
            return None

        topdir = Path(self.topdir)

        if Path(module_name_or_path).is_absolute():
            if Path(module_name_or_path).is_dir():
                return Path(module_name_or_path).resolve().relative_to(topdir)
            return None

        if (topdir / module_name_or_path).is_dir():
            return Path(module_name_or_path)

        all_modules = zephyr_module.parse_modules(ZEPHYR_BASE, self.manifest)
        for m in all_modules:
            if m.meta['name'] == module_name_or_path:
                return Path(m.project).relative_to(topdir)

        return None
