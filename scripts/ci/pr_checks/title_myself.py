# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

import re
from collections.abc import Iterator

from pr_checks import PullRequest, PullRequestCheck


class TitleMyself(PullRequestCheck):
    """
    The title does not say "myself", which means nothing to a reader who does
    not also look up the author of the pull request.
    """

    name = "TitleMyself"
    doc = "https://docs.zephyrproject.org/latest/contribute/guidelines.html#commit-guidelines"

    def run(self, pr: PullRequest) -> Iterator[str]:
        if re.search(r"\bmyself\b", pr.title, re.IGNORECASE):
            yield (
                f"The title '{pr.title}' says 'myself'. Titles are read without "
                "the author next to them, in review requests, notifications and "
                "the git log, where 'myself' does not say who is meant. Edit the "
                f"title to name the person instead, for example '{pr.author}'."
            )
