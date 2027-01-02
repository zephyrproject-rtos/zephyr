# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

import importlib
import struct
from io import BytesIO
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import Mock

import pytest
from elftools.elf.sections import ARMAttributesSection
from elftools.elf.structs import ELFStructs


@pytest.fixture
def arm(monkeypatch):
    monkeypatch.syspath_prepend(str(Path(__file__).resolve().parents[1]))
    return importlib.import_module("gdbstubs.arch.arm_cortex_m")


def make_stub(arm, profile, version=2, section_present=True):
    # AEABI file attributes: Tag_CPU_arch = v7, followed by Tag_CPU_arch_profile.
    attributes = b"\x06\x0a"
    if profile is not None:
        attributes += b"\x07" + bytes([profile])
    file_attributes = b"\x01" + struct.pack("<I", 5 + len(attributes)) + attributes
    vendor = b"aeabi\x00"
    data = b"A" + struct.pack("<I", 4 + len(vendor) + len(file_attributes))
    data += vendor + file_attributes
    structs = ELFStructs(little_endian=True, elfclass=32)
    structs.create_basic_structs()
    structs.create_advanced_structs()
    section = ARMAttributesSection(
        {"sh_flags": 0, "sh_offset": 0, "sh_size": len(data), "sh_addralign": 1},
        ".ARM.attributes",
        SimpleNamespace(stream=BytesIO(data), structs=structs),
    )
    elf = Mock()
    elf.get_section_by_name.return_value = section if section_present else None
    elffile = SimpleNamespace(
        elf=elf, get_memory_regions=list, has_kernel_thread_info=lambda: False
    )
    count = {1: 9, 2: 17, 3: 19}[version]
    arch_data = {"hdr_ver": version, "data": struct.pack(f"<{count}I", *range(count))}
    logfile = SimpleNamespace(get_arch_data=lambda: arch_data, get_memory_regions=list)
    return arm.GdbStub_ARM_CortexM(logfile, elffile)


@pytest.mark.parametrize("profile", [ord("A"), ord("R"), ord("M"), 0, None])
@pytest.mark.parametrize("version", [1, 2, 3])
def test_register_packet(arm, profile, version):
    stub = make_stub(arm, profile, version)
    packets = []
    stub.put_gdb_packet = packets.append
    stub.handle_register_group_read_packet()

    # Architecture blocks store r0-r3, r12, lr, pc, PSR, sp, then r4-r11.
    expected = struct.pack("<4I", 0, 1, 2, 3).hex().encode()
    if version == 1:
        expected += b"x" * 64
    else:
        expected += struct.pack("<8I", *range(9, 17)).hex().encode()
    expected += struct.pack("<4I", 4, 8, 5, 6).hex().encode()
    if profile in (ord("A"), ord("R")):
        expected += b"x" * 200
    expected += struct.pack("<I", 7).hex().encode()
    assert packets == [expected]


def test_missing_attributes_preserves_cortex_m_layout(arm):
    stub = make_stub(arm, ord("A"), section_present=False)
    packets = []
    stub.put_gdb_packet = packets.append
    stub.handle_register_group_read_packet()
    values = [0, 1, 2, 3, *range(9, 17), 4, 8, 5, 6, 7]
    assert packets == [struct.pack("<17I", *values).hex().encode()]


@pytest.mark.parametrize("profile,length", [(ord("A"), 336), (ord("R"), 336), (ord("M"), 136)])
def test_unavailable_registers(arm, profile, length):
    stub = make_stub(arm, profile)
    packets = []
    stub.put_gdb_packet = packets.append
    stub.send_registers_packet({})
    assert packets == [b"x" * length]


@pytest.mark.parametrize("profile", [ord("A"), ord("R"), ord("M")])
def test_current_thread_uses_same_packet_layout(arm, profile):
    stub = make_stub(arm, profile)
    packets = []
    stub.put_gdb_packet = packets.append
    stub.handle_register_group_read_packet()
    stub.elffile.has_kernel_thread_info = lambda: True
    stub.handle_register_group_read_packet()
    assert len(packets) == 2
    assert packets[0] == packets[1]
