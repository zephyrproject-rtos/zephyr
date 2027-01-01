# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

# Separate the ZVisor virtual machines from the devicetree of the host.
#
# The devicetree of the application describes the hardware of the host and, below the zephyr,zvisor
# container, that of each virtual machine. edtlib evaluates all of it with the standard bindings.
# The result is saved for the configuration tables of ZVisor, and the host continues with a copy
# that has no virtual machines, so that it does not see the guest hardware.

import hashlib
import re

from devicetree import dtlib

from . import validate
from .extract import guest_dts
from .generate import render_vms

CONTAINER_COMPAT = "zephyr,zvisor"
VM_COMPAT = "zephyr,zvisor-vm"


def write_if_changed(path, data):
    if not path.exists() or path.read_bytes() != data:
        path.write_bytes(data)


def _vm_fingerprint(guest_dt, boot_cpu):
    """Canonical SHA-256 fingerprint of a guest devicetree and its boot CPU"""
    digest = hashlib.sha256()
    digest.update(f"boot-cpu={boot_cpu}\n".encode())
    for node in guest_dt.node_iter():
        digest.update(f"N:{node.path}\n".encode())
        for name in sorted(node.props):
            if name in ("phandle", "linux,phandle"):
                continue
            prop = node.props[name]
            raw = bytearray(prop.value)
            refs = []
            for pos, marker_type, _ in prop._markers:
                if marker_type == dtlib._MarkerType.PHANDLE:
                    phandle = int.from_bytes(raw[pos : pos + 4], "big")
                    raw[pos : pos + 4] = b"\x00\x00\x00\x00"
                    refs.append((pos, guest_dt.phandle2node[phandle].path))
            digest.update(f"P:{name}:{prop.type.name}:{len(raw)}:".encode())
            digest.update(raw)
            for pos, target_path in refs:
                digest.update(f"@{pos}={target_path}".encode())
            digest.update(b"\n")
    return digest.hexdigest()


def split(edt, out_dir):
    """
    Check the virtual machines of an edtlib.EDT, and return the EDT of the host without them.

    Write zvisor_vms.inc, hardware fingerprints, and the devicetree of each guest to out_dir.
    """
    children = [
        child
        for container in edt.compat2nodes[CONTAINER_COMPAT]
        for child in container.children.values()
    ]
    vms = [vm for vm in edt.compat2okay[VM_COMPAT] if vm.parent.status == "okay"]

    validate.check(edt, vms)

    out_dir.mkdir(exist_ok=True)
    active_dts = {f"vm{vm.regs[0].addr}.dts" for vm in vms}
    for stale in out_dir.glob("vm*.dts"):
        if re.fullmatch(r"vm\d+\.dts", stale.name) and stale.name not in active_dts:
            stale.unlink()

    boot_memories = []
    fingerprints = []
    for vm in vms:
        vm_id = vm.regs[0].addr
        dts_src, ram = guest_dts(dtlib.DT(edt.dts_path), vm)
        boot_memories.append(ram)
        path = out_dir / f"vm{vm_id}.dts"
        write_if_changed(path, dts_src.encode())
        try:
            guest_dt = dtlib.DT(str(path))
        except dtlib.DTError as e:
            raise validate.ZvisorError(
                f"{vm.path}: guest nodes can only refer to nodes of the virtual machine: {e}"
            ) from e
        boot_cpu = vm.props["zephyr,zvisor-boot-cpu"].val
        fingerprints.append((vm_id, _vm_fingerprint(guest_dt, boot_cpu)))
    write_if_changed(out_dir / "zvisor_vms.inc", render_vms(edt, vms, boot_memories).encode())
    write_if_changed(
        out_dir / "fingerprints.txt",
        "".join(f"{vm_id} {fp}\n" for vm_id, fp in sorted(fingerprints)).encode(),
    )
    bindings = set()
    for node in edt.nodes:
        if node.binding_path:
            bindings.add(node.binding_path)
            if node.binding:
                bindings.update(node.binding.included_binding_paths)
    write_if_changed(out_dir / "bindings.txt", ("\n".join(sorted(bindings)) + "\n").encode())

    return edt.without_nodes([child.path for child in children])
