# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

"""Tests for scripts/ci/check_pr.py and the checks in scripts/ci/pr_checks."""

import json
import sys
from pathlib import Path

import pytest

ZEPHYR_BASE = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ZEPHYR_BASE / "scripts" / "ci"))

import check_pr  # noqa: E402
from pr_checks import PullRequest, PullRequestCheck  # noqa: E402
from pr_checks.description import Description  # noqa: E402
from pr_checks.title import Title  # noqa: E402
from pr_checks.title_myself import TitleMyself  # noqa: E402


def pull_request(title, branch, body="Describes the change."):
    return {
        "title": title,
        "body": body,
        "head": {"ref": branch},
        "labels": [],
        "user": {"login": "jdoe"},
    }


@pytest.fixture
def run(monkeypatch, tmp_path, capsys):
    """Runs check_pr.py on the content of an event file, outside of GitHub Actions."""
    monkeypatch.delenv("GITHUB_ACTIONS", raising=False)
    monkeypatch.delenv("GITHUB_EVENT_PATH", raising=False)

    def run(content, *args):
        event = tmp_path / "event.json"
        event.write_text(json.dumps(content))
        ret = check_pr.main(["--event", str(event), *args])
        return ret, capsys.readouterr().out

    return run


@pytest.mark.parametrize(
    "title, branch, rejected",
    [
        ("Devel/knx pr1 phy api loopback", "devel/knx_pr1_phy_api_loopback", True),
        ("fix-uart-overrun", "fix-uart-overrun", True),
        ("Fix uart overrun", "fix-uart_overrun", True),
        ("drivers: uart: fix overrun", "drivers-uart-fix-overrun", False),
        ("Fix the UART overrun handling", "fix-uart-overrun", False),
    ],
)
def test_title(title, branch, rejected):
    failures = list(Title().run(PullRequest.from_json(pull_request(title, branch))))

    assert bool(failures) == rejected


@pytest.mark.parametrize(
    "title, rejected",
    [
        ("MAINTAINERS: add myself as collaborator of Networking", True),
        ("MAINTAINERS: Remove Myself from clock control", True),
        ("MAINTAINERS.yml: move myself to collaborators", True),
        ("doc: describe how to add myself to an area", True),
        ("MAINTAINERS: add jdoe as collaborator of Networking", False),
        ("doc: fix typo in myselfie", False),
    ],
)
def test_title_myself(title, rejected):
    pr = PullRequest.from_json(pull_request(title, "maintainers"))
    failures = list(TitleMyself().run(pr))

    assert bool(failures) == rejected
    if rejected:
        assert "for example 'jdoe'" in failures[0]


@pytest.mark.parametrize(
    "body, rejected",
    [
        (None, True),
        ("", True),
        (" \r\n", True),
        ("Fixes the UART overrun handling.", False),
    ],
)
def test_description(body, rejected):
    pr = PullRequest.from_json(pull_request("doc: fix typo", "fix_typo", body))
    failures = list(Description().run(pr))

    assert bool(failures) == rejected


def test_pull_request_from_json():
    data = pull_request("doc: fix typo", "fix_typo", body=None)
    data["labels"] = [{"name": "area: Documentation"}]

    assert PullRequest.from_json(data) == PullRequest(
        title="doc: fix typo",
        body="",
        head_ref="fix_typo",
        labels=("area: Documentation",),
        author="jdoe",
    )


def test_not_a_pull_request(run):
    with pytest.raises(SystemExit, match="does not describe a pull request"):
        run({"action": "opened", "issue": {"title": "Fix typo"}})


def test_event_payload(run):
    ret, out = run({"action": "edited", "pull_request": pull_request("Fix typo", "fix_typo")})

    assert ret == 1
    assert "Title: FAILED" in out


def test_pull_request_object(run):
    ret, out = run(pull_request("doc: fix typo", "fix_typo"))

    assert ret == 0
    assert "Title: ok" in out


def test_annotation(run, monkeypatch):
    monkeypatch.setenv("GITHUB_ACTIONS", "true")
    _, out = run(pull_request("Fix typo", "fix_typo"))

    assert "::error title=Title::The title 'Fix typo' is the name of the branch" in out
    assert f"%0ASee {Title.doc}\n" in out


def test_broken_check_fails():
    class Broken(PullRequestCheck):
        def run(self, pr):
            yield "found before the exception"
            raise RuntimeError("broken check")

    pr = PullRequest.from_json(pull_request("doc: fix typo", "fix_typo"))
    failures = check_pr.run_check(Broken, pr)

    assert failures[0] == "found before the exception"
    assert "RuntimeError: broken check" in failures[1]
