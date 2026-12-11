# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

import re
from collections.abc import Iterator

from pr_checks import PullRequest, PullRequestCheck


class Title(PullRequestCheck):
    """
    The title is not the name of the branch, which is what GitHub proposes
    for a pull request with more than one commit.
    """

    name = "Title"
    doc = "https://docs.zephyrproject.org/latest/contribute/guidelines.html#contribution-tips"

    @staticmethod
    def normalize(text: str) -> str:
        # GitHub derives the title from the branch name by replacing '-' and
        # '_' with spaces and capitalizing the first letter.
        return re.sub(r"[-_\s]+", " ", text).strip().casefold()

    def run(self, pr: PullRequest) -> Iterator[str]:
        if self.normalize(pr.title) == self.normalize(pr.head_ref):
            yield (
                f"The title '{pr.title}' is the name of the branch "
                f"'{pr.head_ref}'. Edit the title so that it summarizes the "
                "change, in a similar style to a commit title."
            )
