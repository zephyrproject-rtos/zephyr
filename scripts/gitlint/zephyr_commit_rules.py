# SPDX-License-Identifier: Apache-2.0

"""
The classes below are examples of user-defined CommitRules. Commit rules are gitlint rules that
act on the entire commit at once. Once the rules are discovered, gitlint will automatically take care of applying them
to the entire commit. This happens exactly once per commit.

A CommitRule contrasts with a LineRule (see examples/my_line_rules.py) in that a commit rule is only applied once on
an entire commit. This allows commit rules to implement more complex checks that span multiple lines and/or checks
that should only be done once per gitlint run.

While every LineRule can be implemented as a CommitRule, it's usually easier and more concise to go with a LineRule if
that fits your needs.
"""

from gitlint.rules import CommitRule, RuleViolation, CommitMessageTitle, LineRule, CommitMessageBody
from gitlint.options import IntOption, StrOption
import re

# Trailers git keeps in one block at the end of a commit message, such as:
#
#   Signed-off-by: ...
#   Assisted-by: ...
#   Co-authored-by: ...
#   Fixes: ...
#   (cherry picked from commit ...)
#
# Matched by shape rather than against a list of token names, so trailers
# adopted later need no change here. The tradeoff is that prose shaped like a
# trailer, "LED: PB2 -> PE4", cannot be told apart from one.
TRAILER_RE = re.compile(r'^[A-Za-z0-9][A-Za-z0-9-]*:\s*\S')
CHERRY_PICK_RE = re.compile(r'^\(cherry picked from .+\)$')


def is_trailer(line):
    return bool(TRAILER_RE.match(line) or CHERRY_PICK_RE.match(line))


def is_trailer_continuation(line):
    return line[:1].isspace() and line.strip() != ''


def strip_trailer_block(body):
    """Return the body lines with the trailing trailer block removed.

    Only the final paragraph is a candidate, and it is dropped only if it
    opens with a trailer and holds nothing but trailers and continuations.
    Requiring the first line to be a trailer stops a stray continuation from
    opening a block; requiring all of them stops one prose line from being
    dropped along with the rest.

    A body running into the trailers with no blank line between them is a
    single paragraph, so its prose is judged by shape like everything else.
    """
    lines = list(body)

    while lines and lines[-1].strip() == '':
        lines.pop()

    # Walk back to the blank line that opens the final paragraph.
    start = len(lines)
    while start > 0 and lines[start - 1].strip() != '':
        start -= 1

    paragraph = lines[start:]
    if (paragraph and is_trailer(paragraph[0])
            and all(is_trailer(x) or is_trailer_continuation(x) for x in paragraph)):
        return lines[:start]

    return lines


class BodyMinLineCount(CommitRule):
    # A rule MUST have a human friendly name
    name = "body-min-line-count"

    # A rule MUST have an *unique* id, we recommend starting with UC (for User-defined Commit-rule).
    id = "UC6"

    # A rule MAY have an options_spec if its behavior should be configurable.
    options_spec = [IntOption('min-line-count', 1, "Minimum body line count excluding trailers")]

    def validate(self, commit):
        filtered = [x for x in strip_trailer_block(commit.message.body) if x != '']
        line_count = len(filtered)
        min_line_count = self.options['min-line-count'].value
        if line_count < min_line_count:
            message = "Commit message body is empty, should at least have {} line(s).".format(min_line_count)
            return [RuleViolation(self.id, message, line_nr=1)]

class BodyMaxLineCount(CommitRule):
    # A rule MUST have a human friendly name
    name = "body-max-line-count"

    # A rule MUST have an *unique* id, we recommend starting with UC (for User-defined Commit-rule).
    id = "UC1"

    # A rule MAY have an options_spec if its behavior should be configurable.
    options_spec = [IntOption('max-line-count', 200, "Maximum body line count")]

    def validate(self, commit):
        line_count = len(commit.message.body)
        max_line_count = self.options['max-line-count'].value
        if line_count > max_line_count:
            message = "Commit message body contains too many lines ({0} > {1})".format(line_count, max_line_count)
            return [RuleViolation(self.id, message, line_nr=1)]

class SignedOffBy(CommitRule):
    """ This rule will enforce that each commit contains a "Signed-off-by" line.
    We keep things simple here and just check whether the commit body contains a line that starts with "Signed-off-by".
    """

    # A rule MUST have a human friendly name
    name = "body-requires-signed-off-by"

    # A rule MUST have an *unique* id, we recommend starting with UC (for User-defined Commit-rule).
    id = "UC2"

    def validate(self, commit):
        flags = re.UNICODE
        flags |= re.IGNORECASE
        for line in commit.message.body:
            if line.lower().startswith("signed-off-by"):
                if not re.search(r"(^)Signed-off-by: ([-'\w.]+) ([-'\w.]+) (.*)", line, flags=flags):
                    return [RuleViolation(self.id, "Signed-off-by: must have a full name", line_nr=1)]
                else:
                    return
        return [RuleViolation(self.id, "Commit message does not contain a 'Signed-off-by:' line", line_nr=1)]

class TitleMaxLengthRevert(LineRule):
    name = "title-max-length-no-revert"
    id = "UC5"
    target = CommitMessageTitle
    options_spec = [IntOption('line-length', 75, "Max line length")]
    violation_message = "Commit title exceeds max length ({0}>{1})"

    def validate(self, line, _commit):
        max_length = self.options['line-length'].value
        if len(line) > max_length and not line.startswith("Revert"):
            return [RuleViolation(self.id, self.violation_message.format(len(line), max_length), line)]

class TitleStartsWithSubsystem(LineRule):
    name = "title-starts-with-subsystem"
    id = "UC3"
    target = CommitMessageTitle
    options_spec = [StrOption('regex', ".*", "Regex the title should match")]

    def validate(self, title, _commit):
        regex = self.options['regex'].value
        pattern = re.compile(regex, re.UNICODE)
        violation_message = "Commit title does not follow [subsystem]: [subject] (and should not start with literal subsys or treewide)"
        if not pattern.search(title):
            return [RuleViolation(self.id, violation_message, title)]

class MaxLineLengthExceptions(LineRule):
    name = "max-line-length-with-exceptions"
    id = "UC4"
    target = CommitMessageBody
    options_spec = [IntOption('line-length', 75, "Max line length")]
    violation_message = "Commit message body line exceeds max length ({0}>{1})"

    def validate(self, line, _commit):
        max_length = self.options['line-length'].value
        urls = re.findall(r'http[s]?://(?:[a-zA-Z]|[0-9]|[$-_@.&+]|[!*\(\),]|(?:%[0-9a-fA-F][0-9a-fA-F]))+', line)
        if line.lower().startswith('signed-off-by') or line.lower().startswith('co-authored-by'):
            return

        if urls:
            return

        if len(line) > max_length:
            return [RuleViolation(self.id, self.violation_message.format(len(line), max_length), line)]

class BodyContainsBlockedTags(LineRule):
    name = "body-contains-blocked-tags"
    id = "UC7"
    target = CommitMessageBody
    tags = ["Change-Id"]

    def validate(self, line, _commit):
        flags = re.IGNORECASE
        for tag in self.tags:
            if re.search(rf"^\s*{tag}:", line, flags=flags):
                return [RuleViolation(self.id, f"Commit message contains a blocked tag: {tag}")]
        return

class TitleMaintainersMyself(CommitRule):
    """A commit that changes MAINTAINERS.yml names the person in its title.

    "MAINTAINERS: add myself as collaborator" means something only next to
    the author of the commit; reviewers and readers of the git log see the
    title alone.
    """

    name = "title-maintainers-no-myself"
    id = "UC8"

    def validate(self, commit):
        if "MAINTAINERS.yml" not in commit.changed_files:
            return
        if re.search(r"\bmyself\b", commit.message.title, flags=re.IGNORECASE):
            message = ("Commit title says 'myself' for a MAINTAINERS.yml change, "
                       "name the person instead")
            return [RuleViolation(self.id, message, commit.message.title, line_nr=1)]
