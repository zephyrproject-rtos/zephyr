# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

"""
Pull request compliance checks, run by scripts/ci/check_pr.py.

The checks look at the pull request itself: its title, description, labels
and branches. Checks of the commits and of the changed files belong in
scripts/ci/check_compliance.py.

Every module of this package is loaded and every PullRequestCheck subclass
with a name is run, so a check is added by adding a module:

    from collections.abc import Iterator

    from pr_checks import PullRequest, PullRequestCheck


    class Example(PullRequestCheck):
        '''One sentence that says what is required of the pull request.'''

        name = "Example"

        def run(self, pr: PullRequest) -> Iterator[str]:
            if "example" in pr.labels:
                yield "What is wrong and what the author has to change."

Modules whose name starts with an underscore are not loaded and can hold code
shared between checks.
"""

import importlib
import pkgutil
from abc import ABC, abstractmethod
from collections.abc import Iterator, Mapping
from dataclasses import dataclass
from typing import Any, ClassVar, Self


@dataclass(frozen=True, slots=True)
class PullRequest:
    """The fields of a pull request that the checks look at."""

    title: str
    body: str
    # Name of the branch the changes come from.
    head_ref: str
    labels: tuple[str, ...]
    # GitHub login of the author.
    author: str

    @classmethod
    def from_json(cls, data: Mapping[str, Any]) -> Self:
        """
        Creates a PullRequest from the pull request object of the GitHub REST
        API, which is also the 'pull_request' object of a pull request event.
        Raises KeyError or TypeError if 'data' is not such an object.
        """
        return cls(
            title=data["title"],
            # null for a pull request without description
            body=data["body"] or "",
            head_ref=data["head"]["ref"],
            labels=tuple(label["name"] for label in data["labels"]),
            author=data["user"]["login"],
        )


class PullRequestCheck(ABC):
    """
    Base class of the checks. A check sets 'name' and implements run(). Its
    docstring is its description in the list of checks.

    name:
      Name of the check, unique among the checks.

    doc:
      Optional URL of the documentation of what is checked. It is shown with
      the failures.
    """

    name: ClassVar[str | None] = None
    doc: ClassVar[str | None] = None

    @abstractmethod
    def run(self, pr: PullRequest) -> Iterator[str]:
        """
        Checks 'pr' and yields a message for every problem found. A message
        says what is wrong and what the author has to change.
        """


def load_checks() -> list[type[PullRequestCheck]]:
    """
    Imports the modules of this package and returns the checks they define,
    sorted by name.
    """
    for module in pkgutil.iter_modules(__path__):
        if not module.name.startswith("_"):
            importlib.import_module(f"{__name__}.{module.name}")

    checks: dict[str, type[PullRequestCheck]] = {}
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
