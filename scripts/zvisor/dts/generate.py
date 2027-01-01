# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

# Render architecture-neutral static ZVisor VM definitions for the architecture backend.

import re
from itertools import combinations

from .validate import hardware, memory_slices, pairs


def c_str(value):
    escaped = value.replace("\\", "\\\\").replace('"', '\\"')
    return f'"{escaped}"'


def str2ident(value):
    return re.sub(r"[^0-9a-zA-Z]", "_", value.lower())


def dt_path(node):
    parts = [str2ident(p) for p in node.path.strip("/").split("/") if p]
    return f"DT_PATH({', '.join(parts)})"


def is_cascaded(ctrl):
    return int(any(i.controller is not ctrl for i in ctrl.interrupts))


def emit_guest_irq_defs(lines, sym, irq):
    for cell, val in irq.data.items():
        name = str2ident(cell)
        lines.append(f"#define {sym}_VAL_{name} {val}U")
        lines.append(f"#define {sym}_VAL_{name}_EXISTS 1")
    for compat in irq.controller.compats:
        lines.append(f"#define {sym}_COMPAT_{str2ident(compat)} 1")
    lines.append(f"#define {sym}_CASCADED {is_cascaded(irq.controller)}")


def render_vm(idx, vm, boot_ram, host_mem_checked, host_pt_irqs, irq_connects):
    vm_id = vm.regs[0].addr
    vm_sym = f"zvisor_vm_{vm_id}"
    cpus = pairs(vm, "zephyr,zvisor-vcpus")
    private_mem = pairs(vm, "zephyr,zvisor-memory")
    shared_mem = pairs(vm, "zephyr,zvisor-shared-memory")
    devices = pairs(vm, "zephyr,zvisor-passthrough")
    vdevs = vm.props["zephyr,zvisor-virtual"].val if "zephyr,zvisor-virtual" in vm.props else []

    boot_cpu = vm.props["zephyr,zvisor-boot-cpu"].val
    boot_index = next(i for i, (guest, _) in enumerate(cpus) if guest.regs[0].addr == boot_cpu)

    lines = [f"/* VM {vm_id} ({vm.path}) */"]

    for _, host in private_mem + shared_mem:
        if host.path not in host_mem_checked:
            host_mem_checked.add(host.path)
            lines.append(f"DT_FOREACH_REG({dt_path(host)}, ZVISOR_ARCH_HOST_REG_CHECK)")

    for guest, host in cpus:
        lines.append(
            f"ZVISOR_ARCH_VCPU_CHECK({guest.regs[0].addr:#x}ULL, {host.regs[0].addr:#x}ULL);"
        )

    regions = []
    for guest, host in private_mem:
        for gpa, hpa, size in memory_slices(guest, host):
            regions.append(("ZVISOR_REGION_RAM", gpa, hpa, size))
    for guest, host in shared_mem:
        for gpa, hpa, size in memory_slices(guest, host):
            regions.append(("ZVISOR_REGION_RAM_SHARED", gpa, hpa, size))
    for guest, host in devices:
        for g_reg, h_reg in zip(guest.regs, host.regs, strict=True):
            if g_reg.size:
                regions.append(
                    ("ZVISOR_REGION_MMIO_PASSTHROUGH", g_reg.addr, h_reg.addr, g_reg.size)
                )

    for _, gpa, hpa, size in regions:
        lines.append(f"ZVISOR_ARCH_REGION_CHECK({gpa:#x}ULL, {hpa:#x}ULL, {size:#x}ULL);")

    mmio_regions = []
    for node in vdevs:
        compat = str2ident(node.compats[0])
        lines.append(f"ZVISOR_ARCH_VDEV_CHECK({compat}, {len(cpus)}U, {len(node.regs)}U);")
        for reg_idx, reg in enumerate(node.regs):
            lines.append(
                f"ZVISOR_ARCH_VDEV_REG_CHECK({compat}, {reg_idx}, {len(cpus)}U, "
                f"{reg.addr:#x}ULL, {reg.size:#x}ULL);"
            )
            mmio_regions.append((reg.addr, reg.size, compat, reg_idx))
    mmio_regions.sort(key=lambda item: item[0])

    guest_irqs = []
    pt_irqs = []
    irq_seq = 0
    passthrough_guest_paths = {guest.path for guest, _ in devices}
    for guest, host in devices:
        hpath = dt_path(host)
        for h_idx, (g_irq, h_irq) in enumerate(zip(guest.interrupts, host.interrupts, strict=True)):
            sym = f"ZVISOR_VM{idx}_IRQ{irq_seq}"
            irq_seq += 1
            emit_guest_irq_defs(lines, sym, g_irq)
            lines.append(
                f"ZVISOR_ARCH_PASSTHROUGH_IRQ_CHECK({sym}, {hpath}, {h_idx}, "
                f"{is_cascaded(h_irq.controller)});"
            )
            guest_irqs.append((sym, g_irq.controller.path, guest.path, h_idx))
            pt_irqs.append((sym, hpath, h_idx))
            host_pt_irqs.append((hpath, h_idx, h_irq.controller.path, host.path))

    for node in hardware(vm):
        if node.path in passthrough_guest_paths or not node.interrupts:
            continue
        for i, g_irq in enumerate(node.interrupts):
            sym = f"ZVISOR_VM{idx}_IRQ{irq_seq}"
            irq_seq += 1
            emit_guest_irq_defs(lines, sym, g_irq)
            for compat in node.compats:
                lines.append(f"#define {sym}_NODE_COMPAT_{str2ident(compat)} 1")
            lines.append(f"ZVISOR_ARCH_GUEST_IRQ_CHECK({sym}, {i});")
            guest_irqs.append((sym, g_irq.controller.path, node.path, i))

    for (s1, c1, n1, i1), (s2, c2, n2, i2) in combinations(guest_irqs, 2):
        if c1 == c2:
            lines.append(
                f"BUILD_ASSERT(ZVISOR_ARCH_GUEST_IRQ_ID({s1}) != ZVISOR_ARCH_GUEST_IRQ_ID({s2}), "
                f'{c_str(f"{n1}[{i1}] shares guest interrupt with {n2}[{i2}]")});'
            )

    table_terms = [
        f"ZVISOR_ARCH_REGION_TABLES({gpa:#x}ULL, {hpa:#x}ULL, {size:#x}ULL)"
        for _, gpa, hpa, size in regions
    ]
    tables_expr = "0ULL + " + " + ".join(table_terms) if table_terms else "0ULL"

    lines.extend(
        [
            f"extern const struct zvisor_vm {vm_sym};",
            f"extern __weak const uint8_t zvisor_vm{vm_id}_payload_start[];",
            f"extern __weak const uint8_t zvisor_vm{vm_id}_payload_end[];",
            f"ZVISOR_ARCH_VM_DEFINE({idx}, {len(cpus)}U, {tables_expr});",
            f"static struct zvisor_vcpu vcpus_{idx}[] = {{",
        ]
    )
    for i, (guest, host) in enumerate(cpus):
        lines.append(
            f"\t{{ .vm = &{vm_sym}, .id = {i}U, "
            f".vcpuid = {guest.regs[0].addr:#x}ULL, .pcpuid = {host.regs[0].addr:#x}ULL, "
            f".arch = ZVISOR_ARCH_VCPU_INIT({idx}, {i}U) }},"
        )
    lines.append("};")

    lines.append(f"static const struct zvisor_region regions_{idx}[] = {{")
    for rtype, gpa, hpa, size in regions:
        lines.append(
            f"\t{{ .type = {rtype}, .gpa = {gpa:#x}ULL, "
            f".hpa = {hpa:#x}ULL, .size = {size:#x}ULL }},"
        )
    lines.append("};")

    if pt_irqs:
        lines.append(f"static const struct zvisor_passthrough irqs_{idx}[] = {{")
        for ii, (sym, hpath, h_idx) in enumerate(pt_irqs):
            lines.append(
                f"\t{{ .vm = &{vm_sym}, .host_irq = DT_IRQN_BY_IDX({hpath}, {h_idx}), "
                f".guest_irq = ZVISOR_ARCH_GUEST_IRQ_NUM({sym}) }},"
            )
            irq_connects.append(
                f"\tZVISOR_ARCH_PASSTHROUGH_IRQ_CONNECT({hpath}, {h_idx}, "
                f"zvisor_arch_passthrough_isr, &irqs_{idx}[{ii}U]);"
            )
        lines.append("};")
        irqs_ptr = f"irqs_{idx}"
        irqs_num = f"ARRAY_SIZE(irqs_{idx})"
    else:
        irqs_ptr = "NULL"
        irqs_num = "0U"

    lines.extend(
        [
            f"static K_KERNEL_STACK_ARRAY_DEFINE(stacks_{idx}, ARRAY_SIZE(vcpus_{idx}), "
            "ZVISOR_VM_STACK_SIZE);",
            f"static struct zvisor_vm_data data_{idx} = {{",
            "\t.state = ZVISOR_VM_STATE_DEFINED,",
            f"\t.arch = ZVISOR_ARCH_VM_INIT({idx}),",
            "};",
        ]
    )

    if mmio_regions:
        lines.append(f"static const struct zvisor_mmio_region mmio_regions_{idx}[] = {{")
        for base, size, compat, reg_idx in mmio_regions:
            lines.append(
                f"\tZVISOR_ARCH_MMIO_REGION({idx}, {compat}, {reg_idx}, "
                f"{base:#x}ULL, {size:#x}ULL),"
            )
        lines.append("};")
        mmio_ptr = f"mmio_regions_{idx}"
        mmio_num = f"ARRAY_SIZE(mmio_regions_{idx})"
    else:
        mmio_ptr = "NULL"
        mmio_num = "0U"

    lines.extend(
        [
            f"const STRUCT_SECTION_ITERABLE(zvisor_vm, {vm_sym}) = {{",
            f"\t.id = {vm_id}U,",
            f'\t.name = "vm{vm_id}",',
            f"\t.vcpus = vcpus_{idx},",
            f"\t.boot_vcpu = &vcpus_{idx}[{boot_index}U],",
            f"\t.regions = regions_{idx},",
            f"\t.mmio_regions = {mmio_ptr},",
            f"\t.passthroughs = {irqs_ptr},",
            f"\t.boot_gpa = {boot_ram.regs[0].addr:#x}ULL,",
            f"\t.boot_size = {boot_ram.regs[0].size:#x}ULL,",
            f"\t.num_vcpus = ARRAY_SIZE(vcpus_{idx}),",
            f"\t.num_regions = ARRAY_SIZE(regions_{idx}),",
            f"\t.num_mmio_regions = {mmio_num},",
            f"\t.num_passthroughs = {irqs_num},",
            f"\t.payload_start = zvisor_vm{vm_id}_payload_start,",
            f"\t.payload_end = zvisor_vm{vm_id}_payload_end,",
            f"\t.stacks = stacks_{idx},",
            f"\t.data = &data_{idx},",
            "};",
            "",
        ]
    )
    return "\n".join(lines)


def render_vms(edt, vms, boot_memories):
    """Render zvisor_vms.inc from validated VM nodes and their boot memory nodes"""
    host_mem_checked = set()
    host_pt_irqs = []
    irq_connects = []
    chunks = [
        "/* SPDX-License-Identifier: Apache-2.0 */\n"
        "/* Generated by scripts/zvisor/dts/generate.py from the devicetree; do not edit. */\n"
    ]
    for idx, (vm, boot_ram) in enumerate(zip(vms, boot_memories, strict=True)):
        chunks.append(render_vm(idx, vm, boot_ram, host_mem_checked, host_pt_irqs, irq_connects))

    conflict_lines = []
    for (p1, i1, c1, n1), (p2, i2, c2, n2) in combinations(host_pt_irqs, 2):
        if c1 == c2:
            conflict_lines.append(
                f"BUILD_ASSERT(DT_IRQN_BY_IDX({p1}, {i1}) != DT_IRQN_BY_IDX({p2}, {i2}), "
                f'{c_str(f"{n1}[{i1}] shares physical interrupt with {n2}[{i2}]")});'
            )

    containers = edt.compat2nodes.get("zephyr,zvisor", [])
    zvisor_paths = {node.path for node in containers}
    zvisor_prefixes = tuple(f"{node.path}/" for node in containers)
    host_active_irqs = [
        (dt_path(node), i, irq.controller.path, node.path)
        for node in edt.nodes
        if node.status == "okay"
        and node.path not in zvisor_paths
        and not node.path.startswith(zvisor_prefixes)
        for i, irq in enumerate(node.interrupts)
    ]
    for p1, i1, c1, n1 in host_pt_irqs:
        for p2, i2, c2, n2 in host_active_irqs:
            if c1 == c2:
                conflict_lines.append(
                    f"BUILD_ASSERT(DT_IRQN_BY_IDX({p1}, {i1}) != DT_IRQN_BY_IDX({p2}, {i2}), "
                    f'{c_str(f"{n1}[{i1}] shares physical interrupt with host {n2}[{i2}]")});'
                )

    if conflict_lines:
        chunks.append("\n".join(conflict_lines) + "\n")

    init_body = "\n".join(irq_connects) + "\n" if irq_connects else ""
    chunks.append(f"void zvisor_arch_passthrough_init(void)\n{{\n{init_body}}}\n")
    return "\n".join(chunks)
