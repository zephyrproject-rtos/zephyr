# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

# Check the architecture-independent resource topology of ZVisor virtual machines.

from itertools import combinations
from typing import NamedTuple


class ZvisorError(Exception):
    pass


class Window(NamedTuple):
    start: int
    end: int
    node: object

    def overlaps(self, other):
        return self.start < other.end and other.start < self.end


def windows(node):
    """Address ranges of the registers or the memory of a node"""
    return [Window(reg.addr, reg.addr + reg.size, node) for reg in node.regs if reg.size]


def memory_slices(guest, memory):
    """Split a guest memory node across consecutive reg entries of its /reserved-memory node"""
    if memory.parent.path != "/reserved-memory" or not memory.regs:
        raise ZvisorError(f"{guest.path}: {memory.path} is not a region of /reserved-memory")
    if len(guest.regs) != 1 or not guest.regs[0].size:
        raise ZvisorError(f"{guest.path}: must have a single non-empty reg entry")

    remaining = guest.regs[0].size
    gpa = guest.regs[0].addr
    slices = []
    for reg in memory.regs:
        if reg.size == 0 or remaining == 0:
            continue
        take = min(reg.size, remaining)
        slices.append((gpa, reg.addr, take))
        gpa += take
        remaining -= take
    if remaining > 0:
        raise ZvisorError(f"{guest.path}: larger than {memory.path}")
    return slices


def pairs(vm, name):
    """(guest, host) nodes of a mapping property"""
    nodes = vm.props[name].val if name in vm.props else []
    if len(nodes) % 2 != 0:
        raise ZvisorError(f"{vm.path}: {name} is a list of <&guest &host> pairs")
    return list(zip(nodes[::2], nodes[1::2], strict=True))


def hardware(node):
    """Enabled nodes below a node"""
    for child in node.children.values():
        if child.status == "okay":
            yield child
            yield from hardware(child)


def is_memory_mapped(node):
    """Check whether a node's reg entries are physical addresses in the CPU address space"""
    if not node.regs or node.on_bus is not None:
        return False
    parent = node.parent
    while parent and parent.path != "/":
        if parent.path in ("/cpus", "/reserved-memory") or parent.buses:
            return False
        if "ranges" not in parent._node.props and not (
            parent.regs and "interrupt-controller" in parent._node.props
        ):
            return False
        parent = parent.parent
    return True


def check_disjoint(all_windows, message):
    for a, b in combinations(all_windows, 2):
        if a.overlaps(b):
            raise ZvisorError(f"{a.node.path}: {message} {b.node.path}")


class Host:
    """Physical resources, and the virtual machines they belong to"""

    def __init__(self, edt, vms):
        self.owners = {}
        self.private_memory = []
        self.shared_memory = []
        self.shared_mappings = []
        self.devices = []
        containers = edt.compat2nodes.get("zephyr,zvisor", [])
        self.zvisor_paths = {node.path for node in containers}
        self.zvisor_prefixes = tuple(f"{node.path}/" for node in containers)

        vm_reserved_paths = {
            host.path
            for vm in vms
            for _, host in pairs(vm, "zephyr,zvisor-memory")
            + pairs(vm, "zephyr,zvisor-shared-memory")
        }

        self.active = [
            node
            for node in edt.nodes
            if node.status == "okay" and self._is_host_node(node) and is_memory_mapped(node)
        ]

        protected = []
        seen = set()

        def add_protected(node):
            for window in windows(node):
                key = (window.start, window.end)
                if key not in seen:
                    seen.add(key)
                    protected.append(window)

        ram = edt.chosen_node("zephyr,sram")
        self.ram = windows(ram) if ram else []
        if ram:
            add_protected(ram)
        for node in self.active:
            add_protected(node)
        for node in edt.nodes:
            if (
                node.status == "okay"
                and node.parent
                and node.parent.path == "/reserved-memory"
                and node.path not in vm_reserved_paths
            ):
                add_protected(node)
        self.protected = protected

    def _is_host_node(self, node):
        return node.path not in self.zvisor_paths and not node.path.startswith(self.zvisor_prefixes)

    def claim(self, kind, key, vm):
        owner = self.owners.setdefault((kind, key), vm)
        if owner is not vm:
            raise ZvisorError(f"{vm.path}: {kind} {key} already belongs to {owner.path}")

    def check_cpu(self, vm, cpu):
        if cpu.parent.path != "/cpus" or cpu.status != "okay" or not cpu.regs:
            raise ZvisorError(f"{vm.path}: {cpu.path} is not a CPU of the host")
        self.claim("CPU", hex(cpu.regs[0].addr), vm)

    def _check_against_protected(self, window, subject_path):
        for other in self.ram:
            if window.overlaps(other):
                raise ZvisorError(f"{subject_path}: is in the RAM of the host, {other.node.path}")
        for other in self.protected:
            if window.overlaps(other):
                raise ZvisorError(f"{subject_path}: overlaps {other.node.path}")

    def check_memory(self, guest, memory, shared):
        if "zephyr,memory-region" in memory._node.props or "zephyr,memory-region" in memory.compats:
            raise ZvisorError(
                f"{guest.path}: {memory.path} declares zephyr,memory-region for the host"
            )
        host_users = [user for user in memory.required_by if self._is_host_node(user)]
        if host_users:
            raise ZvisorError(
                f"{guest.path}: {memory.path} is used by host node {host_users[0].path}"
            )

        raw_slices = memory_slices(guest, memory)
        slices = [Window(hpa, hpa + size, memory) for _, hpa, size in raw_slices]
        check_disjoint(slices, "overlaps")

        for window in slices:
            self._check_against_protected(window, memory.path)
            for other in self.private_memory + ([] if shared else self.shared_memory):
                if window.overlaps(other):
                    raise ZvisorError(f"{guest.path}: private memory cannot be shared")
            for other in self.devices:
                if window.overlaps(other):
                    raise ZvisorError(f"{memory.path}: overlaps {other.node.path}")

        if shared:
            mapping_key = (memory.path, tuple((hpa, size) for _, hpa, size in raw_slices))
            for other_key, other_slices in self.shared_mappings:
                if (
                    any(w.overlaps(ow) for w in slices for ow in other_slices)
                    and mapping_key != other_key
                ):
                    raise ZvisorError(
                        f"{guest.path}: shared memory {memory.path} partially overlaps "
                        f"{other_key[0]}"
                    )
            self.shared_mappings.append((mapping_key, slices))
            self.shared_memory.extend(slices)
        else:
            self.private_memory.extend(slices)

    def check_device(self, vm, guest, device, virtual_paths):
        def fail(message):
            raise ZvisorError(f"{guest.path}: {device.path} {message}")

        if device.status == "okay":
            fail("has to be disabled in the host")
        if not is_memory_mapped(device):
            fail("is not a memory-mapped device")
        if any(name in device.props for name in ("dmas", "iommus")):
            fail("uses DMA, which ZVisor cannot restrict to the memory of the guest")
        if [reg.size for reg in guest.regs] != [reg.size for reg in device.regs]:
            fail("has other register sizes")
        if len(guest.interrupts) != len(device.interrupts):
            fail("has other interrupts")

        for irq in guest.interrupts:
            if irq.controller.path not in virtual_paths:
                raise ZvisorError(
                    f"{guest.path}: interrupt controller {irq.controller.path} "
                    f"is not in zephyr,zvisor-virtual of {vm.path}"
                )

        dev_windows = windows(device)
        for window in dev_windows:
            self._check_against_protected(window, device.path)
            for other in self.private_memory + self.shared_memory:
                if window.overlaps(other):
                    raise ZvisorError(f"{device.path}: overlaps {other.node.path}")
        self.devices += dev_windows


def check_vm(vm, host):
    prefix = f"{vm.path}/"
    cpus = pairs(vm, "zephyr,zvisor-vcpus")
    memory = pairs(vm, "zephyr,zvisor-memory")
    shared = pairs(vm, "zephyr,zvisor-shared-memory")
    devices = pairs(vm, "zephyr,zvisor-passthrough")
    virtual = vm.props["zephyr,zvisor-virtual"].val if "zephyr,zvisor-virtual" in vm.props else []
    virtual_paths = {node.path for node in virtual}
    mapped = [guest for guest, _ in cpus + memory + shared + devices] + virtual

    for node in mapped:
        if not node.path.startswith(prefix):
            raise ZvisorError(f"{node.path}: not a node of {vm.path}")
        if mapped.count(node) > 1:
            raise ZvisorError(f"{node.path}: mapped twice")
    for _, node in cpus + memory + shared + devices:
        if node.path.startswith(f"{vm.parent.path}/"):
            raise ZvisorError(f"{node.path}: not a node of the host")

    # Nothing is behind the registers of other nodes. Children of an assigned device are on its bus.
    for node in hardware(vm):
        if node.regs and not any(f"{node.path}/".startswith(f"{m.path}/") for m in mapped):
            raise ZvisorError(f"{node.path}: not in a mapping property of {vm.path}")

    addresses = [guest.regs[0].addr for guest, _ in cpus]
    if len(set(addresses)) != len(addresses):
        raise ZvisorError(f"{vm.path}: two virtual CPUs have the same reg")
    if vm.props["zephyr,zvisor-boot-cpu"].val not in addresses:
        raise ZvisorError(f"{vm.path}: zephyr,zvisor-boot-cpu is not a mapped CPU")
    for _, cpu in cpus:
        host.check_cpu(vm, cpu)
    if len({cpu.regs[0].addr for _, cpu in cpus}) != len(cpus):
        raise ZvisorError(f"{vm.path}: two virtual CPUs have the same physical CPU")

    for guest, region in memory:
        host.check_memory(guest, region, shared=False)
    for guest, region in shared:
        host.check_memory(guest, region, shared=True)
    for guest, device in devices:
        host.check_device(vm, guest, device, virtual_paths)
    for node in virtual:
        if node.status != "okay":
            raise ZvisorError(f"{node.path}: virtual device must be enabled")
        if not node.compats:
            raise ZvisorError(f"{node.path}: virtual device has no compatible")
        if not node.regs or any(
            reg.addr is None or reg.size is None or reg.size == 0 for reg in node.regs
        ):
            raise ZvisorError(f"{node.path}: virtual device has invalid reg entries")

    address_space = [window for node in mapped for window in windows(node)]
    check_disjoint(address_space, "overlaps")


def check(edt, vms):
    """Raise ZvisorError if the edtlib.Nodes of the virtual machines have invalid resources"""
    host = Host(edt, vms)
    for vm in vms:
        host.claim("identifier", vm.regs[0].addr, vm)
        check_vm(vm, host)
    check_disjoint(host.devices, "overlaps")
