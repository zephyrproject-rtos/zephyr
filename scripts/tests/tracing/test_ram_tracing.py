#!/usr/bin/env python3
#
# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
#
# SPDX-License-Identifier: Apache-2.0
"""Tests for circular RAM-backend trace reconstruction."""

import struct

import pytest
import trace_viewer


def make_state(size, head, tail, used, wrapped=1, byte_order="<"):
    """Build the debugger-visible ram_tracing_state representation."""
    return struct.pack(
        byte_order + "IIIIIB3x",
        trace_viewer.RAM_STATE_MAGIC,
        size,
        head,
        tail,
        used,
        wrapped,
    )


def test_reassembles_unwrapped_records():
    ram = bytearray(32)
    ram[0:5] = b"\x03\x00one"
    ram[5:10] = b"\x03\x00two"

    state = make_state(len(ram), head=10, tail=0, used=10, wrapped=0)

    assert trace_viewer.reassemble_ram_trace(ram, state) == b"onetwo"


def test_reassembles_wrapped_records_with_explicit_padding():
    ram = bytearray(16)
    ram[8:12] = b"\x02\x00ab"
    ram[12:14] = b"\x00\x00"
    ram[0:5] = b"\x03\x00cde"

    state = make_state(len(ram), head=5, tail=8, used=13)

    assert trace_viewer.reassemble_ram_trace(ram, state) == b"abcde"


def test_reassembles_wrapped_records_with_implicit_padding():
    ram = bytearray(16)
    ram[10:15] = b"\x03\x00old"
    ram[0:5] = b"\x03\x00new"

    state = make_state(len(ram), head=5, tail=10, used=11)

    assert trace_viewer.reassemble_ram_trace(ram, state) == b"oldnew"


def test_detects_big_endian_state_from_magic():
    ram = bytearray(16)
    ram[0:6] = b"\x04\x00data"
    state = make_state(len(ram), head=6, tail=0, used=6, wrapped=0, byte_order=">")

    assert trace_viewer.reassemble_ram_trace(ram, state) == b"data"


@pytest.mark.parametrize(
    "state, message",
    [
        (b"short", "too short"),
        (b"bad!" + bytes(20), "magic"),
        (make_state(17, head=0, tail=0, used=0), "dump contains"),
        (make_state(16, head=16, tail=0, used=0), "out-of-range"),
    ],
)
def test_rejects_invalid_state(state, message):
    with pytest.raises(ValueError, match=message):
        trace_viewer.reassemble_ram_trace(bytes(16), state)


def test_rejects_state_that_does_not_end_at_head():
    ram = bytearray(16)
    ram[0:5] = b"\x03\x00one"
    state = make_state(len(ram), head=6, tail=0, used=5, wrapped=0)

    with pytest.raises(ValueError, match="expected head 6"):
        trace_viewer.reassemble_ram_trace(ram, state)
