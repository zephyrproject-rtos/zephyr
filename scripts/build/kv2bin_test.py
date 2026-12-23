# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

import subprocess
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).parent))
from kv2bin import pack  # noqa: E402


def test_pack_layout():
    text = b"# comment\n\n  a=1 \r\n\tb=two\n#c=3\nd=\n"
    assert pack(text) == b"a=1\0b=two\0d=\0\0"


@pytest.mark.parametrize("align", [1, 2, 4, 8])
def test_pack_align(align):
    block = pack(b"key=value\n", align)
    assert len(block) % align == 0
    assert block.rstrip(b"\0") == b"key=value"


def test_pack_empty():
    assert pack(b"# only a comment\n", 4) == b"\0\0\0\0"


def test_pack_rejects_line_without_pair():
    with pytest.raises(ValueError, match="line 2"):
        pack(b"a=1\nbogus\n")


def test_cli(tmp_path):
    src = tmp_path / "in.txt"
    dst = tmp_path / "out.bin"
    src.write_bytes(b"a=1\nb=2")
    subprocess.run(
        [sys.executable, str(Path(__file__).parent / "kv2bin.py"), "-f", src, "-o", dst, "-a", "4"],
        check=True,
    )
    assert dst.read_bytes() == b"a=1\0b=2\0\0\0\0\0"


def test_cli_error(tmp_path):
    src = tmp_path / "in.txt"
    src.write_bytes(b"bogus\n")
    res = subprocess.run(
        [sys.executable, str(Path(__file__).parent / "kv2bin.py"), "-f", src, "-o", tmp_path / "o"],
        capture_output=True,
    )
    assert res.returncode != 0
    assert b"line 1" in res.stderr
