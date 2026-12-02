#!/usr/bin/env python3
#
# Copyright (c) 2017 Intel Corporation
#
# SPDX-License-Identifier: Apache-2.0
"""
Script to generate gperf tables of kernel object metadata

User mode threads making system calls reference kernel objects by memory
address, as the kernel/driver APIs in Zephyr are the same for both user
and supervisor contexts. It is necessary for the kernel to be able to
validate accesses to kernel objects to make the following assertions:

    - That the memory address points to a kernel object

    - The kernel object is of the expected type for the API being invoked

    - The kernel object is of the expected initialization state

    - The calling thread has sufficient permissions on the object

For more details see the :ref:`kernelobjects` section in the documentation.

The zephyr build generates an intermediate ELF binary, zephyr_prebuilt.elf,
which this script scans looking for kernel objects by examining the DWARF
debug information to look for instances of data structures that are considered
kernel objects. For device drivers, the API struct pointer populated at build
time is also examined to disambiguate between various device driver instances
since they are all 'struct device'.

This script can generate five different output files:

    - A gperf script to generate the hash table mapping kernel object memory
      addresses to kernel object metadata, used to track permissions,
      object type, initialization state, and any object-specific data.

    - A header file containing generated macros for validating driver instances
      inside the system call handlers for the driver subsystem APIs.

    - A code fragment included by kernel.h with one enum constant for
      each kernel object type and each driver instance.

    - The inner cases of a switch/case C statement, included by
      kernel/userspace.c, mapping the kernel object types and driver
      instances to their human-readable representation in the
      otype_to_str() function.

    - The inner cases of a switch/case C statement, included by
      kernel/userspace.c, mapping kernel object types to their sizes.
      This is used for allocating instances of them at runtime
      (CONFIG_DYNAMIC_OBJECTS) in the obj_size_get() function.
"""

import argparse
import json
import math
import os
import struct
import sys
from collections import OrderedDict

# Keys in this dictionary are structs which should be recognized as kernel
# objects. Values are a tuple:
#
#  - The first item is None, or the name of a Kconfig that
#    indicates the presence of this object's definition in case it is not
#    available in all configurations.
#
#  - The second item is a boolean indicating whether it is permissible for
#    the object to be located in user-accessible memory.
#
#  - The third items is a boolean indicating whether this item can be
#    dynamically allocated with k_object_alloc(). Keep this in sync with
#    the switch statement in z_impl_k_object_alloc().
#
# Key names in all caps do not correspond to a specific data type but instead
# indicate that objects of its type are of a family of compatible data
# structures

# Regular dictionaries are ordered only with Python 3.6 and
# above. Good summary and pointers to official documents at:
# https://stackoverflow.com/questions/39980323/are-dictionaries-ordered-in-python-3-6
kobjects = OrderedDict(
    [
        ("k_mem_slab", (None, False, True)),
        ("k_msgq", (None, False, True)),
        ("k_mutex", (None, False, True)),
        ("k_pipe", (None, False, True)),
        ("k_queue", (None, False, True)),
        ("k_poll_signal", (None, False, True)),
        ("k_sem", (None, False, True)),
        ("k_stack", (None, False, True)),
        ("k_thread", (None, False, True)),  # But see #
        ("k_timer", (None, False, True)),
        ("z_thread_stack_element", (None, False, False)),
        ("device", (None, False, False)),
        ("NET_SOCKET", (None, False, False)),
        ("net_if", (None, False, False)),
        ("sys_mutex", ("CONFIG_SYS_MUTEX_IMPL_K_MUTEX", True, False)),
        ("k_condvar", (None, False, True)),
        ("k_event", ("CONFIG_EVENTS", False, True)),
        ("ztest_suite_node", ("CONFIG_ZTEST", True, False)),
        ("ztest_suite_stats", ("CONFIG_ZTEST", True, False)),
        ("ztest_unit_test", ("CONFIG_ZTEST", True, False)),
        ("ztest_test_rule", ("CONFIG_ZTEST", True, False)),
        ("rtio", ("CONFIG_RTIO", False, False)),
        ("rtio_iodev", ("CONFIG_RTIO", False, False)),
        ("rtio_pool", ("CONFIG_RTIO", False, False)),
        ("adc_decoder_api", (None, True, False)),
        ("sensor_decoder_api", (None, True, False)),
    ]
)


def kobject_to_enum(kobj):
    if kobj.startswith("k_") or kobj.startswith("z_"):
        name = kobj[2:]
    else:
        name = kobj

    return f"K_OBJ_{name.upper()}"


subsystems = [
    # Editing the list is deprecated, add the __subsystem sentinel to your driver
    # api declaration instead. e.x.
    #
    # __subsystem struct my_driver_api {
    #    ....
    # };
]

# Names of all structs tagged with __net_socket, found by parse_syscalls.py
net_sockets = []


def subsystem_to_enum(subsys):
    if not subsys.endswith("_driver_api"):
        raise Exception(f"__subsystem is missing _driver_api suffix: ({subsys})")

    return "K_OBJ_DRIVER_" + subsys[:-11].upper()


# --- debug stuff ---

scr = os.path.basename(sys.argv[0])


def debug(text):
    if not args.verbose:
        return
    sys.stdout.write(scr + ": " + text + "\n")


def error(text):
    sys.exit(f"{scr} ERROR: {text}")


def debug_die(die, text):
    lp_header = die.dwarfinfo.line_program_for_CU(die.cu).header
    files = lp_header["file_entry"]
    includes = lp_header["include_directory"]

    dwarf_v5 = lp_header.version >= 5

    file_index = die.attributes["DW_AT_decl_file"].value
    fileinfo = files[file_index if dwarf_v5 else file_index - 1]
    filename = fileinfo.name.decode("utf-8")

    dir_index = fileinfo.dir_index
    if dwarf_v5:
        filedir = includes[dir_index].decode("utf-8")
    elif dir_index == 0:
        filedir = ""
    else:
        filedir = includes[dir_index - 1].decode("utf-8")

    path = os.path.join(filedir, filename)
    lineno = die.attributes["DW_AT_decl_line"].value

    debug(str(die))
    debug(f"File '{path}', line {lineno}:")
    debug(f"    {text}")


# -- ELF processing

DW_OP_addr = 0x3
DW_OP_plus_uconst = 0x23
DW_OP_fbreg = 0x91
DW_OP_addrx = 0xA1
STACK_TYPE = "z_thread_stack_element"
thread_counter = 0
sys_mutex_counter = 0
stack_counter = 0

# Global type environment. Populated by pass 1.
type_env = {}
extern_env = {}


class KobjectInstance:
    def __init__(self, type_obj, addr):
        self.addr = addr
        self.type_obj = type_obj

        # Type name determined later since drivers needs to look at the
        # API struct address
        self.type_name = None
        self.data = 0


class KobjectType:
    def __init__(self, offset, name, size, api=False):
        self.name = name
        self.size = size
        self.offset = offset
        self.api = api

    def __repr__(self):
        return f"<kobject {self.name}>"

    @staticmethod
    def has_kobject():
        return True

    def get_kobjects(self, addr):
        return {addr: KobjectInstance(self, addr)}


class ArrayType:
    def __init__(self, offset, elements, member_type):
        self.elements = elements
        self.member_type = member_type
        self.offset = offset

    def __repr__(self):
        return f"<array of {self.member_type}>"

    def has_kobject(self):
        if self.member_type not in type_env:
            return False

        return type_env[self.member_type].has_kobject()

    def get_kobjects(self, addr):
        mt = type_env[self.member_type]

        # Stacks are arrays of _k_stack_element_t but we want to treat
        # the whole array as one kernel object (a thread stack)
        # Data value gets set to size of entire region
        if isinstance(mt, KobjectType) and mt.name == STACK_TYPE:
            # An array of stacks appears as a multi-dimensional array.
            # The last size is the size of each stack. We need to track
            # each stack within the array, not as one huge stack object.
            *dimensions, stacksize = self.elements
            num_members = 1
            for e in dimensions:
                num_members = num_members * e

            ret = {}
            for i in range(num_members):
                a = addr + (i * stacksize)
                o = mt.get_kobjects(a)
                o[a].data = stacksize
                ret.update(o)
            return ret

        objs = {}

        # Multidimensional array flattened out
        num_members = 1
        for e in self.elements:
            num_members = num_members * e

        for i in range(num_members):
            objs.update(mt.get_kobjects(addr + (i * mt.size)))
        return objs


class AggregateTypeMember:
    def __init__(self, offset, member_name, member_type, member_offset):
        self.member_name = member_name
        self.member_type = member_type
        if isinstance(member_offset, list):
            # DWARF v2, location encoded as set of operations
            # only "DW_OP_plus_uconst" with ULEB128 argument supported
            if member_offset[0] == 0x23:
                if len(member_offset) < 2:
                    raise NotImplementedError(
                        f"DW_OP_plus_uconst with no operand ({self.member_name}:{self.member_type})"
                    )
                self.member_offset, _ = decode_uleb128(member_offset, 1)
            else:
                err = "not yet supported location operation "
                err += f"({self.member_name}:{self.member_type}:{member_offset[0]})"
                raise NotImplementedError(err)
        else:
            self.member_offset = member_offset

    def __repr__(self):
        return f"<member {self.member_name}, type {self.member_type}, offset {self.member_offset}>"

    def has_kobject(self):
        if self.member_type not in type_env:
            return False

        return type_env[self.member_type].has_kobject()

    def get_kobjects(self, addr):
        mt = type_env[self.member_type]
        return mt.get_kobjects(addr + self.member_offset)


class ConstType:
    def __init__(self, child_type):
        self.child_type = child_type

    def __repr__(self):
        return f"<const {self.child_type}>"

    @property
    def size(self):
        # Delegate to the underlying type so that arrays of const-qualified
        # kernel objects (e.g. "const struct device foo[N]") can compute the
        # per-element stride. Mirrors has_kobject()/get_kobjects() delegation.
        return type_env[self.child_type].size

    def has_kobject(self):
        if self.child_type not in type_env:
            return False

        return type_env[self.child_type].has_kobject()

    def get_kobjects(self, addr):
        return type_env[self.child_type].get_kobjects(addr)


class AggregateType:
    def __init__(self, offset, name, size):
        self.name = name
        self.size = size
        self.offset = offset
        self.members = []

    def add_member(self, member):
        self.members.append(member)

    def __repr__(self):
        return f"<struct {self.name}, with {self.members}>"

    def has_kobject(self):
        result = False

        bad_members = []

        for member in self.members:
            if member.has_kobject():
                result = True
            else:
                bad_members.append(member)
                # Don't need to consider this again, just remove it

        for bad_member in bad_members:
            self.members.remove(bad_member)

        return result

    def get_kobjects(self, addr):
        objs = {}
        for member in self.members:
            objs.update(member.get_kobjects(addr))
        return objs


# --- helper functions for getting data from DIEs ---


def die_get_spec(die):
    if 'DW_AT_specification' not in die.attributes:
        return None

    spec_val = die.attributes["DW_AT_specification"].value

    # offset of the DW_TAG_variable for the extern declaration
    offset = spec_val + die.cu.cu_offset

    return extern_env.get(offset)


def die_get_name(die):
    if 'DW_AT_name' not in die.attributes:
        die = die_get_spec(die)
        if not die:
            return None

    return die.attributes["DW_AT_name"].value.decode("utf-8")


def die_key(die):
    from elftools.dwarf.typeunit import TypeUnit

    if isinstance(die.cu, TypeUnit):
        return -die.offset - 1
    return die.offset


def die_resolve_ref(die, attribute):
    from elftools.common.exceptions import DWARFError

    try:
        return die.get_DIE_from_attribute(attribute)
    except (KeyError, NotImplementedError, DWARFError):
        return None


def die_get_type_offset(die):
    if 'DW_AT_type' not in die.attributes:
        die = die_get_spec(die)
        if not die:
            return None

    type_die = die_resolve_ref(die, "DW_AT_type")
    if type_die is None:
        return None

    if "DW_AT_signature" in type_die.attributes:
        definition = die_resolve_ref(type_die, "DW_AT_signature")
        if definition is not None:
            type_die = definition
        else:
            name = die_get_name(type_die) or "<anon>"
            debug(f"unresolved DW_AT_signature for type '{name}'")

    return die_key(type_die)


def die_get_byte_size(die):
    if 'DW_AT_byte_size' not in die.attributes:
        return 0

    return die.attributes["DW_AT_byte_size"].value


def analyze_die_struct(die):
    name = die_get_name(die) or "<anon>"
    offset = die_key(die)
    size = die_get_byte_size(die)

    # Incomplete type
    if not size:
        return

    if name in kobjects:
        type_env[offset] = KobjectType(offset, name, size)
    elif name in subsystems:
        type_env[offset] = KobjectType(offset, name, size, api=True)
    elif name in net_sockets:
        type_env[offset] = KobjectType(offset, "NET_SOCKET", size)
    else:
        at = AggregateType(offset, name, size)
        type_env[offset] = at

        for child in die.iter_children():
            if child.tag != "DW_TAG_member":
                continue
            data_member_location = child.attributes.get("DW_AT_data_member_location")
            if not data_member_location:
                continue

            child_type = die_get_type_offset(child)
            member_offset = data_member_location.value
            cname = die_get_name(child) or "<anon>"
            m = AggregateTypeMember(child.offset, cname, child_type, member_offset)
            at.add_member(m)

        return


def analyze_die_const(die):
    type_offset = die_get_type_offset(die)
    if not type_offset:
        return

    type_env[die_key(die)] = ConstType(type_offset)


def _is_constant_form(form):
    # A subrange bound is a plain integer count only for constant-class forms.
    # DWARF <=4 GCC uses DW_FORM_dataN; DWARF 5 GCC uses DW_FORM_implicit_const,
    # and other producers use the signed/unsigned LEB forms. Anything else
    # (an exprloc/block computing a dynamic bound, or a reference) is not a
    # constant we can turn into an element count, so it is skipped.
    return form.startswith("DW_FORM_data") or form in (
        "DW_FORM_implicit_const",
        "DW_FORM_sdata",
        "DW_FORM_udata",
    )


def analyze_die_array(die):
    type_offset = die_get_type_offset(die)
    elements = []

    for child in die.iter_children():
        if child.tag != "DW_TAG_subrange_type":
            continue

        if "DW_AT_upper_bound" in child.attributes:
            ub = child.attributes["DW_AT_upper_bound"]

            if not _is_constant_form(ub.form):
                continue

            elements.append(ub.value + 1)
        # in DWARF 4, e.g. ARC Metaware toolchain, DW_AT_count is used
        # not DW_AT_upper_bound
        elif "DW_AT_count" in child.attributes:
            ub = child.attributes["DW_AT_count"]

            if not _is_constant_form(ub.form):
                continue

            elements.append(ub.value)
        else:
            continue

    if not elements:
        if type_offset in type_env:
            mt = type_env[type_offset]
            if mt.has_kobject() and isinstance(mt, KobjectType) and mt.name == STACK_TYPE:
                elements.append(1)
                type_env[die_key(die)] = ArrayType(die_key(die), elements, type_offset)
    else:
        type_env[die_key(die)] = ArrayType(die_key(die), elements, type_offset)


def analyze_typedef(die):
    type_offset = die_get_type_offset(die)

    if type_offset not in type_env:
        return

    type_env[die_key(die)] = type_env[type_offset]


def decode_uleb128(data, idx):
    if idx >= len(data):
        raise ValueError(f"ULEB128 decode: no data at index {idx} (length {len(data)})")
    value = 0
    shift = 0
    while idx < len(data):
        byte = data[idx]
        idx += 1
        value |= (byte & 0x7F) << shift
        if (byte & 0x80) == 0:
            return value, idx
        shift += 7
    raise ValueError("ULEB128 decode: sequence ended without terminating byte")


# --- lean .debug_info walker ---
#
# Fully decoding every DIE with pyelftools dominates the run time of this
# script, yet find_kobjects() only acts on a few percent of them. The walker
# below steps over the attributes of all other DIEs using only the abbrev
# declaration and the form sizes, and hands the DIEs it needs to pyelftools.

# Skip operations for forms whose size is not a fixed byte count. Fixed sizes
# are stored as the byte count itself (>= 0). SKIP_LEB128 covers both ULEB128
# and SLEB128, which share the continuation bit encoding.
SKIP_LEB128 = -1
SKIP_STRING = -2
SKIP_BLOCK = -3
SKIP_BLOCK1 = -4
SKIP_BLOCK2 = -5
SKIP_BLOCK4 = -6

# Placeholders resolved per compilation unit
_FORM_ADDRESS_SIZE = "address_size"
_FORM_OFFSET_SIZE = "offset_size"
_FORM_REF_ADDR_SIZE = "ref_addr_size"

FORM_SKIP = {
    "DW_FORM_addr": _FORM_ADDRESS_SIZE,
    "DW_FORM_addrx1": 1,
    "DW_FORM_addrx2": 2,
    "DW_FORM_addrx3": 3,
    "DW_FORM_addrx4": 4,
    "DW_FORM_data1": 1,
    "DW_FORM_data2": 2,
    "DW_FORM_data4": 4,
    "DW_FORM_data8": 8,
    "DW_FORM_data16": 16,
    "DW_FORM_flag": 1,
    "DW_FORM_flag_present": 0,
    "DW_FORM_implicit_const": 0,
    "DW_FORM_ref1": 1,
    "DW_FORM_ref2": 2,
    "DW_FORM_ref4": 4,
    "DW_FORM_ref8": 8,
    "DW_FORM_ref_sig8": 8,
    "DW_FORM_ref_sup4": 4,
    "DW_FORM_ref_sup8": 8,
    "DW_FORM_strx1": 1,
    "DW_FORM_strx2": 2,
    "DW_FORM_strx3": 3,
    "DW_FORM_strx4": 4,
    "DW_FORM_strp": _FORM_OFFSET_SIZE,
    "DW_FORM_line_strp": _FORM_OFFSET_SIZE,
    "DW_FORM_strp_sup": _FORM_OFFSET_SIZE,
    "DW_FORM_sec_offset": _FORM_OFFSET_SIZE,
    "DW_FORM_GNU_ref_alt": _FORM_OFFSET_SIZE,
    "DW_FORM_GNU_strp_alt": _FORM_OFFSET_SIZE,
    "DW_FORM_ref_addr": _FORM_REF_ADDR_SIZE,
    "DW_FORM_udata": SKIP_LEB128,
    "DW_FORM_sdata": SKIP_LEB128,
    "DW_FORM_ref_udata": SKIP_LEB128,
    "DW_FORM_strx": SKIP_LEB128,
    "DW_FORM_addrx": SKIP_LEB128,
    "DW_FORM_loclistx": SKIP_LEB128,
    "DW_FORM_rnglistx": SKIP_LEB128,
    "DW_FORM_GNU_addr_index": SKIP_LEB128,
    "DW_FORM_GNU_str_index": SKIP_LEB128,
    "DW_FORM_string": SKIP_STRING,
    "DW_FORM_exprloc": SKIP_BLOCK,
    "DW_FORM_block": SKIP_BLOCK,
    "DW_FORM_block1": SKIP_BLOCK1,
    "DW_FORM_block2": SKIP_BLOCK2,
    "DW_FORM_block4": SKIP_BLOCK4,
}

# Tags whose DIEs find_kobjects() analyzes in step 1
TYPE_TAGS = (
    "DW_TAG_structure_type",
    "DW_TAG_const_type",
    "DW_TAG_array_type",
    "DW_TAG_typedef",
)


def form_skip_ops(forms, address_size, offset_size, version):
    """Return the skip operations for a list of attribute forms

    Consecutive fixed sizes are merged. Returns None if a form is unknown or
    its size cannot be told from the abbrev declaration (DW_FORM_indirect).
    """
    sizes = {
        _FORM_ADDRESS_SIZE: address_size,
        _FORM_OFFSET_SIZE: offset_size,
        _FORM_REF_ADDR_SIZE: address_size if version == 2 else offset_size,
    }
    ops = []
    for form in forms:
        op = FORM_SKIP.get(form)
        if op is None:
            return None
        op = sizes.get(op, op)
        if op >= 0 and len(ops) > 0 and ops[-1] >= 0:
            ops[-1] += op
        else:
            ops.append(op)

    return ops


def skip_attrs(data, pos, ops, byteorder):
    """Return the offset in data past the attributes described by ops"""
    for op in ops:
        if op >= 0:
            pos += op
        elif op == SKIP_LEB128:
            while data[pos] & 0x80:
                pos += 1
            pos += 1
        elif op == SKIP_STRING:
            pos = data.index(0, pos) + 1
        elif op == SKIP_BLOCK:
            length, pos = decode_uleb128(data, pos)
            pos += length
        elif op == SKIP_BLOCK1:
            pos += 1 + data[pos]
        elif op == SKIP_BLOCK2:
            pos += 2 + int.from_bytes(data[pos : pos + 2], byteorder)
        else:
            pos += 4 + int.from_bytes(data[pos : pos + 4], byteorder)

    return pos


def abbrev_is_candidate(tag, attr_specs, verbose):
    """Tell whether find_kobjects() may act on a DIE with this abbrev"""
    if tag in TYPE_TAGS:
        return True

    if tag != "DW_TAG_variable":
        return False

    # Step 3 of find_kobjects() records extern declarations and resolves
    # variables with an exprloc or block1 location. Every other variable
    # only produces a debug message. The actual form of a DW_FORM_indirect
    # location is only known from the DIE itself.
    if verbose:
        return True

    for name, form in attr_specs:
        if name == "DW_AT_declaration":
            return True
        if name == "DW_AT_location" and form in (
            "DW_FORM_exprloc",
            "DW_FORM_block1",
            "DW_FORM_indirect",
        ):
            return True

    return False


def iter_candidate_dies(dwarfinfo, little_endian, verbose):
    """Yield the DIEs find_kobjects() may act on

    Type units from .debug_types come first and are decoded in full. A
    typedef or an unsized array is recorded only once its target type is
    known, and a type unit can refer to one in a later unit, so the type
    units are scanned again until no new type appears. The compile units
    follow in .debug_info order.
    """
    while True:
        known = len(type_env)
        for tu in dwarfinfo.iter_TUs():
            yield from tu.iter_DIEs()
        if len(type_env) == known:
            break

    if dwarfinfo.supplementary_dwarfinfo is not None:
        # Only set when the caller loads supplementary DWARF, which
        # open_elf() does not (no stream loader); keep the full walk then
        for cu in dwarfinfo.iter_CUs():
            yield from cu.iter_DIEs()
        return

    # pyelftools keeps DWARF sections in a BytesIO
    data = dwarfinfo.debug_info_sec.stream.getvalue()
    byteorder = "little" if little_endian else "big"

    for cu in dwarfinfo.iter_CUs():
        abbrevs = cu.get_abbrev_table()
        address_size = cu["address_size"]
        offset_size = 8 if cu.dwarf_format() == 64 else 4
        version = cu["version"]
        plans = {}

        pos = cu.cu_die_offset
        end = cu.cu_offset + cu.size
        while pos < end:
            code, attr_pos = decode_uleb128(data, pos)
            if code == 0:
                # Null entry
                pos = attr_pos
                continue

            plan = plans.get(code)
            if plan is None:
                decl = abbrevs.get_abbrev(code)
                attr_specs = list(decl.iter_attr_specs())
                candidate = abbrev_is_candidate(decl["tag"], attr_specs, verbose)
                ops = form_skip_ops(
                    [form for _, form in attr_specs], address_size, offset_size, version
                )
                plan = (candidate, ops)
                plans[code] = plan

            candidate, ops = plan
            if candidate or ops is None:
                die = cu.get_DIE_from_refaddr(pos)
                if candidate:
                    yield die
                pos += die.size
            else:
                pos = skip_attrs(data, attr_pos, ops, byteorder)

        if pos != end:
            error(f"DWARF walk of CU at {hex(cu.cu_offset)} ended at {hex(pos)}, not {hex(end)}")


def unpack_pointer(elf, data, offset):
    endian_code = "<" if elf.little_endian else ">"
    if elf.elfclass == 32:
        size_code = "I"
        size = 4
    else:
        size_code = "Q"
        size = 8

    return struct.unpack(endian_code + size_code, data[offset : offset + size])[0]


def addr_deref(elf, addr):
    for section in elf.iter_sections():
        start = section['sh_addr']
        end = start + section['sh_size']

        if start <= addr < end:
            data = section.data()
            offset = addr - start
            return unpack_pointer(elf, data, offset)

    return 0


def device_get_api_addr(elf, addr):
    # See include/device.h for a description of struct device
    offset = 8 if elf.elfclass == 32 else 16
    return addr_deref(elf, addr + offset)


def find_kobjects(elf, syms):
    global thread_counter
    global sys_mutex_counter
    global stack_counter

    if not elf.has_dwarf_info():
        sys.exit("ELF file has no DWARF information")

    # sys_mutex should only be considered a kobject if it is implemented
    # via k_mutex
    if "CONFIG_SYS_MUTEX_IMPL_K_MUTEX" not in syms:
        del kobjects["sys_mutex"]

    app_smem_start = syms["_app_smem_start"]
    app_smem_end = syms["_app_smem_end"]

    user_stack_start = syms["z_user_stacks_start"]
    user_stack_end = syms["z_user_stacks_end"]

    di = elf.get_dwarf_info()

    variables = []

    # Step 1: collect all type information.
    for die in iter_candidate_dies(di, elf.little_endian, args.verbose):
        # Unions are disregarded, kernel objects should never be union
        # members since the memory is not dedicated to that object and
        # could be something else
        if die.tag == "DW_TAG_structure_type":
            analyze_die_struct(die)
        elif die.tag == "DW_TAG_const_type":
            analyze_die_const(die)
        elif die.tag == "DW_TAG_array_type":
            analyze_die_array(die)
        elif die.tag == "DW_TAG_typedef":
            analyze_typedef(die)
        elif die.tag == "DW_TAG_variable":
            variables.append(die)

    # Step 2: filter type_env to only contain kernel objects, or structs
    # and arrays of kernel objects
    bad_offsets = []
    for offset, type_object in type_env.items():
        if not type_object.has_kobject():
            bad_offsets.append(offset)

    for offset in bad_offsets:
        del type_env[offset]

    # Step 3: Now that we know all the types we are looking for, examine
    # all variables
    all_objs = {}

    for die in variables:
        name = die_get_name(die)
        if not name:
            continue

        if name.startswith("__init_sys_init"):
            # Boot-time initialization function; not an actual device
            continue

        type_offset = die_get_type_offset(die)

        # Is this a kernel object, or a structure containing kernel
        # objects?
        if type_offset not in type_env:
            continue

        if "DW_AT_declaration" in die.attributes:
            # Extern declaration, only used indirectly
            extern_env[die.offset] = die
            continue

        if "DW_AT_location" not in die.attributes:
            debug_die(die, f"No location information for object '{name}'; possibly stack allocated")
            continue

        loc = die.attributes["DW_AT_location"]
        if loc.form not in ("DW_FORM_exprloc", "DW_FORM_block1"):
            debug_die(die, f"kernel object '{name}' unexpected location format")
            continue

        opcode = loc.value[0]
        if opcode not in (DW_OP_addr, DW_OP_addrx):
            # Check if frame pointer offset DW_OP_fbreg
            if opcode == DW_OP_fbreg:
                debug_die(die, f"kernel object '{name}' found on stack")
            else:
                debug_die(die, f"kernel object '{name}' unexpected exprloc opcode {hex(opcode)}")
            continue

        endian_code = "<" if elf.little_endian else ">"
        if opcode == DW_OP_addrx:
            # DWARF v5: the operand is a ULEB128 index into .debug_addr rather
            # than an inline address.
            addr_index, uconst_idx = decode_uleb128(loc.value, 1)
            try:
                addr = die.dwarfinfo.get_addr(die.cu, addr_index)
            except Exception:
                debug_die(die, f"kernel object '{name}' unresolvable DW_OP_addrx index")
                continue
        elif "CONFIG_64BIT" in syms:
            addr = struct.unpack(endian_code + "Q", bytes(loc.value[1:9]))[0]
            uconst_idx = 9
        else:
            addr = struct.unpack(endian_code + "I", bytes(loc.value[1:5]))[0]
            uconst_idx = 5

        # Handle a DW_FORM_exprloc that contains a DW_OP_addr, followed immediately by
        # a DW_OP_plus_uconst. The offset is ULEB128-encoded and may span multiple bytes.
        if len(loc.value) > uconst_idx and loc.value[uconst_idx] == DW_OP_plus_uconst:
            if len(loc.value) <= uconst_idx + 1:
                debug_die(die, f"kernel object '{name}' DW_OP_plus_uconst missing operand")
                continue
            uconst_val, _ = decode_uleb128(loc.value, uconst_idx + 1)
            addr += uconst_val

        if addr == 0:
            # Never linked; gc-sections deleted it
            continue

        type_obj = type_env[type_offset]
        objs = type_obj.get_kobjects(addr)
        all_objs.update(objs)

        debug(f"symbol '{name}' at {hex(addr)} contains {len(objs)} object(s)")

    # Step 4: objs is a dictionary mapping variable memory addresses to
    # their associated type objects. Now that we have seen all variables
    # and can properly look up API structs, convert this into a dictionary
    # mapping variables to the C enumeration of what kernel object type it
    # is.
    ret = {}
    for addr, ko in all_objs.items():
        # API structs don't get into the gperf table
        if ko.type_obj.api:
            continue

        _, user_ram_allowed, _ = kobjects[ko.type_obj.name]
        if not user_ram_allowed and app_smem_start <= addr < app_smem_end:
            debug(f"object '{ko.type_obj.name}' found in invalid location {hex(addr)}")
            continue

        if ko.type_obj.name == STACK_TYPE and (addr < user_stack_start or addr >= user_stack_end):
            debug(f"skip kernel-only stack at {hex(addr)}")
            continue

        # At this point we know the object will be included in the gperf table
        if ko.type_obj.name == "k_thread":
            # Assign an ID for this thread object, used to track its
            # permissions to other kernel objects
            ko.data = thread_counter
            thread_counter = thread_counter + 1
        elif ko.type_obj.name == "sys_mutex":
            ko.data = f"&kernel_mutexes[{sys_mutex_counter}]"
            sys_mutex_counter += 1
        elif ko.type_obj.name == STACK_TYPE:
            stack_counter += 1

        if ko.type_obj.name != "device":
            # Not a device struct so we immediately know its type
            ko.type_name = kobject_to_enum(ko.type_obj.name)
            ret[addr] = ko
            continue

        # Device struct. Need to get the address of its API struct,
        # if it has one.
        apiaddr = device_get_api_addr(elf, addr)
        if apiaddr not in all_objs:
            if apiaddr == 0:
                debug(f"device instance at 0x{addr:x} has no associated subsystem")
            else:
                debug(f"device instance at 0x{addr:x} has unknown API 0x{apiaddr:x}")
            # API struct does not correspond to a known subsystem, skip it
            continue

        apiobj = all_objs[apiaddr]
        ko.type_name = subsystem_to_enum(apiobj.type_obj.name)
        ret[addr] = ko

    debug(f"found {len(ret)} kernel object instances total")

    # 1. Before python 3.7 dict order is not guaranteed. With Python
    #    3.5 it doesn't seem random with *integer* keys but can't
    #    rely on that.
    # 2. OrderedDict means _insertion_ order, so not enough because
    #    built from other (random!) dicts: need to _sort_ first.
    # 3. Sorting memory address looks good.
    return OrderedDict(sorted(ret.items()))


def open_elf(path):
    # pyelftools is imported here rather than at module level: the modes that
    # do not read an ELF file then skip its import time.
    import elftools
    from elftools.elf.elffile import ELFFile
    from packaging import version

    if version.parse(elftools.__version__) < version.parse('0.33'):
        sys.exit("pyelftools is out of date, need version 0.33 or later")

    return ELFFile(open(path, "rb"))  # noqa: SIM115


def get_symbols(elf):
    from elftools.elf.sections import SymbolTableSection

    for section in elf.iter_sections():
        if isinstance(section, SymbolTableSection):
            return {sym.name: sym.entry.st_value for sym in section.iter_symbols()}

    raise LookupError("Could not find symbol table")


# -- GPERF generation logic

header = """%compare-lengths
%define lookup-function-name z_object_lookup
%language=ANSI-C
%global-table
%struct-type
%{
#include <zephyr/kernel.h>
#include <zephyr/toolchain.h>
#include <zephyr/internal/syscall_handler.h>
#include <string.h>
%}
struct k_object;
"""

# Different versions of gperf have different prototypes for the lookup
# function, best to implement the wrapper here. The pointer value itself is
# turned into a string, we told gperf to expect binary strings that are not
# NULL-terminated.
footer = """%%
struct k_object *z_object_gperf_find(const void *obj)
{
    return z_object_lookup((const char *)obj, sizeof(void *));
}

void z_object_gperf_wordlist_foreach(_wordlist_cb_func_t func, void *context)
{
    int i;

    for (i = MIN_HASH_VALUE; i <= MAX_HASH_VALUE; i++) {
        if (wordlist[i].name != NULL) {
            func(&wordlist[i], context);
        }
    }
}

#ifndef CONFIG_DYNAMIC_OBJECTS
struct k_object *k_object_find(const void *obj)
	ALIAS_OF(z_object_gperf_find);

void k_object_wordlist_foreach(_wordlist_cb_func_t func, void *context)
	ALIAS_OF(z_object_gperf_wordlist_foreach);
#endif
"""


def write_gperf_table(fp, syms, objs, little_endian, static_begin, static_end):
    fp.write(header)
    if sys_mutex_counter != 0:
        fp.write(f"static struct k_mutex kernel_mutexes[{sys_mutex_counter}] = {{\n")
        for i in range(sys_mutex_counter):
            fp.write(f"Z_MUTEX_INITIALIZER(kernel_mutexes[{i}])")
            if i != sys_mutex_counter - 1:
                fp.write(", ")
        fp.write("};\n")

    metadata_names = {
        "K_OBJ_THREAD": "thread_id",
    }

    if "CONFIG_SYS_MUTEX_IMPL_K_MUTEX" in syms:
        metadata_names["K_OBJ_SYS_MUTEX"] = "mutex"

    if "CONFIG_GEN_PRIV_STACKS" in syms:
        metadata_names["K_OBJ_THREAD_STACK_ELEMENT"] = "stack_data"
        if stack_counter != 0:
            # Same as K_KERNEL_STACK_ARRAY_DEFINE, but routed to a different
            # memory section.
            fp.write(
                "static uint8_t Z_GENERIC_SECTION(.priv_stacks.noinit) "
                " __aligned(Z_KERNEL_STACK_OBJ_ALIGN)"
                f" priv_stacks[{stack_counter}][K_KERNEL_STACK_LEN(CONFIG_PRIVILEGED_STACK_SIZE)];"
                "\n"
            )

            fp.write(f"static const struct z_stack_data stack_data[{stack_counter}] = {{\n")
            counter = 0
            for _, ko in objs.items():
                if ko.type_name != "K_OBJ_THREAD_STACK_ELEMENT":
                    continue

                # ko.data currently has the stack size. fetch the value to
                # populate the appropriate entry in stack_data, and put
                # a reference to the entry in stack_data into the data value
                # instead
                size = ko.data
                ko.data = f"&stack_data[{counter}]"
                fp.write(f"\t{{ {size}, (uint8_t *)(&priv_stacks[{counter}]) }}")
                if counter != (stack_counter - 1):
                    fp.write(",")
                fp.write("\n")
                counter += 1
            fp.write("};\n")
    else:
        metadata_names["K_OBJ_THREAD_STACK_ELEMENT"] = "stack_size"

    fp.write("%%\n")
    # Setup variables for mapping thread indexes
    thread_max_bytes = syms["CONFIG_MAX_THREAD_BYTES"]
    thread_idx_map = {}

    for i in range(0, thread_max_bytes):
        thread_idx_map[i] = 0xFF

    for obj_addr, ko in objs.items():
        obj_type = ko.type_name
        # pre-initialized objects fall within this memory range, they are
        # either completely initialized at build time, or done automatically
        # at boot during some PRE_KERNEL_* phase
        initialized = static_begin <= obj_addr < static_end
        is_driver = obj_type.startswith("K_OBJ_DRIVER_")

        if "CONFIG_64BIT" in syms:
            format_code = "Q"
        else:
            format_code = "I"

        if little_endian:
            endian = "<"
        else:
            endian = ">"

        byte_str = struct.pack(endian + format_code, obj_addr)
        fp.write("\"")
        for byte in byte_str:
            val = f"\\x{byte:02x}"
            fp.write(val)

        flags = "0"
        if initialized:
            flags += " | K_OBJ_FLAG_INITIALIZED"
        if is_driver:
            flags += " | K_OBJ_FLAG_DRIVER"

        tname = metadata_names.get(ko.type_name, "unused")

        fp.write(f"\", {{0}}, {obj_type}, {flags}, {{ .{tname} = {ko.data} }}\n")

        if obj_type == "K_OBJ_THREAD":
            idx = math.floor(ko.data / 8)
            bit = ko.data % 8
            thread_idx_map[idx] = thread_idx_map[idx] & ~(2**bit)

    fp.write(footer)

    # Generate the array of already mapped thread indexes
    fp.write('\n')
    fp.write('Z_GENERIC_DOT_SECTION(data)\n')
    fp.write(f'uint8_t _thread_idx_map[{thread_max_bytes}] = {{')

    for i in range(0, thread_max_bytes):
        fp.write(f' 0x{thread_idx_map[i]:x}, ')

    fp.write('};\n')


driver_macro_tpl = """
#define K_SYSCALL_DRIVER_%(upper)s(ptr, op) K_SYSCALL_DRIVER_GEN(ptr, op, %(lower)s, %(upper)s)
"""


def write_validation_output(fp):
    fp.write("#ifndef DRIVER_VALIDATION_GEN_H\n")
    fp.write("#define DRIVER_VALIDATION_GEN_H\n")

    fp.write("""#define K_SYSCALL_DRIVER_GEN(ptr, op, driver_lower_case, driver_upper_case) \\
		(K_SYSCALL_OBJ(ptr, K_OBJ_DRIVER_##driver_upper_case) || \\
		 K_SYSCALL_DRIVER_OP(ptr, driver_lower_case##_driver_api, op))
                """)  # noqa: E101

    for subsystem in subsystems:
        subsystem = subsystem.replace("_driver_api", "")

        fp.write(
            driver_macro_tpl
            % {
                "lower": subsystem.lower(),
                "upper": subsystem.upper(),
            }
        )

    fp.write("#endif /* DRIVER_VALIDATION_GEN_H */\n")


def write_kobj_types_output(fp):
    fp.write("/* Core kernel objects */\n")
    for kobj, obj_info in kobjects.items():
        dep, _, _ = obj_info
        if kobj == "device":
            continue

        if dep:
            fp.write(f"#ifdef {dep}\n")

        fp.write(f"{kobject_to_enum(kobj)},\n")

        if dep:
            fp.write("#endif\n")

    fp.write("/* Driver subsystems */\n")
    for subsystem in subsystems:
        subsystem = subsystem.replace("_driver_api", "").upper()
        fp.write(f"K_OBJ_DRIVER_{subsystem},\n")

    if subsystems:
        first = subsystems[0].replace("_driver_api", "").upper()
        last = subsystems[-1].replace("_driver_api", "").upper()
        fp.write(f"K_OBJ_DRIVER_FIRST = K_OBJ_DRIVER_{first},\n")
        fp.write(f"K_OBJ_DRIVER_LAST = K_OBJ_DRIVER_{last},\n")
    else:
        # There will always be core kernel objects. In the unlikely event
        # there are no driver subsystems, order the first and last driver
        # entries to values that will indicate an empty set (first > last).
        fp.write("K_OBJ_DRIVER_LAST,\n")
        fp.write("K_OBJ_DRIVER_FIRST,\n")


def write_kobj_otype_output(fp):
    fp.write("/* Core kernel objects */\n")
    for kobj, obj_info in kobjects.items():
        dep, _, _ = obj_info
        if kobj == "device":
            continue

        if dep:
            fp.write(f"#ifdef {dep}\n")

        fp.write(f'case {kobject_to_enum(kobj)}: ret = "{kobj}"; break;\n')
        if dep:
            fp.write("#endif\n")

    fp.write("/* Driver subsystems */\n")
    for subsystem in subsystems:
        subsystem = subsystem.replace("_driver_api", "")
        fp.write(f'case K_OBJ_DRIVER_{subsystem.upper()}: ret = "{subsystem} driver"; break;\n')


def write_kobj_size_output(fp):
    fp.write("/* Non device/stack objects */\n")
    for kobj, obj_info in kobjects.items():
        dep, _, alloc = obj_info

        if not alloc:
            continue

        if dep:
            fp.write(f"#ifdef {dep}\n")

        fp.write(f'case {kobject_to_enum(kobj)}: ret = sizeof(struct {kobj}); break;\n')
        if dep:
            fp.write("#endif\n")


def parse_subsystems_list_file(path):
    with open(path) as fp:
        subsys_list = json.load(fp)
    for entry in subsys_list["__subsystem"]:
        subsystems.append(entry if isinstance(entry, str) else entry["name"])
    net_sockets.extend(subsys_list["__net_socket"])


def parse_args():
    global args

    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
        allow_abbrev=False,
    )

    parser.add_argument("-k", "--kernel", required=False, help="Input zephyr ELF binary")
    parser.add_argument(
        "-g",
        "--gperf-output",
        required=False,
        help="Output list of kernel object addresses for gperf use",
    )
    parser.add_argument(
        "-V", "--validation-output", required=False, help="Output driver validation macros"
    )
    parser.add_argument(
        "-K", "--kobj-types-output", required=False, help="Output k_object enum constants"
    )
    parser.add_argument(
        "-S",
        "--kobj-otype-output",
        required=False,
        help="Output case statements for otype_to_str()",
    )
    parser.add_argument(
        "-Z", "--kobj-size-output", required=False, help="Output case statements for obj_size_get()"
    )
    parser.add_argument(
        "-i",
        "--include-subsystem-list",
        required=False,
        action='append',
        help='''Specifies a file with a JSON encoded list of subsystem names to append to
        the driver subsystems list. Can be specified multiple times:
        -i file1 -i file2 ...''',
    )

    parser.add_argument(
        "-v", "--verbose", action="store_true", help="Print extra debugging information"
    )
    args = parser.parse_args()
    if "VERBOSE" in os.environ:
        args.verbose = 1


def main():
    parse_args()

    if args.include_subsystem_list is not None:
        for list_file in args.include_subsystem_list:
            parse_subsystems_list_file(list_file)

    if args.gperf_output:
        assert args.kernel, "--kernel ELF required for --gperf-output"
        elf = open_elf(args.kernel)
        syms = get_symbols(elf)
        max_threads = syms["CONFIG_MAX_THREAD_BYTES"] * 8
        objs = find_kobjects(elf, syms)
        if not objs:
            sys.exit(
                f"zero kobjects found in {args.kernel}, "
                "but a CONFIG_USERSPACE build always has some; "
                "the DWARF scan likely failed to see the kernel object types"
            )

        if thread_counter > max_threads:
            err = f"Too many thread objects ({thread_counter})\n"
            err += f"Increase CONFIG_MAX_THREAD_BYTES to {-(-thread_counter // 8)}"
            sys.exit(err)

        with open(args.gperf_output, "w") as fp:
            write_gperf_table(
                fp,
                syms,
                objs,
                elf.little_endian,
                syms["_static_kernel_objects_begin"],
                syms["_static_kernel_objects_end"],
            )

    if args.validation_output:
        with open(args.validation_output, "w") as fp:
            write_validation_output(fp)

    if args.kobj_types_output:
        with open(args.kobj_types_output, "w") as fp:
            write_kobj_types_output(fp)

    if args.kobj_otype_output:
        with open(args.kobj_otype_output, "w") as fp:
            write_kobj_otype_output(fp)

    if args.kobj_size_output:
        with open(args.kobj_size_output, "w") as fp:
            write_kobj_size_output(fp)


if __name__ == "__main__":
    main()
