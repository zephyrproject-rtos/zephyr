# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

import importlib
import struct
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import Mock

import pytest


@pytest.fixture
def xtensa(monkeypatch):
    monkeypatch.syspath_prepend(str(Path(__file__).resolve().parents[1]))
    return importlib.import_module("gdbstubs.arch.xtensa")


def make_stub(xtensa, soc, toolchain, version=2, extra=b"", extra_valid=0, exccause=63):
    definition = xtensa.get_gdb_reg_definition(soc, toolchain)
    values = list(range(struct.calcsize(definition.ARCH_DATA_BLK_STRUCT_REGS) // 4))
    values[1] = exccause
    header = struct.pack("<BH", soc.value, version)
    if version != 1:
        header += bytes([toolchain.value])
    if version >= 3:
        header += struct.pack("<I", extra_valid)
    data = header + struct.pack(definition.ARCH_DATA_BLK_STRUCT_REGS, *values) + extra
    logfile = SimpleNamespace(get_arch_data=lambda: {"data": data}, get_memory_regions=list)
    elffile = SimpleNamespace(get_memory_regions=list)
    return xtensa.GdbStub_Xtensa(logfile, elffile)


@pytest.mark.parametrize("soc,toolchain", [(1, 1), (2, 1), (3, 1), (3, 2), (4, 1), (5, 1), (6, 1)])
@pytest.mark.parametrize(
    "version,extra_valid",
    [
        (1, 0),
        (2, 0),
        (3, 0),
        (3, 1),
        (3, 1 << 17),
        (3, (1 << 18) - 1),
        (3, (1 << 26) - 1),
        (4, 0),
        (4, (1 << 26) - 1),
    ],
)
def test_registers(xtensa, soc, toolchain, version, extra_valid):
    soc = xtensa.XtensaSoc(soc)
    toolchain = xtensa.XtensaToolchain(toolchain)
    extra = bytes(4 * extra_valid.bit_count())
    stub = make_stub(xtensa, soc, toolchain, version, extra, extra_valid)
    registers = stub.gdb_reg_def.RegNum
    assert stub.registers[registers.A0.value] == (6 if hasattr(registers, "SCOMPARE1") else 5)
    assert stub.registers[registers.WINDOWBASE.value] == 0
    assert stub.registers[registers.WINDOWSTART.value] == 1
    assert stub.gdb_signal == 6
    assert stub.extra_registers == {
        name: 0 for index, name in enumerate(xtensa.EXTRA_REGISTERS) if extra_valid & (1 << index)
    }
    assert stub.extra_valid == extra_valid
    for register in stub.gdb_reg_def.ExtraRegNum:
        if register.name in stub.extra_registers:
            assert stub.registers[register.value] == stub.extra_registers[register.name]
        else:
            assert register.value not in stub.registers


def test_extra_registers(xtensa, caplog):
    # Zero is a valid captured value; absent slots must not be presented as zero.
    extra = struct.pack("<3I", 7, 0, 0x12345678)
    with caplog.at_level("INFO", logger="gdbstub"):
        stub = make_stub(
            xtensa,
            xtensa.XtensaSoc.DC233C,
            xtensa.XtensaToolchain.ZEPHYR,
            3,
            extra,
            13,
        )
    assert stub.extra_registers == {"WINDOWBASE": 7, "THREADPTR": 0, "EPC1": 0x12345678}
    assert "EPC1: 0x12345678" in caplog.text
    # Actual window state cannot replace GDB's synthetic window for the saved A registers.
    assert stub.registers[stub.gdb_reg_def.RegNum.WINDOWBASE.value] == 0


@pytest.mark.parametrize("extra", [b"", bytes(8), bytes(16)])
def test_invalid_extra_length(xtensa, extra):
    with pytest.raises(struct.error):
        make_stub(
            xtensa,
            xtensa.XtensaSoc.DC233C,
            xtensa.XtensaToolchain.ZEPHYR,
            3,
            extra,
            13,
        )


@pytest.mark.parametrize("soc,toolchain", [(1, 1), (2, 1), (3, 1), (5, 1), (6, 1)])
@pytest.mark.parametrize("extra_valid", [0, 13])
def test_windows(xtensa, soc, toolchain, extra_valid):
    # Version 4 appends the window state and AR registers of a syscall frame.
    num_aregs = 32 if soc in (1, 6) else 64
    ar = [0x1000 + index for index in range(num_aregs)]
    extra = bytes(4 * extra_valid.bit_count())
    windows = struct.pack(f"<{num_aregs + 2}I", 5, 0x61, *ar)
    stub = make_stub(
        xtensa,
        xtensa.XtensaSoc(soc),
        xtensa.XtensaToolchain(toolchain),
        4,
        extra + windows,
        extra_valid,
    )
    registers = stub.gdb_reg_def.RegNum
    assert stub.registers[registers.WINDOWBASE.value] == 5
    assert stub.registers[registers.WINDOWSTART.value] == 0x61
    assert stub.registers[registers.A0.value] == (6 if hasattr(registers, "SCOMPARE1") else 5)
    for index, value in enumerate(ar):
        assert stub.registers[stub.gdb_reg_def.AR0 + index] == value
    packets = []
    stub.put_gdb_packet = packets.append
    stub.handle_register_single_read_packet(f"p{stub.gdb_reg_def.AR0 + 20:x}".encode())
    assert packets.pop() == struct.pack("<I", ar[20]).hex().encode()


def test_windows_xcc(xtensa):
    # Without known AR register numbers, the synthetic window state is kept.
    windows = struct.pack("<66I", 5, 0x61, *range(64))
    stub = make_stub(xtensa, xtensa.XtensaSoc(3), xtensa.XtensaToolchain(2), 4, windows)
    assert stub.windows[:2] == (5, 0x61)
    assert stub.registers[stub.gdb_reg_def.RegNum.WINDOWBASE.value] == 0
    assert stub.registers[stub.gdb_reg_def.RegNum.WINDOWSTART.value] == 1


@pytest.mark.parametrize(
    "windows",
    [
        bytes(4),
        bytes(8),
        bytes(4 * 34 + 2),
        struct.pack("<34I", 8, 1, *range(32)),
        struct.pack("<34I", 0, 1 << 8, *range(32)),
    ],
)
def test_invalid_windows(xtensa, windows):
    with pytest.raises(ValueError, match="Invalid Xtensa register window block"):
        make_stub(xtensa, xtensa.XtensaSoc.DC233C, xtensa.XtensaToolchain.ZEPHYR, 4, windows)


@pytest.mark.parametrize("bit", [26, 31])
def test_unknown_extra_slot(xtensa, bit):
    with pytest.raises(ValueError, match="Unknown Xtensa extra register slots"):
        make_stub(
            xtensa,
            xtensa.XtensaSoc.DC233C,
            xtensa.XtensaToolchain.ZEPHYR,
            3,
            extra_valid=1 << bit,
        )


def test_values_without_valid_bits(xtensa):
    with pytest.raises(struct.error):
        make_stub(xtensa, xtensa.XtensaSoc.DC233C, xtensa.XtensaToolchain.ZEPHYR, 3, bytes(4))


def test_truncated_validity_bitmap(xtensa):
    data = struct.pack("<BHB", 6, 3, 1) + bytes(3)
    logfile = SimpleNamespace(get_arch_data=lambda: {"data": data}, get_memory_regions=list)
    elffile = SimpleNamespace(get_memory_regions=list)
    with pytest.raises(struct.error):
        xtensa.GdbStub_Xtensa(logfile, elffile)


@pytest.mark.parametrize(
    "soc,toolchain,threadptr,epc1,excsave1,interrupt,intenable,epc1_offset,interrupt_offset",
    [
        (1, 1, None, 51, 65, 72, 75, 204, 288),
        (2, 1, 74, 116, 130, 138, 141, 464, 552),
        (3, 1, 75, 121, 135, 143, 146, 564, 652),
        (3, 2, 0x3E7, 0x2B1, 0x2D1, 0x2E2, 0x2E4, None, None),
        (4, 1, 71, 82, 96, 104, 107, 328, 416),
        (5, 1, 74, 139, 153, 161, 164, 532, 740),
        (6, 1, 43, 66, 80, 88, 91, 264, 352),
    ],
)
def test_gdb_extra_packets(
    xtensa,
    soc,
    toolchain,
    threadptr,
    epc1,
    excsave1,
    interrupt,
    intenable,
    epc1_offset,
    interrupt_offset,
):
    # GDB numbers and packet offsets come from the public toolchain xtensa-config.c files.
    stub = make_stub(
        xtensa,
        xtensa.XtensaSoc(soc),
        xtensa.XtensaToolchain(toolchain),
        3,
        struct.pack("<8I", 7, 0x80, 0, 0x12345678, 0x87654321, 0x400, 0x440, 0x2),
        (1 << 0) | (1 << 1) | (1 << 2) | (1 << 3) | (1 << 17) | (1 << 18) | (1 << 19) | (1 << 20),
    )
    packets = []
    stub.put_gdb_packet = packets.append
    stub.handle_register_single_read_packet(f"p{epc1:x}".encode())
    assert packets.pop() == b"78563412"
    stub.handle_register_single_read_packet(f"p{excsave1:x}".encode())
    assert packets.pop() == b"21436587"
    stub.handle_register_single_read_packet(f"p{interrupt:x}".encode())
    assert packets.pop() == b"00040000"
    stub.handle_register_single_read_packet(f"p{intenable:x}".encode())
    assert packets.pop() == b"40040000"
    # Banked interrupt registers are decoded but have no GDB register number.
    assert stub.extra_registers["INTERRUPT1"] == 0x2
    if threadptr is not None:
        stub.handle_register_single_read_packet(f"p{threadptr:x}".encode())
        assert packets.pop() == b"00000000"
    # EPC2 exists in each mapping, but this capture did not include it.
    stub.handle_register_single_read_packet(f"p{epc1 + 1:x}".encode())
    assert packets.pop() == b"xxxxxxxx"
    for name, value in (("WINDOWBASE", 0), ("WINDOWSTART", 1)):
        number = getattr(stub.gdb_reg_def.RegNum, name).value
        stub.handle_register_single_read_packet(f"p{number:x}".encode())
        assert packets.pop() == struct.pack("<I", value).hex().encode()
    stub.handle_register_group_read_packet()
    packet = packets.pop()
    assert len(packet) == min(
        (max(r.value for r in stub.gdb_reg_def.RegNum) + 1) * 8,
        stub.gdb_reg_def.SOC_GDB_GPKT_BIN_SIZE * 2,
    )
    if epc1_offset is not None and epc1_offset * 2 < len(packet):
        assert packet[epc1_offset * 2 : (epc1_offset + 4) * 2] == b"78563412"
        assert packet[(epc1_offset + 4) * 2 : (epc1_offset + 8) * 2] == b"xxxxxxxx"
    if threadptr is not None and threadptr * 8 < len(packet):
        assert packet[threadptr * 8 : (threadptr + 1) * 8] == b"00000000"
    if interrupt_offset is not None and interrupt_offset * 2 < len(packet):
        assert packet.find(b"00040000") == interrupt_offset * 2
    else:
        assert b"00040000" not in packet


@pytest.mark.parametrize("version", [1, 2, 3])
def test_missing_extra_registers_in_gdb(xtensa, version):
    stub = make_stub(xtensa, xtensa.XtensaSoc.DC233C, xtensa.XtensaToolchain.ZEPHYR, version)
    packets = []
    stub.put_gdb_packet = packets.append
    stub.handle_register_single_read_packet(b"p42")  # EPC1
    assert packets.pop() == b"xxxxxxxx"
    stub.handle_register_group_read_packet()
    assert packets.pop()[66 * 8 : 67 * 8] == b"xxxxxxxx"


@pytest.mark.parametrize("soc,version", [(2, 1), (6, 2), (6, 3)])
@pytest.mark.parametrize(
    "cause,signal",
    [
        (0, 4),
        *((cause, 7) for cause in (1, 2, 4, 5, 9, 12, 13, 64)),
        *((cause, 11) for cause in (3, 8, 14, 15, 16, 17, 18, 20, 24, 25, 26, 28, 29)),
        *((cause, 8) for cause in (6, *range(32, 40))),
        (63, 6),
    ],
)
def test_stop_signal(xtensa, soc, version, cause, signal):
    stub = make_stub(
        xtensa, xtensa.XtensaSoc(soc), xtensa.XtensaToolchain.ZEPHYR, version, exccause=cause
    )
    assert stub.exception_code == cause
    stub.socket = Mock()
    stub.handle_signal_query_packet()
    packet = f"S{signal:02X}".encode()
    stub.socket.send.assert_called_once_with(b"$" + packet + f"#{sum(packet) % 256:02X}".encode())
