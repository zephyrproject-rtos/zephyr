# Copyright (c) 2019 Nordic Semiconductor ASA
# Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
# SPDX-License-Identifier: BSD-3-Clause

import contextlib
from copy import deepcopy
import io
from logging import WARNING
import os
from pathlib import Path
import textwrap

import pytest

from devicetree import edtlib

# Test suite for edtlib.py.
#
# Run it using pytest (https://docs.pytest.org/en/stable/usage.html):
#
#   $ pytest testedtlib.py
#
# See the comment near the top of testdtlib.py for additional pytest advice.
#
# test.dts is the main test file. test-bindings/ and test-bindings-2/ has
# bindings. The tests mostly use string comparisons via the various __repr__()
# methods.

HERE = os.path.dirname(__file__)

@contextlib.contextmanager
def from_here():
    # Convenience hack to minimize diff from zephyr.
    cwd = os.getcwd()
    try:
        os.chdir(HERE)
        yield
    finally:
        os.chdir(cwd)

def hpath(filename):
    '''Convert 'filename' to the host path syntax.'''
    return os.fspath(Path(filename))

def test_warnings(caplog):
    '''Tests for situations that should cause warnings.'''

    with from_here(): edtlib.EDT("test.dts", ["test-bindings"])

    enums_hpath = hpath('test-bindings/enums.yaml')
    expected_warnings = [
        f"'oldprop' is marked as deprecated in 'properties:' in '{hpath('test-bindings/deprecated.yaml')}' for node /test-deprecated (set in /test-deprecated).",
        "unit address and first address in 'reg' (0x1) don't match for /reg-zero-size-cells/node",
        "unit address and first address in 'reg' (0x5) don't match for /reg-ranges/parent/node",
        "unit address and first address in 'reg' (0x30000000200000001) don't match for /reg-nested-ranges/grandparent/parent/node",
        f"compatible 'enums' in binding '{enums_hpath}' has non-tokenizable enum for property 'string-enum': 'foo bar', 'foo_bar'",
        f"compatible 'enums' in binding '{enums_hpath}' has enum for property 'tokenizable-lower-enum' that is only tokenizable in lowercase: 'bar', 'BAR'",
    ]
    assert caplog.record_tuples == [('devicetree.edtlib', WARNING, warning_message)
                                    for warning_message in expected_warnings]

def test_interrupts():
    '''Tests for the interrupts property.'''
    with from_here():
        edt = edtlib.EDT("test.dts", ["test-bindings"])

    node = edt.get_node("/interrupt-parent-test/node")
    controller = edt.get_node('/interrupt-parent-test/controller')
    assert node.interrupts == [
        edtlib.ControllerAndData(node=node, controller=controller, data={'one': 1, 'two': 2, 'three': 3}, name='foo', basename=None),
        edtlib.ControllerAndData(node=node, controller=controller, data={'one': 4, 'two': 5, 'three': 6}, name='bar', basename=None)
    ]

    node = edt.get_node("/interrupts-extended-test/node")
    controller_0 = edt.get_node('/interrupts-extended-test/controller-0')
    controller_1 = edt.get_node('/interrupts-extended-test/controller-1')
    controller_2 = edt.get_node('/interrupts-extended-test/controller-2')
    assert node.interrupts == [
        edtlib.ControllerAndData(node=node, controller=controller_0, data={'one': 1}, name=None, basename=None),
        edtlib.ControllerAndData(node=node, controller=controller_1, data={'one': 2, 'two': 3}, name=None, basename=None),
        edtlib.ControllerAndData(node=node, controller=controller_2, data={'one': 4, 'two': 5, 'three': 6}, name=None, basename=None)
    ]

    node = edt.get_node("/interrupt-map-test/node@0")
    controller_0 = edt.get_node('/interrupt-map-test/controller-0')
    controller_1 = edt.get_node('/interrupt-map-test/controller-1')
    controller_2 = edt.get_node('/interrupt-map-test/controller-2')

    assert node.interrupts == [
        edtlib.ControllerAndData(node=node, controller=controller_0, data={'one': 0}, name=None, basename=None),
        edtlib.ControllerAndData(node=node, controller=controller_1, data={'one': 0, 'two': 1}, name=None, basename=None),
        edtlib.ControllerAndData(node=node, controller=controller_2, data={'one': 0, 'two': 0, 'three': 2}, name=None, basename=None)
    ]

    node = edt.get_node("/interrupt-map-test/node@1")
    assert node.interrupts == [
        edtlib.ControllerAndData(node=node, controller=controller_0, data={'one': 3}, name=None, basename=None),
        edtlib.ControllerAndData(node=node, controller=controller_1, data={'one': 0, 'two': 4}, name=None, basename=None),
        edtlib.ControllerAndData(node=node, controller=controller_2, data={'one': 0, 'two': 0, 'three': 5}, name=None, basename=None)
    ]

    node = edt.get_node("/interrupt-map-test/node@2")
    assert node.interrupts == [
        edtlib.ControllerAndData(node=node, controller=controller_0, data={'one': 0}, name=None, basename=None),
        edtlib.ControllerAndData(node=node, controller=controller_1, data={'one': 0, 'two': 1}, name=None, basename=None),
        edtlib.ControllerAndData(node=node, controller=controller_2, data={'one': 0, 'two': 0, 'three': 2}, name=None, basename=None)
    ]

    node = edt.get_node("/interrupt-map-test/node@3")
    assert node.interrupts == [
        edtlib.ControllerAndData(node=node, controller=controller_0, data={'one': 0}, name=None, basename=None),
        edtlib.ControllerAndData(node=node, controller=controller_1, data={'one': 0, 'two': 1}, name=None, basename=None),
        edtlib.ControllerAndData(node=node, controller=controller_2, data={'one': 0, 'two': 0, 'three': 2}, name=None, basename=None)
    ]

    node = edt.get_node("/interrupt-map-test/node@4")
    assert node.interrupts == [
        edtlib.ControllerAndData(node=node, controller=controller_0, data={'one': 3}, name=None, basename=None),
        edtlib.ControllerAndData(node=node, controller=controller_1, data={'one': 0, 'two': 4}, name=None, basename=None),
        edtlib.ControllerAndData(node=node, controller=controller_2, data={'one': 0, 'two': 0, 'three': 5}, name=None, basename=None)
    ]

    node = edt.get_node("/interrupt-map-test/node@100000004")
    assert node.interrupts == [
        edtlib.ControllerAndData(node=node, controller=controller_0, data={'one': 3}, name=None, basename=None),
        edtlib.ControllerAndData(node=node, controller=controller_1, data={'one': 0, 'two': 4}, name=None, basename=None),
        edtlib.ControllerAndData(node=node, controller=controller_2, data={'one': 0, 'two': 0, 'three': 5}, name=None, basename=None)
    ]

    node = edt.get_node("/interrupt-map-bitops-test/node@70000000e")
    assert node.interrupts == [
        edtlib.ControllerAndData(node=node, controller=edt.get_node('/interrupt-map-bitops-test/controller'), data={'one': 3, 'two': 2}, name=None, basename=None)
    ]


def test_maps():
    '''Tests for the maps property.'''
    with from_here():
        edt = edtlib.EDT("test.dts", ["test-bindings"])

    nexus = edt.get_node("/interrupt-map-test/nexus")
    controller_0 = edt.get_node("/interrupt-map-test/controller-0")
    controller_1 = edt.get_node("/interrupt-map-test/controller-1")
    controller_2 = edt.get_node("/interrupt-map-test/controller-2")
    controller_no_addr = edt.get_node("/interrupt-map-no-address/controller")

    assert len(nexus.maps.keys()) == 1
    assert "interrupt" in nexus.maps

    entries = nexus.maps["interrupt"]
    assert len(entries) == 7

    assert entries[0] == edtlib.MapEntry(
        node=nexus,
        child_addresses=[0, 0],
        child_specifiers=[0, 0],
        parent=controller_0,
        parent_addresses=[0],
        parent_specifiers=[0],
        basename="interrupt",
    )

    assert entries[1] == edtlib.MapEntry(
        node=nexus,
        child_addresses=[0, 0],
        child_specifiers=[0, 1],
        parent=controller_1,
        parent_addresses=[0, 0],
        parent_specifiers=[0, 1],
        basename="interrupt",
    )

    assert entries[2] == edtlib.MapEntry(
        node=nexus,
        child_addresses=[0, 0],
        child_specifiers=[0, 2],
        parent=controller_2,
        parent_addresses=[0, 0, 0],
        parent_specifiers=[0, 0, 2],
        basename="interrupt",
    )

    assert entries[3] == edtlib.MapEntry(
        node=nexus,
        child_addresses=[0, 1],
        child_specifiers=[0, 0],
        parent=controller_0,
        parent_addresses=[0],
        parent_specifiers=[3],
        basename="interrupt",
    )

    assert entries[4] == edtlib.MapEntry(
        node=nexus,
        child_addresses=[0, 1],
        child_specifiers=[0, 1],
        parent=controller_1,
        parent_addresses=[0, 0],
        parent_specifiers=[0, 4],
        basename="interrupt",
    )

    assert entries[5] == edtlib.MapEntry(
        node=nexus,
        child_addresses=[0, 1],
        child_specifiers=[0, 2],
        parent=controller_2,
        parent_addresses=[0, 0, 0],
        parent_specifiers=[0, 0, 5],
        basename="interrupt",
    )

    assert entries[6] == edtlib.MapEntry(
        node=nexus,
        child_addresses=[0, 1],
        child_specifiers=[1, 0],
        parent=controller_no_addr,
        parent_addresses=[],
        parent_specifiers=[6],
        basename="interrupt",
    )

    empty = edt.get_node("/interrupt-map-test/empty")
    assert len(empty.maps) == 1
    assert "interrupt" in empty.maps
    assert len(empty.maps["interrupt"]) == 0

def test_ranges():
    '''Tests for the ranges property'''
    with from_here():
        edt = edtlib.EDT("test.dts", ["test-bindings"])

    node = edt.get_node("/reg-ranges/parent")
    assert node.ranges == [
        edtlib.Range(node=node, child_bus_cells=0x1, child_bus_addr=0x1, parent_bus_cells=0x2, parent_bus_addr=0xa0000000b, length_cells=0x1, length=0x1),
        edtlib.Range(node=node, child_bus_cells=0x1, child_bus_addr=0x2, parent_bus_cells=0x2, parent_bus_addr=0xc0000000d, length_cells=0x1, length=0x2),
        edtlib.Range(node=node, child_bus_cells=0x1, child_bus_addr=0x4, parent_bus_cells=0x2, parent_bus_addr=0xe0000000f, length_cells=0x1, length=0x1)
    ]

    node = edt.get_node("/reg-nested-ranges/grandparent")
    assert node.ranges == [
        edtlib.Range(node=node, child_bus_cells=0x2, child_bus_addr=0x0, parent_bus_cells=0x3, parent_bus_addr=0x30000000000000000, length_cells=0x2, length=0x200000002)
    ]

    node = edt.get_node("/reg-nested-ranges/grandparent/parent")
    assert node.ranges == [
        edtlib.Range(node=node, child_bus_cells=0x1, child_bus_addr=0x0, parent_bus_cells=0x2, parent_bus_addr=0x200000000, length_cells=0x1, length=0x2)
    ]

    assert edt.get_node("/ranges-zero-cells/node").ranges == []

    node = edt.get_node("/ranges-zero-parent-cells/node")
    assert node.ranges == [
        edtlib.Range(node=node, child_bus_cells=0x1, child_bus_addr=0xa, parent_bus_cells=0x0, parent_bus_addr=None, length_cells=0x0, length=None),
        edtlib.Range(node=node, child_bus_cells=0x1, child_bus_addr=0x1a, parent_bus_cells=0x0, parent_bus_addr=None, length_cells=0x0, length=None),
        edtlib.Range(node=node, child_bus_cells=0x1, child_bus_addr=0x2a, parent_bus_cells=0x0, parent_bus_addr=None, length_cells=0x0, length=None)
    ]

    node = edt.get_node("/ranges-one-address-cells/node")
    assert node.ranges == [
        edtlib.Range(node=node, child_bus_cells=0x1, child_bus_addr=0xa, parent_bus_cells=0x0, parent_bus_addr=None, length_cells=0x1, length=0xb),
        edtlib.Range(node=node, child_bus_cells=0x1, child_bus_addr=0x1a, parent_bus_cells=0x0, parent_bus_addr=None, length_cells=0x1, length=0x1b),
        edtlib.Range(node=node, child_bus_cells=0x1, child_bus_addr=0x2a, parent_bus_cells=0x0, parent_bus_addr=None, length_cells=0x1, length=0x2b)
    ]

    node = edt.get_node("/ranges-one-address-two-size-cells/node")
    assert node.ranges == [
        edtlib.Range(node=node, child_bus_cells=0x1, child_bus_addr=0xa, parent_bus_cells=0x0, parent_bus_addr=None, length_cells=0x2, length=0xb0000000c),
        edtlib.Range(node=node, child_bus_cells=0x1, child_bus_addr=0x1a, parent_bus_cells=0x0, parent_bus_addr=None, length_cells=0x2, length=0x1b0000001c),
        edtlib.Range(node=node, child_bus_cells=0x1, child_bus_addr=0x2a, parent_bus_cells=0x0, parent_bus_addr=None, length_cells=0x2, length=0x2b0000002c)
    ]

    node = edt.get_node("/ranges-two-address-cells/node@1")
    assert node.ranges == [
        edtlib.Range(node=node, child_bus_cells=0x2, child_bus_addr=0xa0000000b, parent_bus_cells=0x1, parent_bus_addr=0xc, length_cells=0x1, length=0xd),
        edtlib.Range(node=node, child_bus_cells=0x2, child_bus_addr=0x1a0000001b, parent_bus_cells=0x1, parent_bus_addr=0x1c, length_cells=0x1, length=0x1d),
        edtlib.Range(node=node, child_bus_cells=0x2, child_bus_addr=0x2a0000002b, parent_bus_cells=0x1, parent_bus_addr=0x2c, length_cells=0x1, length=0x2d)
    ]

    node = edt.get_node("/ranges-two-address-two-size-cells/node@1")
    assert node.ranges == [
        edtlib.Range(node=node, child_bus_cells=0x2, child_bus_addr=0xa0000000b, parent_bus_cells=0x1, parent_bus_addr=0xc, length_cells=0x2, length=0xd0000000e),
        edtlib.Range(node=node, child_bus_cells=0x2, child_bus_addr=0x1a0000001b, parent_bus_cells=0x1, parent_bus_addr=0x1c, length_cells=0x2, length=0x1d0000001e),
        edtlib.Range(node=node, child_bus_cells=0x2, child_bus_addr=0x2a0000002b, parent_bus_cells=0x1, parent_bus_addr=0x2c, length_cells=0x2, length=0x2d0000001d)
    ]

    node = edt.get_node("/ranges-three-address-cells/node@1")
    assert node.ranges == [
        edtlib.Range(node=node, child_bus_cells=0x3, child_bus_addr=0xa0000000b0000000c, parent_bus_cells=0x2, parent_bus_addr=0xd0000000e, length_cells=0x1, length=0xf),
        edtlib.Range(node=node, child_bus_cells=0x3, child_bus_addr=0x1a0000001b0000001c, parent_bus_cells=0x2, parent_bus_addr=0x1d0000001e, length_cells=0x1, length=0x1f),
        edtlib.Range(node=node, child_bus_cells=0x3, child_bus_addr=0x2a0000002b0000002c, parent_bus_cells=0x2, parent_bus_addr=0x2d0000002e, length_cells=0x1, length=0x2f)
    ]

    node = edt.get_node("/ranges-three-address-two-size-cells/node@1")
    assert node.ranges == [
        edtlib.Range(node=node, child_bus_cells=0x3, child_bus_addr=0xa0000000b0000000c, parent_bus_cells=0x2, parent_bus_addr=0xd0000000e, length_cells=0x2, length=0xf00000010),
        edtlib.Range(node=node, child_bus_cells=0x3, child_bus_addr=0x1a0000001b0000001c, parent_bus_cells=0x2, parent_bus_addr=0x1d0000001e, length_cells=0x2, length=0x1f00000110),
        edtlib.Range(node=node, child_bus_cells=0x3, child_bus_addr=0x2a0000002b0000002c, parent_bus_cells=0x2, parent_bus_addr=0x2d0000002e, length_cells=0x2, length=0x2f00000210)
    ]

def test_dma_ranges_undeclared(tmp_path):
    '''dma-ranges, like ranges, need not be declared in the binding'''
    # 'defaults' declares properties, but not dma-ranges
    dts_file = tmp_path / "dma-ranges.dts"
    dts_file.write_text("""\
/dts-v1/;

/ {
	#address-cells = <1>;
	#size-cells = <1>;

	node {
		compatible = "defaults";
		#address-cells = <1>;
		#size-cells = <1>;
		dma-ranges = <0x0 0x10000000 0x1000>;
	};
};
""", encoding="utf-8")
    with from_here():
        edt = edtlib.EDT(str(dts_file), ["test-bindings"])

    node = edt.get_node("/node")
    assert node.dma_ranges == [
        edtlib.Range(node=node, child_bus_cells=0x1, child_bus_addr=0x0, parent_bus_cells=0x1, parent_bus_addr=0x10000000, length_cells=0x1, length=0x1000)
    ]

def test_reg():
    '''Tests for the regs property'''
    with from_here():
        edt = edtlib.EDT("test.dts", ["test-bindings"])

    def verify_regs(node, expected_tuples):
        regs = node.regs
        assert len(regs) == len(expected_tuples)
        for reg, expected_tuple in zip(regs, expected_tuples):
            name, addr, size = expected_tuple
            assert reg.node is node
            assert reg.name == name
            assert reg.addr == addr
            assert reg.size == size

    verify_regs(edt.get_node("/reg-zero-address-cells/node"),
                [('foo', None, 0x1),
                 ('bar', None, 0x2)])

    verify_regs(edt.get_node("/reg-zero-size-cells/node"),
                [(None, 0x1, None),
                 (None, 0x2, None)])

    verify_regs(edt.get_node("/reg-ranges/parent/node"),
                [(None, 0x5, 0x1),
                 (None, 0xe0000000f, 0x1),
                 (None, 0xc0000000e, 0x1),
                 (None, 0xc0000000d, 0x1),
                 (None, 0xa0000000b, 0x1),
                 (None, 0x0, 0x1)])

    verify_regs(edt.get_node("/reg-nested-ranges/grandparent/parent/node"),
                [(None, 0x30000000200000001, 0x1)])

def test_pinctrl():
    '''Test 'pinctrl-<index>'.'''
    with from_here():
        edt = edtlib.EDT("test.dts", ["test-bindings"])

    node = edt.get_node("/pinctrl/dev")
    state_1 = edt.get_node('/pinctrl/pincontroller/state-1')
    state_2 = edt.get_node('/pinctrl/pincontroller/state-2')
    assert node.pinctrls == [
        edtlib.PinCtrl(node=node, name='zero', conf_nodes=[]),
        edtlib.PinCtrl(node=node, name='one', conf_nodes=[state_1]),
        edtlib.PinCtrl(node=node, name='two', conf_nodes=[state_1, state_2])
    ]

def test_hierarchy():
    '''Test Node.parent and Node.children'''
    with from_here():
        edt = edtlib.EDT("test.dts", ["test-bindings"])

    assert edt.get_node("/").parent is None

    assert str(edt.get_node("/parent/child-1").parent) == \
        "<Node /parent in 'test.dts', no binding>"

    assert str(edt.get_node("/parent/child-2/grandchild").parent) == \
        "<Node /parent/child-2 in 'test.dts', no binding>"

    assert str(edt.get_node("/parent").children) == \
        "{'child-1': <Node /parent/child-1 in 'test.dts', no binding>, 'child-2': <Node /parent/child-2 in 'test.dts', no binding>}"

    assert edt.get_node("/parent/child-1").children == {}

def test_child_index():
    '''Test Node.child_index.'''
    with from_here():
        edt = edtlib.EDT("test.dts", ["test-bindings"])

    parent, child_1, child_2 = [edt.get_node(path) for path in
                                ("/parent",
                                 "/parent/child-1",
                                 "/parent/child-2")]
    assert parent.child_index(child_1) == 0
    assert parent.child_index(child_2) == 1
    with pytest.raises(KeyError):
        parent.child_index(parent)

def test_include():
    '''Test 'include:' and the legacy 'inherits: !include ...' in bindings'''
    with from_here():
        edt = edtlib.EDT("test.dts", ["test-bindings"])

    binding_include = edt.get_node("/binding-include")

    assert binding_include.description == "Parent binding"

    verify_props(binding_include,
                 ['foo', 'bar', 'baz', 'qaz'],
                 ['int', 'int', 'int', 'int'],
                 [0, 1, 2, 3])

    verify_props(edt.get_node("/binding-include/child"),
                 ['foo', 'bar', 'baz', 'qaz'],
                 ['int', 'int', 'int', 'int'],
                 [0, 1, 2, 3])

def test_class_merge():
    '''Test the union merge of the 'class:' key across includes.'''
    fname2path = {'class-base-1.yaml': 'test-bindings-include/class-base-1.yaml',
                  'class-base-2.yaml': 'test-bindings-include/class-base-2.yaml'}

    with from_here():
        binding = edtlib.Binding('test-bindings-include/class-base-1.yaml', {})
    assert binding.classes == ['class-a']

    with from_here():
        binding = edtlib.Binding('test-bindings-include/class-base-2.yaml', {})
    assert binding.classes == ['class-b', 'class-a']

    # The including binding's own 'class:' comes first, then the included
    # bindings' classes in include order, without duplicates.
    with from_here():
        binding = edtlib.Binding('test-bindings-include/class-union.yaml',
                                 fname2path)
    assert binding.classes == ['class-c', 'class-a', 'class-b']

    # The union also applies at child-binding roots.
    with from_here():
        binding = edtlib.Binding(
            'test-bindings-include/class-child-union.yaml',
            {'class-child-base.yaml':
             'test-bindings-include/class-child-base.yaml'})
    assert binding.classes == []
    assert binding.child_binding.classes == ['class-child-b', 'class-child-a']

    # Malformed names and duplicates are rejected.
    for fname in ('class-bad-name.yaml', 'class-bad-start.yaml',
                  'class-dup.yaml'):
        with from_here():
            with pytest.raises(edtlib.EDTError):
                edtlib.Binding(f'test-bindings-include/{fname}', {})

def test_declared_classes():
    '''Test the list of the classes that the binding files declare.'''

    # None of these bindings matches a node. The classes are collected
    # from the top-level and child-binding 'class:' keys of all files,
    # and malformed names are left out.
    with from_here():
        edt = edtlib.EDT("test-multidir.dts", ["test-bindings-include"])
    assert edt.declared_classes == ['class-a', 'class-b', 'class-c',
                                    'class-child-a', 'class-child-b']

    with from_here():
        edt = edtlib.EDT("test-multidir.dts", ["test-bindings-2"])
    assert edt.declared_classes == []

def test_include_filters():
    '''Test property-allowlist and property-blocklist in an include.'''

    fname2path = {'include.yaml': 'test-bindings-include/include.yaml',
                  'include-2.yaml': 'test-bindings-include/include-2.yaml'}

    with pytest.raises(edtlib.EDTError) as e:
        with from_here():
            edtlib.Binding("test-bindings-include/allow-and-blocklist.yaml", fname2path)
    assert ("should not specify both 'property-allowlist:' and 'property-blocklist:'"
            in str(e.value))

    with pytest.raises(edtlib.EDTError) as e:
        with from_here():
            edtlib.Binding("test-bindings-include/allow-and-blocklist-child.yaml", fname2path)
    assert ("should not specify both 'property-allowlist:' and 'property-blocklist:'"
            in str(e.value))

    with pytest.raises(edtlib.EDTError) as e:
        with from_here():
            edtlib.Binding("test-bindings-include/allow-not-list.yaml", fname2path)
    value_str = str(e.value)
    assert value_str.startswith("'property-allowlist' value")
    assert value_str.endswith("should be a list")

    with pytest.raises(edtlib.EDTError) as e:
        with from_here():
            edtlib.Binding("test-bindings-include/block-not-list.yaml", fname2path)
    value_str = str(e.value)
    assert value_str.startswith("'property-blocklist' value")
    assert value_str.endswith("should be a list")

    with pytest.raises(edtlib.EDTError) as e:
        with from_here():
            binding = edtlib.Binding("test-bindings-include/include-invalid-keys.yaml", fname2path)
    value_str = str(e.value)
    assert value_str.startswith(
        "'include:' in 'test-bindings-include/include-invalid-keys.yaml' should not have these "
        "unexpected contents: ")
    assert 'bad-key-1' in value_str
    assert 'bad-key-2' in value_str

    with pytest.raises(edtlib.EDTError) as e:
        with from_here():
            binding = edtlib.Binding("test-bindings-include/include-invalid-type.yaml", fname2path)
    value_str = str(e.value)
    assert value_str.startswith(
        "'include:' in 'test-bindings-include/include-invalid-type.yaml' "
        "should be a string or list, but has type ")

    with pytest.raises(edtlib.EDTError) as e:
        with from_here():
            binding = edtlib.Binding("test-bindings-include/include-no-name.yaml", fname2path)
    value_str = str(e.value)
    assert value_str.startswith("'include:' element")
    assert value_str.endswith(
        "in 'test-bindings-include/include-no-name.yaml' should have a 'name' key")

    with from_here():
        binding = edtlib.Binding("test-bindings-include/allowlist.yaml", fname2path)
        assert set(binding.prop2specs.keys()) == {'x'}  # 'x' is allowed

        binding = edtlib.Binding("test-bindings-include/empty-allowlist.yaml", fname2path)
        assert set(binding.prop2specs.keys()) == set()  # nothing is allowed

        binding = edtlib.Binding("test-bindings-include/blocklist.yaml", fname2path)
        assert set(binding.prop2specs.keys()) == {'y', 'z'}  # 'x' is blocked

        binding = edtlib.Binding("test-bindings-include/empty-blocklist.yaml", fname2path)
        assert set(binding.prop2specs.keys()) == {'x', 'y', 'z'}  # nothing is blocked

        binding = edtlib.Binding("test-bindings-include/intermixed.yaml", fname2path)
        assert set(binding.prop2specs.keys()) == {'x', 'a'}

        binding = edtlib.Binding("test-bindings-include/include-no-list.yaml", fname2path)
        assert set(binding.prop2specs.keys()) == {'x', 'y', 'z'}

        binding = edtlib.Binding("test-bindings-include/filter-child-bindings.yaml", fname2path)
        child = binding.child_binding
        grandchild = child.child_binding
        assert set(binding.prop2specs.keys()) == {'x'}
        assert set(child.prop2specs.keys()) == {'child-prop-2'}
        assert set(grandchild.prop2specs.keys()) == {'grandchild-prop-1'}

        binding = edtlib.Binding("test-bindings-include/allow-and-blocklist-multilevel.yaml",
                                 fname2path)
        assert set(binding.prop2specs.keys()) == {'x'}  # 'x' is allowed
        child = binding.child_binding
        assert set(child.prop2specs.keys()) == {'child-prop-1', 'child-prop-2',
                                                'x', 'z'}  # root level 'y' is blocked

def test_include_filters_inherited_bindings() -> None:
    '''Test the basics of filtering properties inherited via an intermediary binding file.

    Use-case "B includes I includes X":
    - X is a base binding file, specifying common properties
    - I is an intermediary binding file, which includes X without modification
      nor filter
    - B includes I, filtering the properties it chooses to inherit
      with an allowlist or a blocklist

    Checks that the properties inherited from X via I are actually filtered
    as B intends to.
    '''
    fname2path = {
        # Base binding file, specifies a few properties up to the grandchild-binding level.
        "simple.yaml": "test-bindings-include/simple.yaml",
        # 'include:'s the base file above, without modification nor filter
        "simple_inherit.yaml": "test-bindings-include/simple_inherit.yaml",
    }
    with from_here():
        binding = edtlib.Binding(
            # Filters inherited specifications with an allowlist.
            "test-bindings-include/simple_filter_allowlist.yaml",
            fname2path,
            require_compatible=False,
            require_description=False,
        )
    # Only property allowed.
    assert {"prop-1"} == set(binding.prop2specs.keys())

    with from_here():
        binding = edtlib.Binding(
            # Filters inherited specifications with a blocklist.
            "test-bindings-include/simple_filter_blocklist.yaml",
            fname2path,
            require_compatible=False,
            require_description=False,
        )
    # Only non blocked property.
    assert {"prop-1"} == set(binding.prop2specs.keys())

def test_include_filters_inherited_child_bindings() -> None:
    '''Test the basics of filtering properties inherited via an intermediary binding file
    (child-binding level).

    See also: test_include_filters_inherited_bindings()
    '''
    fname2path = {
        "simple.yaml": "test-bindings-include/simple.yaml",
        "simple_inherit.yaml": "test-bindings-include/simple_inherit.yaml",
    }
    with from_here():
        binding = edtlib.Binding(
            "test-bindings-include/simple_filter_allowlist.yaml",
            fname2path,
            require_compatible=False,
            require_description=False,
        )
    assert binding.child_binding
    child_binding = binding.child_binding
    # Only property allowed.
    assert {"child-prop-1"} == set(child_binding.prop2specs.keys())

    with from_here():
        binding = edtlib.Binding(
            "test-bindings-include/simple_filter_blocklist.yaml",
            fname2path,
            require_compatible=False,
            require_description=False,
        )
    # Only non blocked property.
    assert binding.child_binding
    child_binding = binding.child_binding
    assert {"child-prop-1"} == set(child_binding.prop2specs.keys())

def test_include_filters_inherited_grandchild_bindings() -> None:
    '''Test the basics of filtering properties inherited via an intermediary binding file
    (grandchild-binding level).

    See also: test_include_filters_inherited_bindings()
    '''
    fname2path = {
        "simple.yaml": "test-bindings-include/simple.yaml",
        "simple_inherit.yaml": "test-bindings-include/simple_inherit.yaml",
    }
    with from_here():
        binding = edtlib.Binding(
            "test-bindings-include/simple_filter_allowlist.yaml",
            fname2path,
            require_compatible=False,
            require_description=False,
        )
    assert binding.child_binding
    child_binding = binding.child_binding
    assert child_binding.child_binding
    grandchild_binding = child_binding.child_binding
    # Only property allowed.
    assert {"grandchild-prop-1"} == set(grandchild_binding.prop2specs.keys())

    with from_here():
        binding = edtlib.Binding(
            "test-bindings-include/simple_filter_blocklist.yaml",
            fname2path,
            require_compatible=False,
            require_description=False,
        )
    assert binding.child_binding
    child_binding = binding.child_binding
    assert child_binding.child_binding
    grandchild_binding = child_binding.child_binding
    # Only non blocked property.
    assert {"grandchild-prop-1"} == set(grandchild_binding.prop2specs.keys())

def test_bus():
    '''Test 'bus:' and 'on-bus:' in bindings'''
    with from_here():
        edt = edtlib.EDT("test.dts", ["test-bindings"])

    assert isinstance(edt.get_node("/buses/foo-bus").buses, list)
    assert "foo" in edt.get_node("/buses/foo-bus").buses

    # foo-bus does not itself appear on a bus
    assert isinstance(edt.get_node("/buses/foo-bus").on_buses, list)
    assert not edt.get_node("/buses/foo-bus").on_buses
    assert edt.get_node("/buses/foo-bus").bus_node is None

    # foo-bus/node1 is not a bus node...
    assert isinstance(edt.get_node("/buses/foo-bus/node1").buses, list)
    assert not edt.get_node("/buses/foo-bus/node1").buses
    # ...but is on a bus
    assert isinstance(edt.get_node("/buses/foo-bus/node1").on_buses, list)
    assert "foo" in edt.get_node("/buses/foo-bus/node1").on_buses
    assert edt.get_node("/buses/foo-bus/node1").bus_node.path == \
        "/buses/foo-bus"

    # foo-bus/node2 is not a bus node...
    assert isinstance(edt.get_node("/buses/foo-bus/node2").buses, list)
    assert not edt.get_node("/buses/foo-bus/node2").buses
    # ...but is on a bus
    assert isinstance(edt.get_node("/buses/foo-bus/node2").on_buses, list)
    assert "foo" in edt.get_node("/buses/foo-bus/node2").on_buses

    # no-bus-node is not a bus node...
    assert isinstance(edt.get_node("/buses/no-bus-node").buses, list)
    assert not edt.get_node("/buses/no-bus-node").buses
    # ... and is not on a bus
    assert isinstance(edt.get_node("/buses/no-bus-node").on_buses, list)
    assert not edt.get_node("/buses/no-bus-node").on_buses

    # Same compatible string, but different bindings from being on different
    # buses
    assert str(edt.get_node("/buses/foo-bus/node1").binding_path) == \
        hpath("test-bindings/device-on-foo-bus.yaml")
    assert str(edt.get_node("/buses/foo-bus/node2").binding_path) == \
        hpath("test-bindings/device-on-any-bus.yaml")
    assert str(edt.get_node("/buses/bar-bus/node").binding_path) == \
        hpath("test-bindings/device-on-bar-bus.yaml")
    assert str(edt.get_node("/buses/no-bus-node").binding_path) == \
        hpath("test-bindings/device-on-any-bus.yaml")

    # foo-bus/node/nested also appears on the foo-bus bus
    assert isinstance(edt.get_node("/buses/foo-bus/node1/nested").on_buses, list)
    assert "foo" in edt.get_node("/buses/foo-bus/node1/nested").on_buses
    assert str(edt.get_node("/buses/foo-bus/node1/nested").binding_path) == \
        hpath("test-bindings/device-on-foo-bus.yaml")

def test_binding_top_key():
    fname2path = {'include.yaml': 'test-bindings-include/include.yaml',
                  'include-2.yaml': 'test-bindings-include/include-2.yaml'}

    with from_here():
        binding = edtlib.Binding("test-bindings/defaults.yaml", fname2path)
    title = binding.title
    description = binding.description
    compatible = binding.compatible
    examples = binding.examples[0]

    assert title == "Test binding"
    assert description == "Property default value test"
    assert compatible == "defaults"
    assert examples == textwrap.dedent("""\
    / {
        leds {
            compatible = "gpio-leds";

            uled: led {
                gpios = <&gpioe 12 GPIO_ACTIVE_HIGH>;
            };
        };

        aliases {
            led0 = &uled;
        };
    };
    """)

def test_child_binding():
    '''Test 'child-binding:' in bindings'''
    with from_here():
        edt = edtlib.EDT("test.dts", ["test-bindings"])
    child1 = edt.get_node("/child-binding/child-1")
    child2 = edt.get_node("/child-binding/child-2")
    grandchild = edt.get_node("/child-binding/child-1/grandchild")

    assert str(child1.binding_path) == hpath("test-bindings/child-binding.yaml")
    assert str(child1.description) == "child node"
    verify_props(child1, ['child-prop'], ['int'], [1])

    assert str(child2.binding_path) == hpath("test-bindings/child-binding.yaml")
    assert str(child2.description) == "child node"
    verify_props(child2, ['child-prop'], ['int'], [3])

    assert str(grandchild.binding_path) == hpath("test-bindings/child-binding.yaml")
    assert str(grandchild.description) == "grandchild node"
    verify_props(grandchild, ['grandchild-prop'], ['int'], [2])

    with from_here():
        binding_file = Path("test-bindings/child-binding.yaml").resolve()
        top = edtlib.Binding(binding_file, {})
    child = top.child_binding
    assert Path(top.path) == binding_file
    assert Path(child.path) == binding_file
    assert top.compatible == 'top-binding'
    assert child.compatible is None

    with from_here():
        binding_file = Path("test-bindings/child-binding-with-compat.yaml").resolve()
        top = edtlib.Binding(binding_file, {})
    child = top.child_binding
    assert Path(top.path) == binding_file
    assert Path(child.path) == binding_file
    assert top.compatible == 'top-binding-with-compat'
    assert child.compatible == 'child-compat'

CHILD_BINDINGS_YAML = '''\
description: child-bindings test

compatible: "child-bindings-top"

child-bindings:
  "^axi-config$":
    description: AXI node
    properties:
      axi-prop:
        type: int
        required: true

  "^queues-config$":
    description: queues node
    properties:
      queues-to-use:
        type: int

    child-bindings:
      "^queue[0-9]$":
        description: queue node
        properties:
          queue-prop:
            type: int
          queue-ref:
            type: phandle

  "^with-compat$":
    compatible: "child-bindings-compat"
    properties:
      compat-prop:
        type: int

child-binding:
  description: fallback node
  properties:
    fallback-prop:
      type: int
'''

CHILD_BINDINGS_DTS = '''\
/dts-v1/;

/ {
	dep {};

	top {
		compatible = "child-bindings-top";

		axi-config {
			axi-prop = <1>;
		};

		queues-config {
			queues-to-use = <2>;

			queue0 {
				queue-prop = <3>;
				queue-ref = <&{/dep}>;
			};

			queue1 {
				queue-prop = <4>;
			};
		};

		other {
			fallback-prop = <5>;
		};

		with-compat {
			compatible = "child-bindings-compat";
			compat-prop = <6>;
		};
	};

	standalone {
		compatible = "child-bindings-compat";
		compat-prop = <7>;
	};
};
'''

def test_child_bindings(tmp_path):
    '''Test 'child-bindings:' in bindings'''
    bindings_dir = tmp_path / "bindings"
    bindings_dir.mkdir()
    binding_file = bindings_dir / "child-bindings-top.yaml"
    binding_file.write_text(CHILD_BINDINGS_YAML)
    dts_file = tmp_path / "child-bindings.dts"
    dts_file.write_text(CHILD_BINDINGS_DTS)

    edt = edtlib.EDT(dts_file, [bindings_dir])

    axi = edt.get_node("/top/axi-config")
    assert axi.description == "AXI node"
    assert axi.binding_path == str(binding_file)
    verify_props(axi, ['axi-prop'], ['int'], [1])

    queues = edt.get_node("/top/queues-config")
    assert queues.description == "queues node"
    verify_props(queues, ['queues-to-use'], ['int'], [2])

    queue0 = edt.get_node("/top/queues-config/queue0")
    queue1 = edt.get_node("/top/queues-config/queue1")
    assert queue0.description == "queue node"
    assert queue1.description == "queue node"
    verify_props(queue0, ['queue-prop'], ['int'], [3])
    verify_props(queue1, ['queue-prop'], ['int'], [4])

    other = edt.get_node("/top/other")
    assert other.description == "fallback node"
    verify_props(other, ['fallback-prop'], ['int'], [5])

    # Child bindings with a compatible are registered like any other
    # binding, so they also apply to nodes that are not children.
    for path, value in [("/top/with-compat", 6), ("/standalone", 7)]:
        node = edt.get_node(path)
        assert node.matching_compat == "child-bindings-compat"
        verify_props(node, ['compat-prop'], ['int'], [value])

    # A phandle in a node matched by a pattern makes the parent device
    # depend on the target, as with 'child-binding:'.
    dep = edt.get_node("/dep")
    top = edt.get_node("/top")
    assert dep in top.depends_on
    assert top in dep.required_by

    binding = edtlib.Binding(str(binding_file), {})
    assert list(binding.child_bindings) == [
        "^axi-config$", "^queues-config$", "^with-compat$"
    ]
    assert binding.child_binding_for("axi-config") is \
        binding.child_bindings["^axi-config$"]
    assert binding.child_binding_for("axi-config-2") is binding.child_binding
    assert binding.all_child_bindings() == [
        binding.child_binding, *binding.child_bindings.values()
    ]

    queues_binding = binding.child_bindings["^queues-config$"]
    assert queues_binding.child_binding is None
    assert queues_binding.child_binding_for("queue7") is \
        queues_binding.child_bindings["^queue[0-9]$"]
    assert queues_binding.child_binding_for("other") is None

def test_child_bindings_unanchored(tmp_path):
    '''Test that 'child-bindings:' patterns are not anchored'''
    binding_file = tmp_path / "unanchored.yaml"
    binding_file.write_text('''\
description: unanchored patterns

child-bindings:
  "queue":
    description: queue node
''')
    binding = edtlib.Binding(str(binding_file), {}, require_compatible=False)
    queue = binding.child_bindings["queue"]
    assert binding.child_binding_for("queue0") is queue
    assert binding.child_binding_for("rx-queue@1") is queue
    assert binding.child_binding_for("other") is None

def test_child_bindings_errs(tmp_path):
    '''Test errors for malformed or ambiguous 'child-bindings:' '''
    binding_file = tmp_path / "bad-child-bindings.yaml"
    path = str(binding_file)

    def check_binding_err(yaml_content, expected_err):
        binding_file.write_text(yaml_content)
        with pytest.raises(edtlib.EDTError) as e:
            edtlib.Binding(path, {}, require_compatible=False)
        assert str(e.value) == expected_err

    check_binding_err('''\
description: test
child-bindings: [foo]
''', f"malformed 'child-bindings:' in {path}, expected a dictionary "
     "mapping node name patterns to bindings")

    check_binding_err('''\
description: test
child-bindings:
  "^foo(": {}
''', f"invalid node name pattern '^foo(' in 'child-bindings:' in {path}: "
     "missing ), unterminated subpattern at position 4")

    check_binding_err('''\
description: test
child-bindings:
  "^foo$": bar
''', f"malformed '^foo$:' in 'child-bindings:' in {path}, expected a "
     "binding (dictionary with keys/values)")

    binding_file.write_text('''\
description: test
child-bindings:
  "^queue":
    description: queue
  "[0-9]$":
    description: numbered
''')
    binding = edtlib.Binding(path, {}, require_compatible=False)
    assert binding.child_binding_for("queue") is \
        binding.child_bindings["^queue"]
    with pytest.raises(edtlib.EDTError) as e:
        binding.child_binding_for("queue0")
    assert str(e.value) == \
        (f"node name 'queue0' matches several 'child-bindings:' patterns "
         f"in {path}: '^queue', '[0-9]$'")

def test_child_bindings_include(tmp_path):
    '''Test merging and filtering 'child-bindings:' from included files'''
    (tmp_path / "base.yaml").write_text('''\
child-bindings:
  "^cfg$":
    class: class-a
    properties:
      cfg-prop-1:
        type: int
      cfg-prop-2:
        type: int
    child-bindings:
      "^queue[0-9]$":
        properties:
          queue-prop-1:
            type: int
          queue-prop-2:
            type: int
  "^other$":
    properties:
      other-prop:
        type: int
''')
    fname2path = {"base.yaml": str(tmp_path / "base.yaml")}

    binding_file = tmp_path / "merge.yaml"
    binding_file.write_text('''\
description: merge test
include: base.yaml
child-bindings:
  "^cfg$":
    class: class-b
    properties:
      cfg-prop-1:
        required: true
      cfg-prop-3:
        type: int
  "^new$":
    properties:
      new-prop:
        type: int
''')
    binding = edtlib.Binding(str(binding_file), fname2path,
                             require_compatible=False)
    assert list(binding.child_bindings) == ["^cfg$", "^new$", "^other$"]
    cfg = binding.child_bindings["^cfg$"]
    assert cfg.classes == ["class-b", "class-a"]
    assert set(cfg.prop2specs) == {"cfg-prop-1", "cfg-prop-2", "cfg-prop-3"}
    assert cfg.prop2specs["cfg-prop-1"].required
    assert cfg.prop2specs["cfg-prop-1"].type == "int"
    assert set(cfg.child_bindings["^queue[0-9]$"].prop2specs) == \
        {"queue-prop-1", "queue-prop-2"}

    (tmp_path / "child.yaml").write_text('''\
properties:
  child-prop:
    type: int
''')
    fname2path["child.yaml"] = str(tmp_path / "child.yaml")
    binding_file = tmp_path / "nested-include.yaml"
    binding_file.write_text('''\
description: nested include test
child-bindings:
  "^child$":
    include: child.yaml
    properties:
      child-prop:
        required: true
''')
    binding = edtlib.Binding(str(binding_file), fname2path,
                             require_compatible=False)
    child = binding.child_bindings["^child$"]
    assert child.prop2specs["child-prop"].type == "int"
    assert child.prop2specs["child-prop"].required

    binding_file = tmp_path / "filter.yaml"
    binding_file.write_text('''\
description: filter test
include:
  - name: base.yaml
    child-bindings:
      "^cfg$":
        property-allowlist: [cfg-prop-1]
        child-bindings:
          "^queue[0-9]$":
            property-blocklist: [queue-prop-1]
''')
    binding = edtlib.Binding(str(binding_file), fname2path,
                             require_compatible=False)
    cfg = binding.child_bindings["^cfg$"]
    assert set(cfg.prop2specs) == {"cfg-prop-1"}
    assert set(cfg.child_bindings["^queue[0-9]$"].prop2specs) == \
        {"queue-prop-2"}
    assert set(binding.child_bindings["^other$"].prop2specs) == {"other-prop"}

    binding_file.write_text('''\
description: filter test
include:
  - name: base.yaml
    child-bindings:
      "^cfg$":
        bad-key: foo
''')
    with pytest.raises(edtlib.EDTError) as e:
        edtlib.Binding(str(binding_file), fname2path,
                       require_compatible=False)
    assert str(e.value) == \
        (f"'include:' of file 'base.yaml' in '{binding_file}' should not "
         "have these unexpected contents in a '^cfg$': {'bad-key': 'foo'}")

    binding_file.write_text('''\
description: filter test
include:
  - name: base.yaml
    child-bindings: [foo]
''')
    with pytest.raises(edtlib.EDTError) as e:
        edtlib.Binding(str(binding_file), fname2path,
                       require_compatible=False)
    assert str(e.value) == \
        (f"'include:' of file 'base.yaml' in '{binding_file}' should have "
         "a dictionary in 'child-bindings:', but got: ['foo']")

def test_props():
    '''Test Node.props (derived from DT and 'properties:' in the binding)'''
    with from_here():
        edt = edtlib.EDT("test.dts", ["test-bindings"])

    props_node = edt.get_node('/props')
    ctrl_1, ctrl_2 = [edt.get_node(path) for path in ['/ctrl-1', '/ctrl-2']]

    verify_props(props_node,
                 ['int', 'negative',
                  'existent-boolean', 'nonexistent-boolean',
                  'negative-array', 'array', 'uint8-array',
                  'string', 'string-array',
                  'phandle-ref', 'phandle-refs',
                  'path'],
                 ['int', 'int',
                  'boolean', 'boolean',
                  'array', 'array', 'uint8-array',
                  'string', 'string-array',
                  'phandle', 'phandles',
                  'path'],
                 [1, -1,
                  True, False,
                  [-100,-10,0,10,100], [1,2,3], b'\x124',
                  'foo', ['foo','bar','baz'],
                  ctrl_1, [ctrl_1,ctrl_2],
                  ctrl_1])

    verify_phandle_array_prop(props_node,
                              'phandle-array-foos',
                              [(ctrl_1, {'one': 1}),
                               (ctrl_2, {'one': 2, 'two': 3})])

    verify_phandle_array_prop(edt.get_node("/props-2"),
                              "phandle-array-foos",
                              [(edt.get_node('/ctrl-0-1'), {}),
                               None,
                               (edt.get_node('/ctrl-0-2'), {})])

    verify_phandle_array_prop(props_node,
                              'foo-gpios',
                              [(ctrl_1, {'gpio-one': 1})])

    verify_phandle_array_prop(props_node,
                              'bar-io-channels',
                              [(ctrl_2, {'io-channel-one': 2})])

def test_cpu_props_fallback_from_cpus_node():
    """CPU property lookup falls back to parent /cpus when missing on cpu@N."""
    with from_here():
        edt = edtlib.EDT("test.dts", ["test-bindings"])

    cpu0 = edt.get_node("/cpus/cpu@0")
    cpu1 = edt.get_node("/cpus/cpu@1")

    # Inherited from /cpus.
    assert cpu0.props["clock-frequency"].val == 1000
    # CPU-local value takes precedence.
    assert cpu1.props["clock-frequency"].val == 2000


def test_edt_cpus_list():
    """edt.cpus contains exactly the /cpus/cpu@N nodes in source order.

    Non-cpu children of /cpus (e.g. power-states) must not appear in the
    list.
    """
    with from_here():
        edt = edtlib.EDT("test.dts", ["test-bindings"])

    cpu_paths = [n.path for n in edt.cpus]
    assert cpu_paths == ["/cpus/cpu@0", "/cpus/cpu@1", "/cpus/cpu@2"]


def test_cpu_fallback_binding():
    """A /cpus/cpu@N node with no compatible receives the cpu.yaml binding.

    Verifies binding_path, property types, and property values including
    a disabled status.
    """
    with from_here():
        edt = edtlib.EDT(
            "test.dts",
            ["test-bindings", "../../../../dts/bindings"],
        )

    cpu2 = edt.get_node("/cpus/cpu@2")

    assert cpu2.binding_path is not None
    assert cpu2.binding_path.endswith("cpu.yaml")
    assert cpu2.props["device_type"].val == "cpu"
    assert cpu2.props["clock-frequency"].val == 3000
    assert cpu2.props["enable-method"].val == "spin-table"
    assert cpu2.props["status"].val == "disabled"


def test_cpu_binding_type_conflict(tmp_path):
    """A vendor CPU binding that conflicts with cpu.yaml raises EDTError (werror=True).

    The error message must name the property, the declared type, and the
    expected type from cpu.yaml.
    """
    dts = tmp_path / "conflict.dts"
    dts.write_text(textwrap.dedent("""\
        /dts-v1/;
        / {
            #address-cells = <1>;
            #size-cells = <1>;
            cpus {
                #address-cells = <1>;
                #size-cells = <0>;
                cpu@0 {
                    compatible = "test,cpu-conflict";
                    device_type = "cpu";
                    reg = <0>;
                };
            };
        };
    """))

    with from_here():
        with pytest.raises(edtlib.EDTError) as exc_info:
            edtlib.EDT(
                str(dts),
                ["test-bindings", "../../../../dts/bindings"],
                werror=True,
            )

    msg = str(exc_info.value)
    assert "clock-frequency" in msg
    assert "string" in msg
    assert "var-uint64" in msg


def test_cpu_binding_type_mismatch_warning(caplog, tmp_path):
    """A vendor CPU binding that conflicts with cpu.yaml emits a warning (werror=False).

    No EDTError must be raised; the warning message must contain the same
    information as the hard-error path.
    """
    dts = tmp_path / "conflict.dts"
    dts.write_text(textwrap.dedent("""\
        /dts-v1/;
        / {
            #address-cells = <1>;
            #size-cells = <1>;
            cpus {
                #address-cells = <1>;
                #size-cells = <0>;
                cpu@0 {
                    compatible = "test,cpu-conflict";
                    device_type = "cpu";
                    reg = <0>;
                };
            };
        };
    """))

    with caplog.at_level(WARNING):
        with from_here():
            # Must not raise even though there is a type conflict.
            edtlib.EDT(
                str(dts),
                ["test-bindings", "../../../../dts/bindings"],
                werror=False,
            )

    conflict_warnings = [
        r.message for r in caplog.records
        if "clock-frequency" in str(r.message)
    ]
    assert conflict_warnings, "expected a warning about clock-frequency type conflict"
    msg = str(conflict_warnings[0])
    assert "string" in msg
    assert "var-uint64" in msg


def test_nexus():
    '''Test <prefix>-map via gpio-map (the most common case).'''
    with from_here():
        edt = edtlib.EDT("test.dts", ["test-bindings"])

    source = edt.get_node("/gpio-map/source")
    destination = edt.get_node('/gpio-map/destination')
    verify_phandle_array_prop(source,
                              'foo-gpios',
                              [(destination, {'val': 6}),
                               (destination, {'val': 5})])

    assert source.props["foo-gpios"].val[0].basename == f"gpio"

def test_prop_defaults():
    '''Test property default values given in bindings'''
    with from_here():
        edt = edtlib.EDT("test.dts", ["test-bindings"])

    node = edt.get_node("/defaults")

    verify_props(node,
                 ['int',
                  'array', 'uint8-array',
                  'string', 'string-array',
                  'default-not-used'],
                 ['int',
                  'array', 'uint8-array',
                  'string', 'string-array',
                  'int'],
                 [123,
                  [1,2,3], b'\x89\xab\xcd',
                  'hello', ['hello','there'],
                  234])

    # Verify HexInt preservation in PropertySpec.default (raw binding values)
    # uint8-array default [0x89, 0xAB, 0xCD] should have HexInt elements
    assert all(isinstance(v, edtlib.HexInt) for v in node.props["uint8-array"].spec.default)
    # int/array defaults (decimal in binding) should NOT be HexInt
    assert not isinstance(node.props["int"].spec.default, edtlib.HexInt)
    assert not any(isinstance(v, edtlib.HexInt) for v in node.props["array"].spec.default)

def test_var_uint64_type():
    '''type: var-uint64 assembles 1-cell and 2-cell DTS values into a scalar int'''

    with from_here():
        edt = edtlib.EDT("test.dts", ["test-bindings"])

    node = edt.get_node("/var-uint64-node")

    # 1-cell value: plain 32-bit integer returned as scalar
    assert node.props["val-32"].val == 100000000
    assert node.props["val-32"].spec.type == "var-uint64"

    # 2-cell value: assembled 64-bit integer (1 << 32) | 0 = 4294967296
    assert node.props["val-64"].val == 4294967296

    # min/max constraints work on the assembled value
    assert node.props["val-with-min"].val == 200
    assert node.props["val-with-max"].val == 0xABCDEF01

    # const works
    assert node.props["val-const"].val == 999

    # default is used when property is absent from DTS
    assert node.props["val-with-default"].val == 42


def test_var_uint64_three_cell_error(tmp_path):
    '''type: var-uint64 rejects a 3-cell DTS value with a clear error'''

    dts = tmp_path / "bad.dts"
    dts.write_text("""\
/dts-v1/;
/ {
    #address-cells = <1>;
    #size-cells = <1>;
    n {
        compatible = "vnd,var-uint64-test";
        val-32 = <1 2 3>;
    };
};
""")
    with from_here():
        with pytest.raises(edtlib.EDTError) as exc_info:
            edtlib.EDT(str(dts), ["test-bindings"])
    msg = str(exc_info.value)
    assert "var-uint64" in msg
    assert "3" in msg


def test_var_uint64_min_max(tmp_path):
    '''type: var-uint64 min: constraint is enforced on the assembled value'''

    dts = tmp_path / "bad.dts"
    dts.write_text("""\
/dts-v1/;
/ {
    #address-cells = <1>;
    #size-cells = <1>;
    n {
        compatible = "vnd,var-uint64-test";
        val-with-min = <50>;
    };
};
""")
    with from_here():
        with pytest.raises(edtlib.EDTError) as exc_info:
            edtlib.EDT(str(dts), ["test-bindings"])
    assert "min" in str(exc_info.value).lower()


def test_var_uint64_binding_errs(tmp_path):
    '''Binding validator: min:/max: accepted on var-uint64; min-len: rejected'''

    def check_binding_err(yaml_content, expected_err):
        binding_file = tmp_path / "bad-var-uint64.yaml"
        binding_file.write_text(yaml_content)
        with pytest.raises(edtlib.EDTError) as e:
            edtlib.Binding(str(binding_file), {})
        assert str(e.value) == expected_err

    path = str(tmp_path / "bad-var-uint64.yaml")

    # min-len: on var-uint64 must be rejected
    check_binding_err(
        """\
description: test
compatible: "bad"
properties:
  foo:
    type: var-uint64
    min-len: 1
""",
        f"'min-len:'/'max-len:' in '{path}' for 'foo' "
        f"requires an array type, but has type 'var-uint64'")


def test_prop_enums():
    '''test properties with enum: in the binding'''

    with from_here():
        edt = edtlib.EDT("test.dts", ["test-bindings"])
    props = edt.get_node('/enums').props
    int_enum = props['int-enum']
    string_enum = props['string-enum']
    tokenizable_enum = props['tokenizable-enum']
    tokenizable_lower_enum = props['tokenizable-lower-enum']
    array_enum = props['array-enum']
    string_array_enum = props['string-array-enum']
    no_enum = props['no-enum']

    assert int_enum.val == 1
    assert int_enum.enum_indices[0] == 0
    assert not int_enum.spec.enum_tokenizable
    assert not int_enum.spec.enum_upper_tokenizable

    assert string_enum.val == 'foo_bar'
    assert string_enum.enum_indices[0] == 1
    assert not string_enum.spec.enum_tokenizable
    assert not string_enum.spec.enum_upper_tokenizable

    assert tokenizable_enum.val == '123 is ok'
    assert tokenizable_enum.val_as_tokens[0] == '123_is_ok'
    assert tokenizable_enum.enum_indices[0] == 2
    assert tokenizable_enum.spec.enum_tokenizable
    assert tokenizable_enum.spec.enum_upper_tokenizable

    assert tokenizable_lower_enum.val == 'bar'
    assert tokenizable_lower_enum.val_as_tokens[0] == 'bar'
    assert tokenizable_lower_enum.enum_indices[0] == 0
    assert tokenizable_lower_enum.spec.enum_tokenizable
    assert not tokenizable_lower_enum.spec.enum_upper_tokenizable

    assert array_enum.val == [0, 40, 40, 10]
    assert array_enum.enum_indices == [0, 4, 4, 1]
    assert not array_enum.spec.enum_tokenizable
    assert not array_enum.spec.enum_upper_tokenizable

    assert string_array_enum.val == ["foo", "bar"]
    assert string_array_enum.val_as_tokens == ["foo", "bar"]
    assert string_array_enum.enum_indices == [1, 0]
    assert string_array_enum.spec.enum_tokenizable
    assert string_array_enum.spec.enum_upper_tokenizable

    assert no_enum.enum_indices is None
    assert not no_enum.spec.enum_tokenizable
    assert not no_enum.spec.enum_upper_tokenizable

def test_prop_ranges():
    '''test properties with min:/max: in the binding'''

    with from_here():
        edt = edtlib.EDT("test.dts", ["test-bindings"])
    props = edt.get_node('/ranges-node').props

    int_with_min = props['int-with-min']
    int_with_max = props['int-with-max']
    int_with_range = props['int-with-range']
    array_with_range = props['array-with-range']
    no_range = props['no-range']
    int_with_negative_range = props['int-with-negative-range']
    array_with_signed_range = props['array-with-signed-range']

    assert int_with_min.val == 10
    assert int_with_max.val == 50
    assert int_with_range.val == 42
    assert array_with_range.val == [0, 25, 50]
    assert int_with_negative_range.val == -42
    assert array_with_signed_range.val == [-50, 0, 50]

    assert int_with_min.spec.min == 5
    assert int_with_min.spec.max is None

    assert int_with_max.spec.min is None
    assert int_with_max.spec.max == 100

    assert int_with_range.spec.min == 0
    assert int_with_range.spec.max == 100

    assert array_with_range.spec.min == 0
    assert array_with_range.spec.max == 50

    assert no_range.spec.min is None
    assert no_range.spec.max is None

    assert int_with_negative_range.spec.min == -100
    assert int_with_negative_range.spec.max == -10

    assert array_with_signed_range.spec.min == -50
    assert array_with_signed_range.spec.max == 50

def test_prop_range_len():
    '''test properties with min-len:/max-len: in the binding'''

    with from_here():
        edt = edtlib.EDT("test.dts", ["test-bindings"])
    props = edt.get_node('/range-len-node').props

    array_with_min_len = props['array-with-min-len']
    array_with_max_len = props['array-with-max-len']
    array_with_range_len = props['array-with-range-len']
    string_array_with_range_len = props['string-array-with-range-len']
    uint8_array_with_range_len = props['uint8-array-with-range-len']

    assert array_with_min_len.val == [1, 2]
    assert array_with_max_len.val == [1, 2, 3]
    assert array_with_range_len.val == [1, 2, 3]
    assert string_array_with_range_len.val == ["foo", "bar"]
    assert uint8_array_with_range_len.val == b"\x01\x02\x03"

    assert array_with_min_len.spec.min_len == 2
    assert array_with_min_len.spec.max_len is None

    assert array_with_max_len.spec.min_len is None
    assert array_with_max_len.spec.max_len == 4

    assert array_with_range_len.spec.min_len == 2
    assert array_with_range_len.spec.max_len == 4

    assert string_array_with_range_len.spec.min_len == 1
    assert string_array_with_range_len.spec.max_len == 3

    assert uint8_array_with_range_len.spec.min_len == 2
    assert uint8_array_with_range_len.spec.max_len == 4

def test_prop_range_errs(tmp_path):
    '''Test errors when property values violate min:/max: constraints'''

    dts_file = tmp_path / "test_range_err.dts"

    def write_and_check(dts_content, expected_err):
        with open(dts_file, "w", encoding="utf-8") as f:
            f.write(dts_content)
            f.flush()
        with pytest.raises(edtlib.EDTError) as e:
            with from_here():
                edtlib.EDT(str(dts_file), ["test-bindings"])
        assert str(e.value) == expected_err

    binding_path = hpath("test-bindings/min-max.yaml")

    # Value below min
    write_and_check(
        """\
/dts-v1/;
/ { ranges-node { compatible = "min-max"; int-with-min = <3>; }; };
""",
        f"value of property 'int-with-min' on /ranges-node in "
        f"{str(dts_file)} (3) is less than the "
        f"'min' value in {binding_path} (5)")

    # Value above max
    write_and_check(
        """\
/dts-v1/;
/ { ranges-node { compatible = "min-max"; int-with-max = <200>; }; };
""",
        f"value of property 'int-with-max' on /ranges-node in "
        f"{str(dts_file)} (200) is greater than the "
        f"'max' value in {binding_path} (100)")

    # Array element above max
    write_and_check(
        """\
/dts-v1/;
/ { ranges-node { compatible = "min-max"; array-with-range = <0 25 51>; }; };
""",
        f"value of property 'array-with-range' on /ranges-node in "
        f"{str(dts_file)} (51) is greater than the "
        f"'max' value in {binding_path} (50)")

    # Negative value below negative min
    write_and_check(
        """\
/dts-v1/;
/ { ranges-node { compatible = "min-max"; int-with-negative-range = <(-101)>; }; };
""",
        f"value of property 'int-with-negative-range' on /ranges-node in "
        f"{str(dts_file)} (-101) is less than the "
        f"'min' value in {binding_path} (-100)")

    # Negative value above negative max (i.e. less negative than allowed)
    write_and_check(
        """\
/dts-v1/;
/ { ranges-node { compatible = "min-max"; int-with-negative-range = <(-1)>; }; };
""",
        f"value of property 'int-with-negative-range' on /ranges-node in "
        f"{str(dts_file)} (-1) is greater than the "
        f"'max' value in {binding_path} (-10)")

    # Array element below negative min
    write_and_check(
        """\
/dts-v1/;
/ { ranges-node { compatible = "min-max"; array-with-signed-range = <(-51) 0 50>; }; };
""",
        f"value of property 'array-with-signed-range' on /ranges-node in "
        f"{str(dts_file)} (-51) is less than the "
        f"'min' value in {binding_path} (-50)")

def test_prop_range_len_errs(tmp_path):
    '''Test errors when property values violate min-len:/max-len: constraints'''

    dts_file = tmp_path / "test_range_len_err.dts"

    def write_and_check(dts_content, expected_err):
        with open(dts_file, "w", encoding="utf-8") as f:
            f.write(dts_content)
            f.flush()
        with pytest.raises(edtlib.EDTError) as e:
            with from_here():
                edtlib.EDT(str(dts_file), ["test-bindings"])
        assert str(e.value) == expected_err

    binding_path = hpath("test-bindings/min-max-len.yaml")

    # Array length below min-len
    write_and_check(
        """\
/dts-v1/;
/ { range-len-node { compatible = "min-max-len"; array-with-min-len = <1>; }; };
""",
        f"value of property 'array-with-min-len' on /range-len-node in "
        f"{str(dts_file)} has length 1, which is less than the "
        f"'min-len' value in {binding_path} (2)")

    # Array length above max-len
    write_and_check(
        """\
/dts-v1/;
/ { range-len-node { compatible = "min-max-len"; array-with-max-len = <1 2 3 4 5>; }; };
""",
        f"value of property 'array-with-max-len' on /range-len-node in "
        f"{str(dts_file)} has length 5, which is greater than the "
        f"'max-len' value in {binding_path} (4)")

    # String array length above max-len
    write_and_check(
        """\
/dts-v1/;
/ { range-len-node { compatible = "min-max-len"; string-array-with-range-len = "a", "b", "c", "d"; }; };
""",
        f"value of property 'string-array-with-range-len' on /range-len-node in "
        f"{str(dts_file)} has length 4, which is greater than the "
        f"'max-len' value in {binding_path} (3)")

    # Uint8-array length below min-len
    write_and_check(
        """\
/dts-v1/;
/ { range-len-node { compatible = "min-max-len"; uint8-array-with-range-len = [01]; }; };
""",
        f"value of property 'uint8-array-with-range-len' on /range-len-node in "
        f"{str(dts_file)} has length 1, which is less than the "
        f"'min-len' value in {binding_path} (2)")

def test_target_compatibles(tmp_path):
    '''Test target-compatibles validation for phandle and phandles.'''

    binding_file = tmp_path / "target-compat.yaml"
    with open(binding_file, "w", encoding="utf-8") as f:
        f.write(
            """\
description: target compatible test
compatible: "target-user"

properties:
  single:
    type: phandle
    target-compatibles:
      - "target-ok"

  multiple:
    type: phandles
    target-compatibles:
      - "target-ok"
""")

    def edt_from_dts(dts_content, fname):
        dts_file = tmp_path / fname
        with open(dts_file, "w", encoding="utf-8") as f:
            f.write(dts_content)
        return edtlib.EDT(str(dts_file), [str(tmp_path)])

    edt = edt_from_dts(
        """\
/dts-v1/;

/ {
    target_ok: target-ok {
        compatible = "target-ok";
    };

    user {
        compatible = "target-user";
        single = <&target_ok>;
        multiple = <&target_ok &target_ok>;
    };
};
""",
        "target-compat-ok.dts")

    user = edt.get_node("/user")
    assert user.props["single"].val.path == "/target-ok"
    assert [node.path for node in user.props["multiple"].val] == ["/target-ok", "/target-ok"]

    with pytest.raises(edtlib.EDTError) as e:
        edt_from_dts(
            """\
/dts-v1/;

/ {
    target_bad: target-bad {
        compatible = "target-bad";
    };

    user {
        compatible = "target-user";
        single = <&target_bad>;
    };
};
""",
            "target-compat-bad.dts")

    dts_bad = tmp_path / "target-compat-bad.dts"
    assert str(e.value) == (
        f"property 'single' on /user in {str(dts_bad)} points to /target-bad, "
        "but this node has compatibles ['target-bad']; expected one of ['target-ok'] "
        f"from 'target-compatibles' in {str(binding_file)}")


def test_target_on_bus(tmp_path):
    '''Test target-on-bus validation, paired with target-compatibles.'''

    bindings = {
        "i2c.yaml": """\
description: i2c bus
compatible: "vnd,i2c"
bus: i2c
""",
        "spi.yaml": """\
description: spi bus
compatible: "vnd,spi"
bus: spi
""",
        "sensor.yaml": """\
description: sensor
compatible: "target-sensor"
""",
        "user.yaml": """\
description: user
compatible: "target-user"
properties:
  sensor:
    type: phandle
    target-on-bus: i2c
""",
    }
    for fname, contents in bindings.items():
        with open(tmp_path / fname, "w", encoding="utf-8") as f:
            f.write(contents)

    def edt_from_dts(dts_content, fname):
        dts_file = tmp_path / fname
        with open(dts_file, "w", encoding="utf-8") as f:
            f.write(dts_content)
        return edtlib.EDT(str(dts_file), [str(tmp_path)])

    edt = edt_from_dts(
        """\
/dts-v1/;

/ {
    i2c {
        compatible = "vnd,i2c";
        #address-cells = <1>;
        #size-cells = <0>;

        sensor: sensor@0 {
            compatible = "target-sensor";
            reg = <0>;
        };
    };

    user {
        compatible = "target-user";
        sensor = <&sensor>;
    };
};
""",
        "target-on-bus-ok.dts")
    assert edt.get_node("/user").props["sensor"].val.path == "/i2c/sensor@0"

    with pytest.raises(edtlib.EDTError) as e:
        edt_from_dts(
            """\
/dts-v1/;

/ {
    spi {
        compatible = "vnd,spi";
        #address-cells = <1>;
        #size-cells = <0>;

        sensor: sensor@0 {
            compatible = "target-sensor";
            reg = <0>;
        };
    };

    user {
        compatible = "target-user";
        sensor = <&sensor>;
    };
};
""",
            "target-on-bus-bad.dts")

    binding_file = tmp_path / "user.yaml"
    dts_bad = tmp_path / "target-on-bus-bad.dts"
    assert str(e.value) == (
        f"property 'sensor' on /user in {str(dts_bad)} points to /spi/sensor@0, "
        "which is on bus(es) ['spi']; expected bus 'i2c' "
        f"from 'target-on-bus' in {str(binding_file)}")


def test_target_compatibles_binding_errs(tmp_path):
    '''Test target-compatibles binding schema errors.'''

    def check_binding_err(yaml_content, expected_err):
        binding_file = tmp_path / "target-compat.yaml"
        with open(binding_file, "w", encoding="utf-8") as f:
            f.write(yaml_content)
        with pytest.raises(edtlib.EDTError) as e:
            edtlib.Binding(str(binding_file), {})
        assert str(e.value) == expected_err

    path = str(tmp_path / "target-compat.yaml")

    # target-compatibles on unsupported type
    check_binding_err(
        """\
description: test
compatible: "bad"
properties:
  foo:
    type: int
    target-compatibles:
      - "target-ok"
""",
        "'target-compatibles' in 'properties: foo' has type 'int', "
        "expected 'phandle' or 'phandles'")

    # target-compatibles not a list
    check_binding_err(
        """\
description: test
compatible: "bad"
properties:
  foo:
    type: phandle
    target-compatibles: "target-ok"
""",
        f"'target-compatibles' for 'foo' in '{path}' is not a list")

    # empty target-compatibles
    check_binding_err(
        """\
description: test
compatible: "bad"
properties:
  foo:
    type: phandle
    target-compatibles: []
""",
        f"'target-compatibles' for 'foo' in '{path}' must not be empty")

    # target-compatibles not a list of strings
    check_binding_err(
        """\
description: test
compatible: "bad"
properties:
  foo:
    type: phandle
    target-compatibles:
      - "target-ok"
      - 123
""",
        f"'target-compatibles' for 'foo' in '{path}' must be a list of strings")


def test_target_on_bus_binding_errs(tmp_path):
    '''Test target-on-bus binding schema errors.'''

    def check_binding_err(yaml_content, expected_err):
        binding_file = tmp_path / "target-on-bus.yaml"
        with open(binding_file, "w", encoding="utf-8") as f:
            f.write(yaml_content)
        with pytest.raises(edtlib.EDTError) as e:
            edtlib.Binding(str(binding_file), {})
        assert str(e.value) == expected_err

    path = str(tmp_path / "target-on-bus.yaml")

    # target-on-bus on unsupported type
    check_binding_err(
        """\
description: test
compatible: "bad"
properties:
  foo:
    type: int
    target-on-bus: i2c
""",
        "'target-on-bus' in 'properties: foo' has type 'int', "
        "expected 'phandle' or 'phandles'")

    # target-on-bus not a string
    check_binding_err(
        """\
description: test
compatible: "bad"
properties:
  foo:
    type: phandle
    target-on-bus:
      - i2c
""",
        f"'target-on-bus' for 'foo' in '{path}' is not a string")

def test_prop_range_binding_errs(tmp_path):
    '''Test errors in binding definitions with invalid min:/max:'''

    def check_binding_err(yaml_content, expected_err):
        binding_file = tmp_path / "bad-ranges.yaml"
        with open(binding_file, "w", encoding="utf-8") as f:
            f.write(yaml_content)
        with pytest.raises(edtlib.EDTError) as e:
            edtlib.Binding(str(binding_file), {})
        assert str(e.value) == expected_err

    path = str(tmp_path / "bad-ranges.yaml")

    # min/max on unsupported type
    check_binding_err(
        """\
description: test
compatible: "bad"
properties:
  foo:
    type: string
    min: 0
""",
        f"'min:'/'max:' in '{path}' for 'foo' requires "
        f"'type: int', 'type: var-uint64', or 'type: array', but has type 'string'")

    # min/max combined with enum
    check_binding_err(
        """\
description: test
compatible: "bad"
properties:
  foo:
    type: int
    min: 0
    enum:
      - 1
      - 2
""",
        f"'min:'/'max:' cannot be combined with 'enum:' "
        f"for 'foo' in '{path}'")

    # min > max
    check_binding_err(
        """\
description: test
compatible: "bad"
properties:
  foo:
    type: int
    min: 10
    max: 5
""",
        f"'min:' (10) > 'max:' (5) for 'foo' in '{path}'")

    # min > max (both negative)
    check_binding_err(
        """\
description: test
compatible: "bad"
properties:
  foo:
    type: int
    min: -5
    max: -10
""",
        f"'min:' (-5) > 'max:' (-10) for 'foo' in '{path}'")

    # non-integer min
    check_binding_err(
        """\
description: test
compatible: "bad"
properties:
  foo:
    type: int
    min: "bad"
""",
        f"'min:' for 'foo' in '{path}' is not an integer")

    # non-integer max
    check_binding_err(
        """\
description: test
compatible: "bad"
properties:
  foo:
    type: int
    max: "bad"
""",
        f"'max:' for 'foo' in '{path}' is not an integer")

    # default below min
    check_binding_err(
        """\
description: test
compatible: "bad"
properties:
  foo:
    type: int
    min: 10
    default: 5
""",
        f"'default: 5' for 'foo' in '{path}' is less than 'min: 10'")

    # default above max
    check_binding_err(
        """\
description: test
compatible: "bad"
properties:
  foo:
    type: int
    max: 10
    default: 20
""",
        f"'default: 20' for 'foo' in '{path}' is greater than 'max: 10'")

    # boolean min (bool is a subclass of int in Python, must be rejected)
    check_binding_err(
        """\
description: test
compatible: "bad"
properties:
  foo:
    type: int
    min: true
""",
        f"'min:' for 'foo' in '{path}' is not an integer")

    # boolean max
    check_binding_err(
        """\
description: test
compatible: "bad"
properties:
  foo:
    type: int
    max: false
""",
        f"'max:' for 'foo' in '{path}' is not an integer")

    # const below min
    check_binding_err(
        """\
description: test
compatible: "bad"
properties:
  foo:
    type: int
    min: 10
    const: 5
""",
        f"'const: 5' for 'foo' in '{path}' is less than 'min: 10'")

    # const above max
    check_binding_err(
        """\
description: test
compatible: "bad"
properties:
  foo:
    type: int
    max: 10
    const: 20
""",
        f"'const: 20' for 'foo' in '{path}' is greater than 'max: 10'")

    # const array element below min
    check_binding_err(
        """\
description: test
compatible: "bad"
properties:
  foo:
    type: array
    min: 5
    const:
      - 10
      - 3
""",
        f"'const: [10, 3]' for 'foo' in '{path}' is less than 'min: 5'")

    # const array element above max
    check_binding_err(
        """\
description: test
compatible: "bad"
properties:
  foo:
    type: array
    max: 10
    const:
      - 5
      - 15
""",
        f"'const: [5, 15]' for 'foo' in '{path}' is greater than 'max: 10'")

def test_prop_range_len_binding_errs(tmp_path):
    '''Test errors in binding definitions with invalid min-len:/max-len:'''

    def check_binding_err(yaml_content, expected_err):
        binding_file = tmp_path / "bad-range-len.yaml"
        with open(binding_file, "w", encoding="utf-8") as f:
            f.write(yaml_content)
        with pytest.raises(edtlib.EDTError) as e:
            edtlib.Binding(str(binding_file), {})
        assert str(e.value) == expected_err

    path = str(tmp_path / "bad-range-len.yaml")

    # min-len on unsupported type (int)
    check_binding_err(
        """\
description: test
compatible: "bad"
properties:
  foo:
    type: int
    min-len: 2
""",
        f"'min-len:'/'max-len:' in '{path}' for 'foo' "
        f"requires an array type, but has type 'int'")

    # min-len > max-len
    check_binding_err(
        """\
description: test
compatible: "bad"
properties:
  foo:
    type: array
    min-len: 5
    max-len: 2
""",
        f"'min-len:' (5) > 'max-len:' (2) for 'foo' in '{path}'")

    # non-integer min-len
    check_binding_err(
        """\
description: test
compatible: "bad"
properties:
  foo:
    type: array
    min-len: "bad"
""",
        f"'min-len:' for 'foo' in '{path}' is not a non-negative integer")

    # negative min-len
    check_binding_err(
        """\
description: test
compatible: "bad"
properties:
  foo:
    type: array
    min-len: -1
""",
        f"'min-len:' for 'foo' in '{path}' is not a non-negative integer")

    # boolean min-len
    check_binding_err(
        """\
description: test
compatible: "bad"
properties:
  foo:
    type: array
    min-len: true
""",
        f"'min-len:' for 'foo' in '{path}' is not a non-negative integer")

    # default length below min-len
    check_binding_err(
        """\
description: test
compatible: "bad"
properties:
  foo:
    type: array
    min-len: 3
    default: [1, 2]
""",
        f"'default: [1, 2]' for 'foo' in '{path}' has length 2, which is less than 'min-len: 3'")

    # default length above max-len
    check_binding_err(
        """\
description: test
compatible: "bad"
properties:
  foo:
    type: array
    max-len: 2
    default: [1, 2, 3]
""",
        f"'default: [1, 2, 3]' for 'foo' in '{path}' has length 3, which is greater than 'max-len: 2'")

    # const length below min-len
    check_binding_err(
        """\
description: test
compatible: "bad"
properties:
  foo:
    type: array
    min-len: 3
    const: [1, 2]
""",
        f"'const: [1, 2]' for 'foo' in '{path}' has length 2, which is less than 'min-len: 3'")

def test_binding_inference():
    '''Test inferred bindings for special zephyr-specific nodes.'''
    warnings = io.StringIO()
    with from_here():
        edt = edtlib.EDT("test.dts", ["test-bindings"], warnings)

    assert str(edt.get_node("/zephyr,user").props) == '{}'

    with from_here():
        edt = edtlib.EDT("test.dts", ["test-bindings"], warnings,
                         infer_binding_for_paths=["/zephyr,user"])
    ctrl_1 = edt.get_node('/ctrl-1')
    ctrl_2 = edt.get_node('/ctrl-2')
    zephyr_user = edt.get_node("/zephyr,user")

    verify_props(zephyr_user,
                 ['boolean', 'bytes', 'number',
                  'numbers', 'string', 'strings'],
                 ['boolean', 'uint8-array', 'int',
                  'array', 'string', 'string-array'],
                 [True, b'\x81\x82\x83', 23,
                  [1,2,3], 'text', ['a','b','c']])

    assert zephyr_user.props['handle'].val is ctrl_1

    phandles = zephyr_user.props['phandles']
    val = phandles.val
    assert len(val) == 2
    assert val[0] is ctrl_1
    assert val[1] is ctrl_2

    verify_phandle_array_prop(zephyr_user,
                              'phandle-array-foos',
                              [(edt.get_node('/ctrl-2'), {'one': 1, 'two': 2})])

    verify_phandle_array_prop(zephyr_user,
                              'foo-gpios',
                              [(ctrl_1, {'gpio-one': 1})])

    verify_phandle_array_prop(zephyr_user,
                              'bar-io-channels',
                              [(ctrl_2, {'io-channel-one': 2})])

def test_multi_bindings():
    '''Test having multiple directories with bindings'''
    with from_here():
        edt = edtlib.EDT("test-multidir.dts", ["test-bindings", "test-bindings-2"])

    assert str(edt.get_node("/in-dir-1").binding_path) == \
        hpath("test-bindings/multidir.yaml")

    assert str(edt.get_node("/in-dir-2").binding_path) == \
        hpath("test-bindings-2/multidir.yaml")

def test_dependencies():
    ''''Test dependency relations'''
    with from_here():
        edt = edtlib.EDT("test-multidir.dts", ["test-bindings", "test-bindings-2"])

    assert edt.get_node("/").dep_ordinal == 0
    assert edt.get_node("/in-dir-1").dep_ordinal == 1
    assert edt.get_node("/") in edt.get_node("/in-dir-1").depends_on
    assert edt.get_node("/in-dir-1") in edt.get_node("/").required_by

def test_child_dependencies():
    '''Test dependencies relationship with child nodes propagated to parent'''
    with from_here():
        edt = edtlib.EDT("test.dts", ["test-bindings"])

    dep_node = edt.get_node("/child-binding-dep")

    assert dep_node in edt.get_node("/child-binding").depends_on
    assert dep_node in edt.get_node("/child-binding/child-1/grandchild").depends_on
    assert dep_node in edt.get_node("/child-binding/child-2").depends_on
    assert edt.get_node("/child-binding") in dep_node.required_by
    assert edt.get_node("/child-binding/child-1/grandchild") in dep_node.required_by
    assert edt.get_node("/child-binding/child-2") in dep_node.required_by

def test_dependency_mode():
    '''Test dependency relations affected by dependency-mode in bindings.'''
    with from_here():
        edt = edtlib.EDT("test.dts", ["test-bindings"])

    target = edt.get_node("/dependency-mode-target")
    normal = edt.get_node("/dependency-mode-normal")
    reverse = edt.get_node("/dependency-mode-reverse")
    ignore = edt.get_node("/dependency-mode-ignore")
    child_ignore = edt.get_node("/dependency-mode-child-ignore")
    local_child = edt.get_node("/dependency-mode-child-ignore/local-child")

    assert target in normal.depends_on
    assert normal in target.required_by

    assert reverse in target.depends_on
    assert target in reverse.required_by

    assert target not in ignore.depends_on
    assert ignore not in target.required_by

    assert local_child not in child_ignore.depends_on
    assert child_ignore not in local_child.required_by
    assert target in child_ignore.depends_on
    assert child_ignore in target.required_by

def test_slice_errs(tmp_path):
    '''Test error messages from the internal _slice() helper'''

    dts_file = tmp_path / "error.dts"

    verify_error("""
/dts-v1/;

/ {
	#address-cells = <1>;
	#size-cells = <2>;

	sub {
		reg = <3>;
	};
};
""",
                 dts_file,
                 f"'reg' property in <Node /sub in {dts_file}:8> has length 4, which is not evenly divisible by 12 (= 4*(<#address-cells> (= 1) + <#size-cells> (= 2))). Note that #*-cells properties come either from the parent node or from the controller (in the case of 'interrupts').")

    verify_error("""
/dts-v1/;

/ {
	sub {
		interrupts = <1>;
		interrupt-parent = <&{/controller}>;
	};
	controller {
		interrupt-controller;
		#interrupt-cells = <2>;
	};
};
""",
                 dts_file,
                 f"'interrupts' property in <Node /sub in {dts_file}:5> has length 4, which is not evenly divisible by 8 (= 4*<#interrupt-cells>). Note that #*-cells properties come either from the parent node or from the controller (in the case of 'interrupts').")

    verify_error("""
/dts-v1/;

/ {
	#address-cells = <1>;

	sub-1 {
		#address-cells = <2>;
		#size-cells = <3>;
		ranges = <4 5>;

		sub-2 {
			reg = <1 2 3 4 5>;
		};
	};
};
""",
                 dts_file,
                 f"'ranges' property in <Node /sub-1 in {dts_file}:7> has length 8, which is not evenly divisible by 24 (= 4*(<#address-cells> (= 2) + <#address-cells for parent> (= 1) + <#size-cells> (= 3))). Note that #*-cells properties come either from the parent node or from the controller (in the case of 'interrupts').")

def test_bad_compatible(tmp_path):
    # An invalid compatible should cause an error, even on a node with
    # no binding.

    dts_file = tmp_path / "error.dts"

    verify_error("""
/dts-v1/;

/ {
	foo {
		compatible = "no, whitespace";
	};
};
""",
                 dts_file,
                 r"node '/foo' compatible 'no, whitespace' must match this regular expression: '^[a-zA-Z][a-zA-Z0-9,+\-._]+$'")

def test_wrong_props():
    '''Test Node.wrong_props (derived from DT and 'properties:' in the binding)'''

    with from_here():
        with pytest.raises(edtlib.EDTError) as e:
            edtlib.Binding("test-wrong-bindings/wrong-specifier-space-type.yaml", None)
        assert ("'specifier-space' in 'properties: wrong-type-for-specifier-space' has type 'phandle', expected 'phandle-array'"
            in str(e.value))

        with pytest.raises(edtlib.EDTError) as e:
            edtlib.Binding("test-wrong-bindings/wrong-phandle-array-name.yaml", None)
        value_str = str(e.value)
        assert value_str.startswith("'wrong-phandle-array-name' in 'properties:'")
        assert value_str.endswith("but no 'specifier-space' was provided.")

        with pytest.raises(edtlib.EDTError) as e:
            edtlib.Binding("test-wrong-bindings/wrong-status-default.yaml", None)
        value_str = str(e.value)
        assert value_str.startswith("invalid default value 'okay' specified for property "
                                    "'status' in binding ")
        assert "test-wrong-bindings/wrong-status-default.yaml" in value_str
        assert value_str.endswith("; this property's default behavior is "
                                  "defined in DT Specification §2.3.4 and a default in a binding is invalid")

        with pytest.raises(edtlib.EDTError) as e:
            edtlib.Binding("test-wrong-bindings/wrong-address-cells-default.yaml", None)
        value_str = str(e.value)
        assert value_str.startswith("invalid default value '2' specified for property "
                                    "'#address-cells' in binding ")
        assert "test-wrong-bindings/wrong-address-cells-default.yaml" in value_str
        assert value_str.endswith("; this property's default behavior is "
                                  "defined in DT Specification §2.3.5 and a default in a binding is invalid")

        with pytest.raises(edtlib.EDTError) as e:
            edtlib.Binding("test-wrong-bindings/wrong-size-cells-default.yaml", None)
        value_str = str(e.value)
        assert value_str.startswith("invalid default value '1' specified for property "
                                    "'#size-cells' in binding ")
        assert "test-wrong-bindings/wrong-size-cells-default.yaml" in value_str
        assert value_str.endswith("; this property's default behavior is "
                                  "defined in DT Specification §2.3.5 and a default in a binding is invalid")


def test_deepcopy():
    with from_here():
        # We intentionally use different kwarg values than the
        # defaults to make sure they're getting copied. This implies
        # we have to set werror=True, so we can't use test.dts, since
        # that generates warnings on purpose.
        edt = edtlib.EDT("test-multidir.dts",
                         ["test-bindings", "test-bindings-2"],
                         warn_reg_unit_address_mismatch=False,
                         default_prop_types=False,
                         support_fixed_partitions_on_any_bus=False,
                         infer_binding_for_paths=['/test-node'],
                         vendor_prefixes={'test-vnd': 'A test vendor'},
                         werror=True)
        edt_copy = deepcopy(edt)

    def equal_paths(list1, list2):
        assert len(list1) == len(list2)
        return all(elt1.path == elt2.path for elt1, elt2 in zip(list1, list2))

    def equal_key2path(key2node1, key2node2):
        assert len(key2node1) == len(key2node2)
        return (all(key1 == key2 for (key1, key2) in
                    zip(key2node1, key2node2)) and
                all(node1.path == node2.path for (node1, node2) in
                    zip(key2node1.values(), key2node2.values())))

    def equal_key2paths(key2nodes1, key2nodes2):
        assert len(key2nodes1) == len(key2nodes2)
        return (all(key1 == key2 for (key1, key2) in
                    zip(key2nodes1, key2nodes2)) and
                all(equal_paths(nodes1, nodes2) for (nodes1, nodes2) in
                    zip(key2nodes1.values(), key2nodes2.values())))

    def test_equal_but_not_same(attribute, equal=None):
        if equal is None:
            equal = lambda a, b: a == b
        copy = getattr(edt_copy, attribute)
        original = getattr(edt, attribute)
        assert equal(copy, original)
        assert copy is not original

    test_equal_but_not_same("nodes", equal_paths)
    test_equal_but_not_same("compat2nodes", equal_key2paths)
    test_equal_but_not_same("compat2okay", equal_key2paths)
    test_equal_but_not_same("compat2vendor")
    test_equal_but_not_same("compat2model")
    test_equal_but_not_same("label2node", equal_key2path)
    test_equal_but_not_same("dep_ord2node", equal_key2path)
    assert edt_copy.dts_path == "test-multidir.dts"
    assert edt_copy.bindings_dirs == ["test-bindings", "test-bindings-2"]
    assert edt_copy.bindings_dirs is not edt.bindings_dirs
    test_equal_but_not_same("declared_classes")
    assert not edt_copy._warn_reg_unit_address_mismatch
    assert not edt_copy._default_prop_types
    assert not edt_copy._fixed_partitions_no_bus
    assert edt_copy._infer_binding_for_paths == set(["/test-node"])
    assert edt_copy._infer_binding_for_paths is not edt._infer_binding_for_paths
    assert edt_copy._vendor_prefixes == {"test-vnd": "A test vendor"}
    assert edt_copy._vendor_prefixes is not edt._vendor_prefixes
    assert edt_copy._werror
    test_equal_but_not_same("_compat2binding", equal_key2path)
    test_equal_but_not_same("_binding_paths")
    test_equal_but_not_same("_binding_fname2path")
    assert len(edt_copy._node2enode) == len(edt._node2enode)
    for node1, node2 in zip(edt_copy._node2enode, edt._node2enode):
        enode1 = edt_copy._node2enode[node1]
        enode2 = edt._node2enode[node2]
        assert node1.path == node2.path
        assert enode1.path == enode2.path
        assert node1 is not node2
        assert enode1 is not enode2
    assert edt_copy._dt is not edt._dt


def verify_error(dts, dts_file, expected_err):
    # Verifies that parsing a file 'dts_file' with the contents 'dts'
    # (a string) raises an EDTError with the message 'expected_err'.
    #
    # The path 'dts_file' is written with the string 'dts' before the
    # test is run.

    with open(dts_file, "w", encoding="utf-8") as f:
        f.write(dts)
        f.flush()  # Can't have unbuffered text IO, so flush() instead

    with pytest.raises(edtlib.EDTError) as e:
        edtlib.EDT(dts_file, [])

    assert str(e.value) == expected_err


def verify_props(node, names, types, values):
    # Verifies that each property in 'names' has the expected
    # value in 'values'. Property lookup is done in Node 'node'.

    for name, type, value in zip(names, types, values):
        prop = node.props[name]
        assert prop.name == name
        assert prop.type == type
        assert prop.val == value
        assert prop.node is node

def verify_phandle_array_prop(node, name, values):
    # Verifies 'node.props[name]' is a phandle-array, and has the
    # expected controller/data values in 'values'. Elements
    # of 'values' may be None.

    prop = node.props[name]
    assert prop.type == 'phandle-array'
    assert prop.name == name
    val = prop.val
    assert isinstance(val, list)
    assert len(val) == len(values)
    for actual, expected in zip(val, values):
        if expected is not None:
            controller, data = expected
            assert isinstance(actual, edtlib.ControllerAndData)
            assert actual.controller is controller
            assert actual.data == data
        else:
            assert actual is None
