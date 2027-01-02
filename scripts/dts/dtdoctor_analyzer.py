#!/usr/bin/env python3

# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors

"""
A script to help diagnose build errors related to Devicetree.

To use this script as a standalone tool, provide the path to an edt.pickle file
(e.g ./build/zephyr/edt.pickle) and a symbol that appeared in the build error
message (e.g. __device_dts_ord_123).

Example usage:

./scripts/dts/dtdoctor_analyzer.py \\
    --edt-pickle ./build/zephyr/edt.pickle \\
    --symbol __device_dts_ord_123

"""

import argparse
import os
import pickle
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent / "python-devicetree" / "src"))
sys.path.insert(0, str(Path(__file__).parents[1] / "kconfig"))

import kconfiglib
from devicetree import edtlib
from tabulate import tabulate


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
        allow_abbrev=False,
    )
    parser.add_argument(
        "--edt-pickle",
        required=True,
        help="path to edt.pickle file corresponding to the build to analyze",
    )
    parser.add_argument(
        "--symbol", required=True, help="symbol for which to obtain troubleshooting information"
    )
    return parser.parse_args()


def load_edt(path: str) -> edtlib.EDT:
    with open(path, "rb") as f:
        return pickle.load(f)


def setup_kconfig() -> kconfiglib.Kconfig | None:
    zephyr_base = os.environ.get("ZEPHYR_BASE")
    if not zephyr_base:
        return None
    return kconfiglib.Kconfig(os.path.join(zephyr_base, "Kconfig"), warn=False)


def format_node(node: edtlib.Node) -> str:
    return f"{node.labels[0]}: {node.path}" if node.labels else node.path


def find_kconfig_deps(kconf: kconfiglib.Kconfig, dt_has_symbol: str) -> set[str]:
    """
    Find all Kconfig symbols that depend on the provided DT_HAS symbol.
    """
    prefix = os.environ.get("CONFIG_", "CONFIG_")
    target = f"{prefix}{dt_has_symbol}"
    # Word-boundary match so e.g. DT_HAS_FOO_ENABLED doesn't match DT_HAS_FOO_ENABLED_EXT
    target_re = re.compile(rf"(?<!\w){re.escape(target)}(?!\w)")
    deps = set()

    def expr_to_str(expr):
        return kconfiglib.expr_str(
            expr,
            lambda sc: f"{prefix}{sc.name}" if hasattr(sc, 'name') and sc.name else str(sc),
        )

    def collect_syms(expr):
        # Recursively collect all symbol names in the expression tree except the target
        for item in kconfiglib.expr_items(expr):
            if not isinstance(item, kconfiglib.Symbol):
                continue
            sym_name = f"{prefix}{item.name}"
            if sym_name != target:
                deps.add(sym_name)

    for sym in kconf.unique_defined_syms:
        for node in sym.nodes:
            # Check dependencies
            if node.dep is not None and target_re.search(expr_to_str(node.dep)):
                collect_syms(node.dep)

            # A symbol whose select/imply is conditioned on the DT_HAS symbol is itself
            # an option worth enabling
            for attr in ["orig_selects", "orig_implies"]:
                for _, cond in getattr(node, attr, []) or []:
                    if cond is not None and target_re.search(expr_to_str(cond)):
                        deps.add(f"{prefix}{sym.name}")
                        collect_syms(cond)

    return deps


def handle_enabled_node(node: edtlib.Node) -> list[str]:
    """
    Handle diagnosis for an enabled DT node (linker error, one or more Kconfigs might be gating
    the device driver).
    """
    lines = [f"'{format_node(node)}' is enabled but no driver appears to be available for it.\n"]

    compats = list(getattr(node, "compats", []))
    kconf = setup_kconfig() if compats else None
    if not compats:
        lines.append("Could not determine compatible; check driver Kconfig manually.")
    elif not kconf:
        lines.append("ZEPHYR_BASE is not set; check driver Kconfig manually.")
    else:
        deps = set()
        for compat in compats:
            dt_has = f"DT_HAS_{edtlib.str_as_token(compat.upper())}_ENABLED"
            deps.update(find_kconfig_deps(kconf, dt_has))

        if deps:
            lines.append("Try enabling these Kconfig options:\n")
            lines.extend(f" - {dep}=y" for dep in sorted(deps))

    return lines


def handle_disabled_node(node: edtlib.Node) -> list[str]:
    """
    Handle diagnosis for a disabled DT node.
    """
    edt = node.edt

    # A node inherits the status of its parent, so the node itself and any of
    # its ancestors may be disabled by their own status property.
    lines = []
    self_disabled = False
    parents_disabled = False
    disabled_by = node
    while disabled_by is not None:
        status_prop = disabled_by._node.props.get('status')
        if status_prop is not None and status_prop.to_string() != "okay":
            location = f"{status_prop.filename}:{status_prop.lineno}"
            if disabled_by is node:
                self_disabled = True
                lines.append(f"'{format_node(node)}' is not enabled in {location}")
            else:
                parents_disabled = True
                also = "also " if len(lines) > 0 else ""
                lines.append(
                    f"'{format_node(node)}' is {also}not enabled because its parent "
                    f"'{format_node(disabled_by)}' is not enabled in {location}"
                )
        disabled_by = disabled_by.parent

    # Show dependency
    users = getattr(node, "required_by", [])
    if users:
        lines.append("The following nodes depend on it:")
        lines.extend(f" - {u.path}" for u in users)

    # Show chosen/alias references
    chosen_refs = [name for name, n in edt.chosen_nodes.items() if n is node]
    alias_refs = node.aliases

    if chosen_refs or alias_refs:
        lines.append("")

    if chosen_refs:
        lines.append(
            "It is referenced as a \"chosen\" in "
            f"""{', '.join([f"'{ref}'" for ref in sorted(chosen_refs)])}"""
        )
    if alias_refs:
        lines.append(
            "It is referenced by the following aliases: "
            f"""{', '.join([f"'{ref}'" for ref in sorted(alias_refs)])}"""
        )

    lines.append("")
    if self_disabled:
        lines.append("Try enabling the node by setting its 'status' property to 'okay'.")
    if parents_disabled:
        prefix = "Also, try" if self_disabled else "Try"
        lines.append(
            f"{prefix} enabling the parent node(s) by setting their 'status' property to 'okay'."
        )

    return lines


def main() -> int:
    args = parse_args()

    m = re.search(r"__device_dts_ord_(\d+)", args.symbol)
    if not m:
        return 1

    # Find node by ordinal amongst all nodes
    edt = load_edt(args.edt_pickle)
    node = next((n for n in edt.nodes if n.dep_ordinal == int(m.group(1))), None)
    if not node:
        print(f"Ordinal {m.group(1)} not found in edt.pickle", file=sys.stderr)
        return 1

    if node.status == "okay":
        lines = handle_enabled_node(node)
    else:
        lines = handle_disabled_node(node)

    print(tabulate([["\n".join(lines)]], headers=["DT Doctor"], tablefmt="grid"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
