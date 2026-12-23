# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

from collections.abc import Iterator

from pr_checks import PullRequest, PullRequestCheck


class Description(PullRequestCheck):
    """The pull request has a description."""

    name = "Description"
    doc = (
        "https://docs.zephyrproject.org/latest/contribute/"
        "contributor_expectations.html#pr-requirements"
    )

    def run(self, pr: PullRequest) -> Iterator[str]:
        if not pr.body.strip():
            yield (
                "The pull request has no description. Edit it to summarize "
                "the change and its rationale."
            )
