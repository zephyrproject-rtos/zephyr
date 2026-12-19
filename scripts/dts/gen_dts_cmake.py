#!/usr/bin/env python3

# Copyright (c) 2021 Nordic Semiconductor ASA
# SPDX-License-Identifier: Apache-2.0

'''
This script uses edtlib and the devicetree data in the build directory
to generate a CMake file which contains devicetree data.

That data can then be used in the rest of the build system.

The generated CMake file looks like this:

  set_target_properties(${DEVICETREE_TARGET} PROPERTIES
                        "DT_PROP|/soc|compatible" "vnd,soc;")
  ...

It takes an input variable - DEVICETREE_TARGET - and saves various
values in the devicetree as properties of this CMake target.

Be careful:

  "Property" here can refer to a CMake target property or a
  DTS property. DTS property values are stored inside
  CMake target properties, along with other devicetree data.

The build system includes this generated file early on, so
devicetree values can be used at CMake processing time.

Access is not done directly, but with Zephyr CMake extension APIs,
like this:

  # sets 'compat' to "vnd,soc" in CMake
  dt_prop(compat PATH "/soc" PROPERTY compatible INDEX 0)

This is analogous to how DTS values are encoded as C macros,
which can be read in source code using C APIs like
DT_PROP(node_id, foo) from devicetree.h.
'''

import argparse
import os
import pickle
import sys
from collections import defaultdict

sys.path.insert(0, os.path.join(os.path.dirname(__file__), 'python-devicetree', 'src'))

ESCAPE_TABLE = str.maketrans(
    {
        "\n": "\\n",
        "\r": "\\r",
        '"': '\\"',
        "\\": "\\\\",
    }
)


def escape(value):
    if isinstance(value, str):
        return value.translate(ESCAPE_TABLE)

    return value


def to_cmake_list(iter, map=lambda x: x) -> str:
    return ";".join(str(map(val)) for val in iter)


def parse_args():
    # Returns parsed command-line arguments

    parser = argparse.ArgumentParser(allow_abbrev=False)
    parser.add_argument("--cmake-out", required=True, help="path to write the CMake property file")
    parser.add_argument(
        "--edt-pickle", required=True, help="path to read the pickled edtlib.EDT object from"
    )

    return parser.parse_args()


def main():
    args = parse_args()

    with open(args.edt_pickle, 'rb') as f:
        edt = pickle.load(f)

    # In what looks like an undocumented implementation detail, CMake
    # target properties are stored in a C++ standard library map whose
    # keys and values are each arbitrary strings, so we can use
    # whatever we want as target property names.
    #
    # We therefore use '|' as a field separator character below within
    # because it's not a valid character in DTS node paths or property
    # names. This lets us store the "real" paths and property names
    # without conversion to lowercase-and-underscores like we have to
    # do in C.
    #
    # If CMake adds restrictions on target property names later, we
    # can just tweak the generated file to use a more restrictive
    # property encoding, perhaps reusing the same style documented in
    # macros.bnf for C macros.

    cmake_props = []
    chosen_nodes = edt.chosen_nodes
    for node in chosen_nodes:
        path = chosen_nodes[node].path
        cmake_props.append(f'"DT_CHOSEN|{node}" "{path}"')

    # The separate loop over edt.nodes here is meant to keep
    # all of the alias-related properties in one place.
    for node in edt.nodes:
        path = node.path
        for alias in node.aliases:
            cmake_props.append(f'"DT_ALIAS|{alias}" "{path}"')

    compatible2paths = defaultdict(list)
    for node in edt.nodes:
        cmake_props.append(f'"DT_NODE|{node.path}" TRUE')

        for label in node.labels:
            cmake_props.append(f'"DT_NODELABEL|{label}" "{node.path}"')

        if node.props:
            for item in node.props:
                # We currently do not support phandle-arrays for edt -> cmake conversion.
                # The code below supports the following phandle types:
                # - phandle: which specifies a reference to a single node
                # - phandles: which specifies a bare list of references to other nodes
                if "phandle" in node.props[item].type:
                    if "array" in node.props[item].type:
                        continue  # phandle-array not supported
                    # Convert array to CMake list
                    if isinstance(node.props[item].val, list):
                        cmake_value = to_cmake_list(node.props[item].val, lambda ph: ph.path)
                    else:
                        cmake_value = node.props[item].val.path

                    # Encode node's property 'item' as a CMake target property
                    # with a name like 'DT_PROP|<path>|<property>'.
                    cmake_prop = f'DT_PROP|{node.path}|{item}'
                    cmake_props.append(f'"{cmake_prop}" "{escape(cmake_value)}"')

                else:
                    if "array" in node.props[item].type:
                        # Convert array to CMake list
                        cmake_value = to_cmake_list(node.props[item].val)
                    else:
                        cmake_value = node.props[item].val

                    # Encode node's property 'item' as a CMake target property
                    # with a name like 'DT_PROP|<path>|<property>'.
                    cmake_prop = f'DT_PROP|{node.path}|{item}'
                    cmake_props.append(f'"{cmake_prop}" "{escape(cmake_value)}"')
        elif node.compats:
            # Manually output compatibles for nodes that have no properties
            cmake_value = to_cmake_list(node.compats)

            cmake_prop = f'DT_PROP|{node.path}|compatible'
            cmake_props.append(f'"{cmake_prop}" "{escape(cmake_value)}"')

        for comp in node.compats:
            compatible2paths[comp].append(node.path)

        if node.regs is not None:
            cmake_props.append(f'"DT_REG|{node.path}|NUM" "{len(node.regs)}"')

            cmake_addr = ';'.join(
                'NONE' if reg.addr is None else hex(reg.addr) for reg in node.regs
            )
            cmake_size = ';'.join(
                'NONE' if reg.size is None else hex(reg.size) for reg in node.regs
            )

            cmake_props.append(f'"DT_REG|{node.path}|ADDR" "{cmake_addr}"')
            cmake_props.append(f'"DT_REG|{node.path}|SIZE" "{cmake_size}"')

            cmake_unit_addr_int = 'NONE' if node.unit_addr is None else hex(node.unit_addr)

            cmake_props.append(f'"DT_UNIT_ADDR|{node.path}" "{cmake_unit_addr_int}"')

    for comp in compatible2paths:
        cmake_path = to_cmake_list(compatible2paths[comp])

        cmake_comp = f'DT_COMP|{comp}'
        cmake_props.append(f'"{cmake_comp}" "{cmake_path}"')

    cpu_paths = [node.path for node in edt.cpus]
    if cpu_paths:
        cmake_props.append(f'"DT_CPU" "{to_cmake_list(cpu_paths)}"')

    okay_cpu_paths = [node.path for node in edt.cpus if node.status == "okay"]
    if okay_cpu_paths:
        cmake_props.append(f'"DT_CPU|STATUS_OKAY" "{to_cmake_list(okay_cpu_paths)}"')

    with open(args.cmake_out, "w", encoding="utf-8") as cmake_file:
        print("set_target_properties(${DEVICETREE_TARGET}", file=cmake_file)
        print("  PROPERTIES", file=cmake_file)
        print("\n".join(f"    {prop}" for prop in cmake_props), file=cmake_file)
        print(")", file=cmake_file)


if __name__ == "__main__":
    main()
