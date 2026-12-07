#!/usr/bin/env python3
# Copyright (c) 2025 Intel Corporation
#
# SPDX-License-Identifier: Apache-2.0
"""
Tests for the per-test coverage helpers in twisterlib.coverage
"""

import json
import logging
import os
from types import SimpleNamespace
from unittest import mock

from twisterlib.coverage import (
    LLVM_PROFDATA_FILE,
    LLVM_PROFRAW_FILE,
    LlvmCov,
    build_test_matrix,
    choose_llvm_tools,
    discover_per_test_semihost,
    gcov_json_to_tracefile,
    materialize_canonical_gcda,
    merge_test_matrices,
    retrieve_tagged_gcov_data,
    sanitize_coverage_name,
    write_union_tracefile,
)

TESTDATA_SANITIZE = [
    ("framework_tests.test_empty", "framework_tests.test_empty"),
    ("scenario/name-with.dots", "scenario_name-with.dots".replace("-", "_")),
    ("a b\tc", "a_b_c"),
]


def test_sanitize_coverage_name():
    assert sanitize_coverage_name("keep.dots_1") == "keep.dots_1"
    # Every character outside [A-Za-z0-9_.] becomes an underscore.
    assert sanitize_coverage_name("a/b-c d") == "a_b_c_d"


def test_discover_per_test_semihost(tmp_path):
    obj_dir = tmp_path / "CMakeFiles" / "app.dir"
    obj_dir.mkdir(parents=True)
    canonical = obj_dir / "main.c.gcda"
    # Two tags for the same object, plus an unrelated / malformed file.
    (obj_dir / "main.c.gcda@@suite.test_a").write_bytes(b"a")
    (obj_dir / "main.c.gcda@@suite.test_b").write_bytes(b"b")
    (obj_dir / "main.c.gcno").write_bytes(b"x")  # no @@, ignored
    (obj_dir / "notgcda.txt@@suite.test_a").write_bytes(b"y")  # not .gcda, ignored

    tags = discover_per_test_semihost(str(tmp_path))

    assert set(tags) == {"suite.test_a", "suite.test_b"}
    assert tags["suite.test_a"][str(canonical)] == (
        "file",
        str(obj_dir / "main.c.gcda@@suite.test_a"),
    )
    assert list(tags["suite.test_b"]) == [str(canonical)]


def test_retrieve_tagged_gcov_data(tmp_path):
    log = tmp_path / "handler.log"
    log.write_text(
        "boot noise\n"
        "GCOV_COVERAGE_DUMP_START suite.test_a\n"
        "*/work/foo.gcda<0a0b\n"
        "GCOV_COVERAGE_DUMP_END\n"
        # An untagged block must be ignored (no per-test attribution).
        "GCOV_COVERAGE_DUMP_START\n"
        "*/work/foo.gcda<ffff\n"
        "GCOV_COVERAGE_DUMP_END\n"
        "GCOV_COVERAGE_DUMP_START suite.test_b\n"
        "*/work/foo.gcda<0c0d\n"
        "*/work/bar.gcda<0e0f\n"
        "GCOV_COVERAGE_DUMP_END\n"
    )

    tags = retrieve_tagged_gcov_data(str(log))

    assert set(tags) == {"suite.test_a", "suite.test_b"}
    assert tags["suite.test_a"]["/work/foo.gcda"] == [bytes.fromhex("0a0b")]
    assert tags["suite.test_b"]["/work/bar.gcda"] == [bytes.fromhex("0e0f")]


def test_materialize_canonical_gcda(tmp_path):
    # From raw bytes.
    dst = tmp_path / "sub" / "out.gcda"
    materialize_canonical_gcda(str(dst), ("bytes", b"\x01\x02"))
    assert dst.read_bytes() == b"\x01\x02"

    # From an existing file.
    src = tmp_path / "src.gcda"
    src.write_bytes(b"\x03\x04")
    dst2 = tmp_path / "copy.gcda"
    materialize_canonical_gcda(str(dst2), ("file", str(src)))
    assert dst2.read_bytes() == b"\x03\x04"


def _write_info(path, tn, records):
    lines = [f"TN:{tn}"]
    for sf, das in records.items():
        lines.append(f"SF:{sf}")
        lines += [f"DA:{ln},{hits}" for ln, hits in das]
        lines.append("end_of_record")
    path.write_text("\n".join(lines) + "\n")


def test_build_test_matrix(tmp_path):
    base = tmp_path / "work"
    base.mkdir()
    info_a = tmp_path / "a.info"
    info_b = tmp_path / "b.info"
    # test_a hits foo.c:10; foo.c:11 is present but uncovered (0 hits).
    # bar.c lives under tests/ and must be filtered out of the matrix.
    _write_info(
        info_a,
        "scn.test_a",
        {
            str(base / "foo.c"): [(10, 1), (11, 0)],
            str(base / "tests" / "bar.c"): [(5, 1)],
        },
    )
    _write_info(
        info_b,
        "scn.test_b",
        {
            str(base / "foo.c"): [(10, 1), (12, 1)],
        },
    )

    out = tmp_path / "matrix.json"
    returned = build_test_matrix([str(info_a), str(info_b)], str(out), base_dir=str(base))
    matrix = json.loads(out.read_text())
    # The builder both writes the JSON and returns the matrix for reuse.
    assert returned == matrix

    by_line = matrix["by_line"]
    assert set(by_line) == {"foo.c"}  # tests/bar.c filtered out
    assert by_line["foo.c"]["10"] == ["scn.test_a", "scn.test_b"]
    assert by_line["foo.c"]["12"] == ["scn.test_b"]
    assert "11" not in by_line["foo.c"]  # uncovered line excluded

    by_test = matrix["by_test"]
    assert by_test["scn.test_a"] == {"foo.c": [10]}
    assert by_test["scn.test_b"] == {"foo.c": [10, 12]}
    # bar.c under tests/ is absent from every view.
    assert all("bar.c" not in os.path.basename(k) for k in by_line)


def test_write_union_tracefile(tmp_path):
    # Two per-test tracefiles over the same file; the union sums counts, keeps
    # a single empty TN, and carries no function records.
    a = tmp_path / "a.info"
    a.write_text("TN:t_a\nSF:/w/foo.c\nDA:10,1\nDA:11,0\nBRDA:10,0,0,1\nend_of_record\n")
    b = tmp_path / "b.info"
    b.write_text("TN:t_b\nSF:/w/foo.c\nDA:10,2\nDA:12,4\nBRDA:10,0,0,3\nend_of_record\n")
    out = tmp_path / "union.info"
    write_union_tracefile([str(a), str(b)], str(out))
    lines = out.read_text().splitlines()

    assert lines[0] == "TN:"  # single, empty test name
    assert not any(line.startswith("FN") for line in lines)
    assert "DA:10,3" in lines  # 1 + 2
    assert "DA:12,4" in lines
    assert "DA:11,0" in lines
    assert "BRDA:10,0,0,4" in lines  # 1 + 3
    assert "LF:3" in lines and "LH:2" in lines  # 10 and 12 hit, 11 not


def test_merge_test_matrices(tmp_path):
    m1 = tmp_path / "m1.json"
    m1.write_text(
        json.dumps(
            {
                "by_line": {"foo.c": {"10": ["scnA.t1"]}},
                "by_test": {"scnA.t1": {"foo.c": [10]}},
            }
        )
    )
    m2 = tmp_path / "m2.json"
    m2.write_text(
        json.dumps(
            {
                "by_line": {"foo.c": {"10": ["scnB.t1"], "20": ["scnB.t2"]}},
                "by_test": {"scnB.t1": {"foo.c": [10]}, "scnB.t2": {"foo.c": [20]}},
            }
        )
    )
    out = tmp_path / "merged.json"
    merged = merge_test_matrices([str(m1), str(m2)], str(out))

    # Line 10 covered by tests from both instances; union is sorted+deduped.
    assert merged["by_line"]["foo.c"]["10"] == ["scnA.t1", "scnB.t1"]
    assert merged["by_line"]["foo.c"]["20"] == ["scnB.t2"]
    assert set(merged["by_test"]) == {"scnA.t1", "scnB.t1", "scnB.t2"}
    assert json.loads(out.read_text()) == merged


def test_gcov_json_to_tracefile():
    # Two concatenated gcov --stdout objects, and a line (11) reported twice
    # with different counts (its max must win) and with branch data.
    text = (
        json.dumps(
            {
                "current_working_directory": "/w",
                "files": [
                    {
                        "file": "/w/foo.c",
                        "lines": [
                            {"line_number": 10, "count": 3, "branches": []},
                            {
                                "line_number": 11,
                                "count": 0,
                                "branches": [{"count": 0}, {"count": 2}],
                            },
                            {"line_number": 11, "count": 5, "branches": []},
                        ],
                    }
                ],
            }
        )
        + "\n"
        + json.dumps(
            {
                "files": [
                    {
                        "file": "/w/bar.c",
                        "lines": [{"line_number": 1, "count": 0, "branches": []}],
                    }
                ],
            }
        )
    )

    tf = gcov_json_to_tracefile(text, "scn.test_a")
    lines = tf.splitlines()

    # Test name is reduced to lcov's accepted character set (no dots).
    assert lines[0] == "TN:scn_test_a"
    assert "SF:/w/foo.c" in lines
    assert "SF:/w/bar.c" in lines
    # function records are intentionally not emitted
    assert not any(line.startswith("FN") for line in lines)
    # line 11 reported twice -> highest count wins
    assert "DA:11,5" in lines
    assert "DA:10,3" in lines
    # branch records from the first line-11 entry
    assert "BRDA:11,0,0,0" in lines
    assert "BRDA:11,0,1,2" in lines
    # foo.c: 2 lines found, both hit
    foo = tf.split("SF:/w/foo.c", 1)[1]
    assert "LF:2" in foo and "LH:2" in foo
    # bar.c: 1 line found, none hit
    bar = tf.split("SF:/w/bar.c", 1)[1]
    assert "LF:1" in bar and "LH:0" in bar


def test_llvm_cov_capture_data(tmp_path):
    tool = LlvmCov()

    (tmp_path / LLVM_PROFRAW_FILE).touch()
    with mock.patch("subprocess.call", return_value=0) as call:
        assert tool.capture_data(str(tmp_path))

    assert call.call_args.args[0] == [
        "llvm-profdata",
        "merge",
        "-sparse",
        str(tmp_path / LLVM_PROFRAW_FILE),
        "-o",
        str(tmp_path / LLVM_PROFDATA_FILE),
    ]


def test_llvm_cov_generate(tmp_path):
    def fake_call(cmd, stdout=None, **kwargs):
        if "-summary-only" in cmd:
            totals = {"lines": {"count": 4, "covered": 1, "percent": 25}}
            stdout.write(json.dumps({"data": [{"totals": totals}]}))
        return 0

    tool = LlvmCov()
    tool.base_dir = "/zephyr"
    tool.coverage_capture = False
    tool.add_ignore_directory("tests")
    for name in ["a", "b", "not_run"]:
        build_dir = tmp_path / name
        (build_dir / "zephyr").mkdir(parents=True)
        (build_dir / "zephyr" / "zephyr.exe").touch()
        if name != "not_run":
            (build_dir / LLVM_PROFDATA_FILE).touch()
        tool.instances[name] = SimpleNamespace(
            build_dir=str(build_dir), handler=None, sysbuild=False
        )

    with (
        mock.patch("subprocess.call", side_effect=fake_call) as call,
        open(tmp_path / "coverage.log", "w") as coveragelog,
    ):
        ret, reports = tool._generate(str(tmp_path), coveragelog)

    assert ret == 0
    assert reports["summary"] == str(tmp_path / "coverage_summary.json")
    # The profiles are merged, then one llvm-cov command runs for each of the
    # default HTML report and the summary.
    commands = [c.args[0] for c in call.call_args_list]
    assert [cmd[:2] for cmd in commands] == [
        ["llvm-profdata", "merge"],
        ["llvm-cov", "show"],
        ["llvm-cov", "export"],
    ]
    profiles = (tmp_path / "coverage" / "profiles.txt").read_text().split()
    assert profiles == [str(tmp_path / n / LLVM_PROFDATA_FILE) for n in ["a", "b"]]
    # Only the binaries of the tests with a profile are passed to llvm-cov.
    assert (tmp_path / "coverage" / "llvm-cov.rsp").read_text().split() == [
        f"-instr-profile={tmp_path / LLVM_PROFDATA_FILE}",
        "-ignore-filename-regex=/tests/",
        str(tmp_path / "a" / "zephyr" / "zephyr.exe"),
        "-object",
        str(tmp_path / "b" / "zephyr" / "zephyr.exe"),
        "/zephyr",
    ]


def test_llvm_cov_generate_not_run(tmp_path, caplog):
    tool = LlvmCov()
    tool.coverage_capture = True
    tool.coverage_report = True
    tool.coverage_per_instance = True
    tool.instances["a"] = SimpleNamespace(build_dir=str(tmp_path), handler=None, sysbuild=False)

    # A test which did not run leaves no profile: not an error, and no report.
    with mock.patch("subprocess.call") as call, caplog.at_level(logging.DEBUG, logger="twister"):
        assert tool.generate(str(tmp_path)) == (True, {})

    call.assert_not_called()
    assert "report generated" not in caplog.text


def test_choose_llvm_tools(tmp_path, monkeypatch):
    instances = {}
    for name in ["gcc", "clang"]:
        bin_dir = tmp_path / name / "bin"
        bin_dir.mkdir(parents=True)
        for tool in ["cc", "llvm-cov", "llvm-profdata"]:
            (bin_dir / tool).touch(mode=0o755)
        build_dir = tmp_path / name / "build"
        build_dir.mkdir()
        (build_dir / "CMakeCache.txt").write_text(f"CMAKE_C_COMPILER:FILEPATH={bin_dir / 'cc'}\n")
        instances[name] = SimpleNamespace(build_dir=str(build_dir))
    monkeypatch.delenv("LLVM_TOOLCHAIN_PATH", raising=False)

    # Without a profile the first build names the tools.
    gcc_bin = tmp_path / "gcc" / "bin"
    assert choose_llvm_tools(instances) == (
        str(gcc_bin / "llvm-cov"),
        str(gcc_bin / "llvm-profdata"),
    )

    # The build which wrote a profile is the one Clang compiled.
    (tmp_path / "clang" / "build" / LLVM_PROFRAW_FILE).touch()
    clang_bin = tmp_path / "clang" / "bin"
    assert choose_llvm_tools(instances) == (
        str(clang_bin / "llvm-cov"),
        str(clang_bin / "llvm-profdata"),
    )


def test_llvm_cov_generate_no_profiles(tmp_path):
    tool = LlvmCov()
    tool.coverage_capture = False
    tool.instances["a"] = SimpleNamespace(build_dir=str(tmp_path), handler=None, sysbuild=False)

    with mock.patch("subprocess.call") as call, open(tmp_path / "coverage.log", "w") as coveragelog:
        ret, reports = tool._generate(str(tmp_path), coveragelog)

    assert ret != 0
    assert reports == {}
    call.assert_not_called()
