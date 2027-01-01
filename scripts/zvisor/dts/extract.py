# SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
# SPDX-License-Identifier: Apache-2.0

# Devicetree source of a guest: the contents of its virtual machine node, without the properties
# that map them to the host.

from textwrap import indent

from .validate import ZvisorError

HEADER = """\
/* Hardware of {vm}, from the devicetree of the host */

/dts-v1/;

/ {{
	compatible = "zephyr,zvisor-guest";
	model = "ZVisor virtual machine";

"""


def boot_memory(dt, vm):
    """Return the edtlib.Node of the guest private memory selected by config/zephyr,sram"""
    node = dt.get_node(vm.path)
    config = node.nodes.get("config")
    private = {n.path: n for n in vm.props["zephyr,zvisor-memory"].val[::2]}
    if config is None or "zephyr,sram" not in config.props:
        raise ZvisorError(f"{vm.path}: config/zephyr,sram has to select the RAM of the guest")
    sram_path = config.props["zephyr,sram"].to_node().path
    if sram_path not in private:
        raise ZvisorError(f"{vm.path}: config/zephyr,sram has to be a private memory of the guest")
    return private[sram_path]


def guest_dts(dt, vm):
    """Get (dts_source, boot_ram_node) for an edtlib.Node of a virtual machine"""
    ram = boot_memory(dt, vm)
    node = dt.get_node(vm.path)
    for descendant in node.node_iter():
        # References are written as labels or paths, and get new phandles in the guest
        descendant.props.pop("phandle", None)

    config = node.nodes.pop("config")

    props = [
        prop
        for name, prop in node.props.items()
        if name not in ("compatible", "reg", "status") and not name.startswith("zephyr,zvisor-")
    ]
    vm_prefix = f"{vm.path}/"
    chosen_lines = []
    for prop in config.props.values():
        if prop.type.name == "PHANDLE":
            target = prop.to_node().path
            if not target.startswith(vm_prefix):
                raise ZvisorError(
                    f"{vm.path}/config: {prop.name} refers to {target}, outside {vm.path}"
                )
            chosen_lines.append(f"\t{prop.name} = &{{{target.removeprefix(vm.path)}}};\n")
        else:
            chosen_lines.append(f"\t{prop}\n")

    chosen = "chosen {\n" + "".join(chosen_lines)
    body = "\n".join([str(prop) for prop in props] + [chosen + "};"])
    body += "\n".join(str(child) for child in node.nodes.values())

    source = (
        HEADER.format(vm=vm.path) + indent(body, "\t").replace(f"&{{{vm_prefix}", "&{/") + "\n};\n"
    )
    return source, ram
