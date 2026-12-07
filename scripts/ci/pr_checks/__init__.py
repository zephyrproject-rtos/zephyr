# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

"""
Pull request compliance checks, run by scripts/ci/check_pr.py.

The checks look at the pull request itself: its title, description, labels
and branches. Checks of the commits and of the changed files belong in
scripts/ci/check_compliance.py.

Every module of this package is loaded and every PullRequestCheck subclass
with a name is run, so a check is added by adding a module:

    from pr_checks import PullRequestCheck


    class Example(PullRequestCheck):
        '''One sentence that says what is required of the pull request.'''

        name = "Example"

        def run(self, pr):
            if "example" in pr.labels:
                self.failure("What is wrong and what the author has to change.")

Modules whose name starts with an underscore are not loaded and can hold code
shared between checks.
"""

import importlib
import pkgutil


class PullRequest:
    """
    A pull request as the GitHub REST API describes it, which is also the
    'pull_request' object of a pull request event. The properties cover the
    common fields; 'data' is the complete object.
    """

    def __init__(self, data):
        self.data = data

    @property
    def title(self):
        return self.data["title"]

    @property
    def body(self):
        # null for a pull request without description
        return self.data.get("body") or ""

    @property
    def head_ref(self):
        """Name of the branch the changes come from."""
        return self.data["head"]["ref"]

    @property
    def base_ref(self):
        """Name of the branch the changes are to be merged into."""
        return self.data["base"]["ref"]

    @property
    def author(self):
        return self.data["user"]["login"]

    @property
    def labels(self):
        return [label["name"] for label in self.data.get("labels", [])]


class PullRequestCheck:
    """
    Base class of the checks. A check sets 'name', implements run() and calls
    failure() for every problem it finds. Its docstring is its description in
    the list of checks.

    name:
      Name of the check, unique among the checks.

    doc:
      Optional URL of the documentation of what is checked. It is shown with
      the failures.
    """

    name = None
    doc = None

    def __init__(self):
        self.failures = []

    def failure(self, message):
        """
        Reports a problem with the pull request. 'message' says what is wrong
        and what the author has to change.
        """
        self.failures.append(message)

    def run(self, pr):
        """Checks the PullRequest 'pr'."""
        raise NotImplementedError


def load_checks():
    """
    Imports the modules of this package and returns the checks they define,
    sorted by name.
    """
    for module in pkgutil.iter_modules(__path__):
        if not module.name.startswith("_"):
            importlib.import_module(f"{__name__}.{module.name}")

    checks = {}
    pending = PullRequestCheck.__subclasses__()
    while pending:
        check = pending.pop()
        pending.extend(check.__subclasses__())
        if check.name is None:
            continue
        if check.name in checks:
            raise ValueError(
                f"{check.__module__} and {checks[check.name].__module__} both "
                f"define a check named '{check.name}'"
            )
        checks[check.name] = check

    return [checks[name] for name in sorted(checks)]
