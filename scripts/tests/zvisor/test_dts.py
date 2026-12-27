# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

import sys
from pathlib import Path

import pytest

ZEPHYR_BASE = Path(__file__).parents[3]
sys.path.insert(0, str(ZEPHYR_BASE / "scripts/dts/python-devicetree/src"))
sys.path.insert(0, str(ZEPHYR_BASE / "scripts"))

from devicetree import edtlib  # noqa: E402
from zvisor.dts import split  # noqa: E402
from zvisor.dts.validate import ZvisorError  # noqa: E402

BINDINGS = [str(ZEPHYR_BASE / "dts/bindings")]

HOST = """
/dts-v1/;

/ {
	#address-cells = <1>;
	#size-cells = <1>;
	interrupt-parent = <&gic>;

	chosen { zephyr,sram = &sram; };

	cpus {
		#address-cells = <1>;
		#size-cells = <0>;
		cpu0: cpu@0 { compatible = "arm,cortex-a53"; reg = <0>; };
		cpu1: cpu@1 { compatible = "arm,cortex-a53"; reg = <1>; };
		cpu2: cpu@2 { compatible = "arm,cortex-a53"; reg = <2>; };
	};

	gic: interrupt-controller@8000000 {
		compatible = "arm,gic-v3", "arm,gic";
		reg = <0x8000000 0x10000 0x80a0000 0x60000>;
		interrupt-controller;
		#interrupt-cells = <4>;
		#address-cells = <0>;
	};

	clk: clk { compatible = "fixed-clock"; clock-frequency = <24000000>; #clock-cells = <0>; };

	uart0: serial@9000000 {
		compatible = "arm,pl011";
		reg = <0x9000000 0x1000>;
		interrupts = <0 1 2 160>;
		clocks = <&clk>;
	};

	uart1: serial@9001000 {
		compatible = "arm,pl011";
		reg = <0x9001000 0x1000>;
		interrupts = <0 2 2 160>;
		clocks = <&clk>;
		status = "disabled";
	};

	sram: memory@40000000 { compatible = "mmio-sram"; reg = <0x40000000 0x4000000>; };

	reserved-memory {
		#address-cells = <1>;
		#size-cells = <1>;
		ranges;
		mem0: memory@46000000 { reg = <0x46000000 0x200000>; };
		mem1: memory@46200000 { reg = <0x46200000 0x200000>; };
		extra0: memory@46500000 { reg = <0x46500000 0x10000>; };
		shared: memory@46400000 { reg = <0x46400000 0x10000>; };
	};

	zvisor {
		compatible = "zephyr,zvisor";
		#address-cells = <1>;
		#size-cells = <0>;
"""

VM = """
		vm{id}: vm@{id} {{
			compatible = "zephyr,zvisor-vm";
			reg = <{id}>;
			#address-cells = <1>;
			#size-cells = <1>;
			interrupt-parent = <&vm{id}_gic>;
			zephyr,zvisor-vcpus = <&vm{id}_cpu &{cpu}>;
			zephyr,zvisor-memory = <&vm{id}_ram &{memory}>;
			zephyr,zvisor-shared-memory = <&vm{id}_shared &shared>;
			zephyr,zvisor-virtual = <&vm{id}_gic>;

			config {{ zephyr,sram = <&vm{id}_ram>; }};

			cpus {{
				#address-cells = <1>;
				#size-cells = <0>;
				vm{id}_cpu: cpu@0 {{ compatible = "arm,cortex-a53"; reg = <0>; }};
			}};

			vm{id}_gic: interrupt-controller@8000000 {{
				compatible = "arm,gic-v3", "arm,gic";
				reg = <0x8000000 0x10000 0x80a0000 0x20000>;
				interrupt-controller;
				#interrupt-cells = <4>;
				#address-cells = <0>;
			}};

			vm{id}_clk: clk {{
				compatible = "fixed-clock";
				clock-frequency = <24000000>;
				#clock-cells = <0>;
			}};

			vm{id}_ram: memory@80000000 {{
				compatible = "mmio-sram";
				reg = <0x80000000 0x200000>;
			}};

			vm{id}_shared: memory@90000000 {{
				compatible = "mmio-sram";
				reg = <0x90000000 0x10000>;
			}};
		}};
"""

HOST_DTS = (
    HOST
    + VM.format(id=0, cpu="cpu1", memory="mem0")
    + VM.format(id=1, cpu="cpu2", memory="mem1")
    + "\t};\n};\n"
)

UART = """
&vm{id} {{
	zephyr,zvisor-passthrough = <&vm{id}_uart &{host}>;
	vm{id}_uart: serial@{address:x} {{
		compatible = "arm,pl011";
		reg = <{address:#x} 0x1000>;
		interrupts = <0 {irq} 2 160>;
		clocks = <&vm{id}_clk>;
	}};
}};
"""


def uart(vm=0, host="uart1", address=0xA000000, irq=7):
    return UART.format(id=vm, host=host, address=address, irq=irq)


def memory(vm, host):
    return f"&vm{vm} {{ zephyr,zvisor-memory = <&vm{vm}_ram &{host}>; }};"


def parse(tmp_path, dts):
    path = tmp_path / "host.dts"
    path.write_text(dts)
    return edtlib.EDT(str(path), BINDINGS)


def test_split(tmp_path):
    edt = parse(tmp_path, HOST_DTS + uart())
    host = split.split(edt, tmp_path / "out")

    # The host only has its own hardware
    assert not host.compat2nodes["zephyr,zvisor-vm"]
    assert len(host.compat2okay["arm,pl011"]) == 1
    assert len(host.compat2okay["arm,gic-v3"]) == 1

    # ZVisor writes hardware fingerprints and omits obsolete edt.pickle
    assert not (tmp_path / "out/edt.pickle").exists()
    fps = dict(
        line.split() for line in (tmp_path / "out/fingerprints.txt").read_text().splitlines()
    )
    assert set(fps) == {"0", "1"}
    assert fps["0"] != fps["1"]

    # Standard bindings also describe the guest, which has its own addresses and interrupts
    guest = edtlib.EDT(str(tmp_path / "out/vm0.dts"), BINDINGS)
    device = guest.label2node["vm0_uart"]
    assert device.path == "/serial@a000000"
    assert device.regs[0].addr == 0xA000000
    assert device.interrupts[0].data["irq"] == 7
    assert device.props["clocks"].val[0].controller.path == "/clk"
    assert guest.chosen_node("zephyr,sram").path == "/memory@80000000"
    assert not any(name.startswith("zephyr,zvisor-") for name in guest.get_node("/").props)

    # Generated VM table emits arch-neutral checks, sorted MMIO regions, and IRQ wiring
    inc = (tmp_path / "out/zvisor_vms.inc").read_text()
    assert "ZVISOR_ARCH_VCPU_CHECK(0x0ULL, 0x1ULL);" in inc
    assert "ZVISOR_ARCH_REGION_CHECK(0x80000000ULL, 0x46000000ULL, 0x200000ULL);" in inc
    assert "ZVISOR_ARCH_VDEV_CHECK(arm_gic_v3, 1U, 2U);" in inc
    assert "ZVISOR_ARCH_MMIO_REGION(0, arm_gic_v3, 0, 0x8000000ULL, 0x10000ULL)," in inc
    assert ".host_irq = DT_IRQN_BY_IDX(DT_PATH(serial_9001000), 0)," in inc
    assert ".passthroughs = NULL," in inc

    # Transitive binding includes (e.g. base.yaml) are recorded for incremental reconfiguration
    bindings = (tmp_path / "out/bindings.txt").read_text()
    assert "zephyr,zvisor-vm.yaml" in bindings
    assert "base.yaml" in bindings


def test_multi_private_and_spliced_memory(tmp_path):
    # Boot RAM is the second entry in zephyr,zvisor-memory, backed by two non-contiguous host regs
    # plus an unused third host reg that must be omitted from the generated table.
    extra = """
&mem0 {
	reg = <0x46000000 0x100000>, <0x46600000 0x100000>, <0x46800000 0x100000>;
};
&vm0 {
	zephyr,zvisor-memory = <&vm0_extra &extra0>, <&vm0_ram &mem0>;
	vm0_extra: memory@81000000 {
		compatible = "mmio-sram";
		reg = <0x81000000 0x10000>;
	};
};
"""
    edt = parse(tmp_path, HOST_DTS + extra)
    split.split(edt, tmp_path / "out")
    guest = edtlib.EDT(str(tmp_path / "out/vm0.dts"), BINDINGS)
    assert guest.chosen_node("zephyr,sram").path == "/memory@80000000"
    assert guest.label2node["vm0_extra"].regs[0].addr == 0x81000000

    inc = (tmp_path / "out/zvisor_vms.inc").read_text()
    assert ".boot_gpa = 0x80000000ULL," in inc
    assert ".boot_size = 0x200000ULL," in inc
    assert ".gpa = 0x80000000ULL, .hpa = 0x46000000ULL, .size = 0x100000ULL" in inc
    assert ".gpa = 0x80100000ULL, .hpa = 0x46600000ULL, .size = 0x100000ULL" in inc
    assert "0x46800000ULL" not in inc


@pytest.mark.parametrize(
    "change, error",
    [
        ("&vm1 { reg = <0>; };", "identifier 0 already belongs"),
        (
            '&{/cpus} { cpu_dup: cpu@99 { compatible = "arm,cortex-a53"; reg = <1>;'
            ' device_type = "cpu"; }; };'
            "&vm1 { zephyr,zvisor-vcpus = <&vm1_cpu &cpu_dup>; };",
            "CPU 0x1 already belongs to /zvisor/vm@0",
        ),
        (memory(1, "mem0"), "cannot be shared"),
        (
            "&vm1 { zephyr,zvisor-shared-memory = <&vm1_shared &mem0>; };",
            "cannot be shared",
        ),
        (
            "&mem0 { reg = <0x46000000 0x100000>, <0x46600000 0x80000>; };",
            "larger than",
        ),
        (
            "&mem0 { reg = <0x46000000 0x100000>, <0x46080000 0x100000>; };",
            "overlaps",
        ),
        ("&mem0 { reg = <0x43f00000 0x200000>; };", "is in the RAM of the host"),
        ("&mem0 { reg = <0x9000000 0x200000>; };", "overlaps /serial@9000000"),
        ("&mem0 { reg = <0x46500000 0x200000>; };", "overlaps /reserved-memory/memory@46500000"),
        (
            '&{/} { fw: fw@9020000 { compatible = "qemu,fw-cfg-mmio"; reg = <0x9020000 0x18>; };'
            ' fb { compatible = "qemu,ramfb"; firmware = <&fw>; memory-region = <&mem0>;'
            " width = <640>; height = <480>; }; };",
            "is used by host node /fb",
        ),
        (
            '&mem0 { zephyr,memory-region = "HOST_SEC"; };',
            "declares zephyr,memory-region for the host",
        ),
        ("&vm1_shared { reg = <0x90000000 0x8000>; };", "partially overlaps"),
        ("&vm0_shared { reg = <0x80100000 0x10000>; };", "overlaps"),
        ("&vm0 { config { zephyr,sram = <&vm0_shared>; }; };", "has to be a private memory"),
        (uart() + uart(vm=1), "overlaps"),
        (uart(host="uart0"), "has to be disabled in the host"),
        (uart() + "&uart1 { reg = <0x9000000 0x1000>; };", "overlaps"),
        (
            uart() + "&uart1 { reg = <0x46000000 0x1000>; };",
            "overlaps /reserved-memory/memory@46000000",
        ),
        ('&vm0_gic { status = "disabled"; };', "virtual device must be enabled"),
        (
            '&vm0 { vbad: vbad { #address-cells = <1>; #size-cells = <0>;'
            ' child@1 { compatible = "arm,gic-v3"; reg = <1>; }; };'
            ' zephyr,zvisor-virtual = <&vm0_gic &{/zvisor/vm@0/vbad/child@1}>; };',
            "virtual device has invalid reg entries",
        ),
    ],
)
def test_invalid(tmp_path, change, error):
    with pytest.raises((ZvisorError, edtlib.EDTError), match=error):
        split.split(parse(tmp_path, HOST_DTS + change), tmp_path / "out")


def test_fingerprints(tmp_path):
    # Identical VMs with different labels, VM paths, host CPUs and host RAM share one fingerprint.
    out = tmp_path / "out_same"
    split.split(parse(tmp_path, HOST_DTS), out)
    fps = dict(line.split() for line in (out / "fingerprints.txt").read_text().splitlines())
    assert fps["0"] == fps["1"]

    # Non-contiguous VM IDs and differing hardware produce distinct entries.
    dts = HOST_DTS + "&vm0 { reg = <2>; }; &vm1 { reg = <7>; };" + uart()
    out_diff = tmp_path / "out_diff"
    split.split(parse(tmp_path, dts), out_diff)
    fps_diff = dict(
        line.split() for line in (out_diff / "fingerprints.txt").read_text().splitlines()
    )
    assert set(fps_diff) == {"2", "7"}
    assert fps_diff["2"] != fps_diff["7"]


def test_disabled_vm_ignored_for_shared_memory(tmp_path):
    dts = (
        HOST_DTS + uart() + '&vm1 { status = "disabled";'
        ' dev@a000000 { compatible = "arm,pl011"; reg = <0xa000000 0x1000>;'
        " interrupt-parent = <&gic>; interrupts = <0 4 2 160>; clocks = <&clk>; }; };"
    )
    out = tmp_path / "out_disabled"
    out.mkdir()
    (out / "vm1.dts").write_text("stale")
    (out / "vm-backup.dts").write_text("keep")
    split.split(parse(tmp_path, dts), out)
    fps = dict(line.split() for line in (out / "fingerprints.txt").read_text().splitlines())
    assert set(fps) == {"0"}
    assert not (out / "vm1.dts").exists()
    assert (out / "vm-backup.dts").exists()
    assert "vm_1" not in (out / "zvisor_vms.inc").read_text()
