#!/usr/bin/env python3
#
# Copyright (c) 2018 Intel Corporation.
#
# SPDX-License-Identifier: Apache-2.0
#

"""
This script will relocate .text, .rodata, .data and .bss sections from required files
and places it in the required memory region. This memory region and file
are given to this python script in the form of a file.
A regular expression filter can be applied to select only the required sections from the file.

Example of content in such an input file would be::

   SRAM2:COPY:/home/xyz/zephyr/samples/hello_world/src/main.c,.*foo|.*bar
   SRAM1:COPY;LMA=FLASH_2:/home/xyz/zephyr/samples/hello_world/src/main2.c,.*bar
   FLASH2:NOCOPY:/home/xyz/zephyr/samples/hello_world/src/main3.c,

One can also specify the program header for a given memory region:

   SRAM2\\ :phdr0:COPY:/home/xyz/zephyr/samples/hello_world/src/main.c,

To invoke this script::

   python3 gen_relocate_app.py -f compile_commands.json -i input_file
                               -o generated_linker -c generated_code

Configuration that needs to be sent to the python script.

- If the memory is like SRAM1/SRAM2/CCD/AON then place full object in
  the sections
- If the memory type is appended with _DATA / _TEXT/ _RODATA/ _BSS only the
  selected memory is placed in the required memory region. Others are
  ignored.
- COPY/NOCOPY defines whether the script should generate the relocation code in
  code_relocation.c or not
- NOKEEP will suppress the default behavior of marking every relocated symbol
  with KEEP() in the generated linker script.

Multiple regions can be appended together like SRAM2_DATA_BSS
this will place data and bss inside SRAM2.
"""

import argparse
import glob
import json
import os
import re
import sys
import warnings
from collections import defaultdict
from enum import Enum
from pathlib import Path
from typing import NamedTuple, NewType

from elftools.elf.elffile import ELFFile
from elftools.elf.sections import SymbolTableSection

MemoryRegion = NewType('MemoryRegion', str)

LLEXT_HEAP_SECTIONS = (
    ".llext_heap",
    ".llext_ext_heap",
    ".llext_data_heap",
    ".llext_instr_heap",
    ".llext_metadata_heap",
)


class SectionKind(Enum):
    TEXT = "text"
    RODATA = "rodata"
    DATA = "data"
    BSS = "bss"
    NOINIT = "noinit"
    LITERAL = "literal"

    def __str__(self):
        return self.name

    @classmethod
    def for_section_named(cls, name: str):
        """
        Return the kind of section that includes a section with the given name.

        >>> SectionKind.for_section_with_name(".rodata.str1.4")
        <SectionKind.RODATA: 'rodata'>
        >>> SectionKind.for_section_with_name(".device_deps")
        None
        """
        if ".text." in name:
            return cls.TEXT
        elif ".rodata." in name:
            return cls.RODATA
        elif ".data." in name:
            return cls.DATA
        elif ".bss." in name:
            return cls.BSS
        elif ".noinit." in name or name in LLEXT_HEAP_SECTIONS:
            return cls.NOINIT
        elif ".literal." in name:
            return cls.LITERAL
        else:
            return None


class OutputSection(NamedTuple):
    obj_file_name: str
    section_name: str
    keep: bool = True


PRINT_TEMPLATE = """
                KEEP(*{obj_file_name}("{section_name}"))
"""

PRINT_TEMPLATE_NOKEEP = """
                *{obj_file_name}("{section_name}")
"""

SECTION_LOAD_MEMORY_SEQ = """
        __{mem}_{kind}_rom_start = LOADADDR(.{mem}_{kind}_reloc);
"""

LOAD_ADDRESS_LOCATION_FLASH = """
#ifdef CONFIG_XIP
GROUP_DATA_LINK_IN({0}, {lma}){phdr}
#else
GROUP_DATA_LINK_IN({0}, {0}){phdr}
#endif
"""

LOAD_ADDRESS_LOCATION_FLASH_NOCOPY = """
GROUP_LINK_IN({0}){phdr}
"""

LOAD_ADDRESS_LOCATION_BSS = "GROUP_NOLOAD_LINK_IN({0}, {0}){phdr}"

LOAD_ADDRESS_LOCATION_NOLOAD = "GROUP_NOLOAD_LINK_IN({0}, {0}){phdr}"

MPU_RO_REGION_START = """

     _{mem}_mpu_ro_region_start = ORIGIN({mem_upper});

"""

MPU_RO_REGION_END = """

    _{mem}_mpu_ro_region_end = .;

"""

# generic section creation format
LINKER_SECTION_SEQ = """

/* Linker section for memory region {mem_upper} for {kind_name} section  */

	SECTION_PROLOGUE(.{mem}_{kind}_reloc,{options},)
        {{
                . = ALIGN(4);
                {linker_sections}
                . = ALIGN(4);
	}} {load_address}
        __{mem}_{kind}_reloc_end = .;
        __{mem}_{kind}_reloc_start = ADDR(.{mem}_{kind}_reloc);
        __{mem}_{kind}_reloc_size = __{mem}_{kind}_reloc_end - __{mem}_{kind}_reloc_start;
"""

LINKER_SECTION_SEQ_MPU = """

/* Linker section for memory region {mem_upper} for {kind_name} section  */

	SECTION_PROLOGUE(.{mem}_{kind}_reloc,{options},)
        {{
                __{mem}_{kind}_reloc_start = .;
                {linker_sections}
#if {align_size}
                . = ALIGN({align_size});
#else
                MPU_ALIGN(__{mem}_{kind}_reloc_size);
#endif
                __{mem}_{kind}_reloc_end = .;
	}} {load_address}
        __{mem}_{kind}_reloc_size = __{mem}_{kind}_reloc_end - __{mem}_{kind}_reloc_start;
"""

SOURCE_CODE_INCLUDES = """
/* Auto generated code. Do not modify.*/
#include <zephyr/kernel.h>
#include <zephyr/linker/linker-defs.h>
#include <kernel_internal.h>
#include <zephyr/arch/common/init.h>
"""

EXTERN_LINKER_VAR_DECLARATION = """
extern char __{mem}_{kind}_reloc_start[];
extern char __{mem}_{kind}_rom_start[];
extern char __{mem}_{kind}_reloc_size[];
"""


DATA_COPY_FUNCTION = """
FUNC_NO_STACK_PROTECTOR void data_copy_xip_relocation(void)
{{
{0}
}}
"""

BSS_ZEROING_FUNCTION = """
void bss_zeroing_relocation(void)
{{
{0}
}}
"""

MEMCPY_TEMPLATE = """
	arch_early_memcpy(&__{mem}_{kind}_reloc_start, &__{mem}_{kind}_rom_start,
		           (size_t) &__{mem}_{kind}_reloc_size);

"""  # noqa: E101

MEMSET_TEMPLATE = """
	arch_early_memset(&__{mem}_bss_reloc_start, 0,
		           (size_t) &__{mem}_bss_reloc_size);
"""  # noqa: E101


def region_is_default_ram(region_name: str) -> bool:
    """
    Test whether a memory region with the given name is the system's default
    RAM region or not.

    This is used to determine whether some items need to be omitted from
    custom regions and instead be placed in the default. In particular, mutable
    data placed in the default RAM section is ignored and is allowed to be
    handled normally by the linker because it is placed in that region anyway.
    """
    return region_name == args.default_ram_region


def find_sections(filename: str, symbol_filter: str) -> 'dict[SectionKind, list[OutputSection]]':
    """
    Locate relocatable sections in the given object file.

    The output value maps categories of sections to the list of actual sections
    located in the object file that fit in that category.
    """
    obj_file_path = Path(filename)

    with open(obj_file_path, 'rb') as obj_file_desc:
        full_lib = ELFFile(obj_file_desc)
        if not full_lib:
            sys.exit("Error parsing file: " + filename)

        sections = [x for x in full_lib.iter_sections()]
        out = defaultdict(list)

        for section in sections:
            if not re.search(symbol_filter, section.name):
                # Section is filtered-out
                continue
            section_kind = SectionKind.for_section_named(section.name)
            if section_kind is None:
                continue

            out[section_kind].append(OutputSection(obj_file_path.name, section.name))

            # Common variables will be placed in the .bss section
            # only after linking in the final executable. This "if" finds
            # common symbols and warns the user of the problem.
            # The solution to which is simply assigning a 0 to
            # bss variable and it will go to the required place.
            if isinstance(section, SymbolTableSection):

                def is_common_symbol(s):
                    return s.entry["st_shndx"] == "SHN_COMMON"

                for symbol in filter(is_common_symbol, section.iter_symbols()):
                    warnings.warn(
                        "Common variable found. Move "
                        + symbol.name
                        + " to bss by assigning it to 0/NULL",
                        stacklevel=2,
                    )

    return out


def assign_to_correct_mem_region(
    memory_region: str,
    full_list_of_sections: 'dict[SectionKind, list[OutputSection]]',
    phdrs: dict[str, str],
    lmas: dict[str, str],
) -> 'dict[MemoryRegion, dict[SectionKind, list[OutputSection]]]':
    """
    Generate a mapping of memory region to collection of output sections to be
    placed in each region.
    """
    # Split off the PHDR and flags before parsing section and alignment suffixes.
    # In SRAM_4||COPY|LMA=FLASH_TEXT, 4 is the alignment and _TEXT is part of the load region.
    memory_region, phdr, *flags = memory_region.split('|')
    use_section_kinds, memory_region = section_kinds_from_memory_region(memory_region)

    memory_region, _, align_size = memory_region.partition('_')
    if align_size:
        mpu_align[memory_region] = int(align_size)

    # Directives for the same destination share one PHDR and LMA across section kinds.
    if phdr:
        phdrs[memory_region] = f' :{phdr}'
    for flag in flags:
        if flag.startswith('LMA='):
            lma = flag.removeprefix('LMA=')
            previous = lmas.setdefault(memory_region, lma)
            if previous != lma:
                sys.exit(f'Conflicting LMA for {memory_region}: {previous} and {lma}')

    keep_sections = 'NOKEEP' not in flags
    memory_region += '|COPY' if 'COPY' in flags else '|NOCOPY'

    output_sections = {}
    for used_kind in use_section_kinds:
        # Pass through section kinds that go into this memory region
        output_sections[used_kind] = [
            section._replace(keep=keep_sections) for section in full_list_of_sections[used_kind]
        ]

    return {MemoryRegion(memory_region): output_sections}


def section_kinds_from_memory_region(memory_region: str) -> 'tuple[set[SectionKind], str]':
    """
    Get the section kinds requested by the given memory region name.

    Region names can be like RAM_RODATA_TEXT or just RAM; a section kind may
    follow the region name. If no kinds are specified all are assumed.

    In addition to the parsed kinds, the input region minus specifiers for those
    kinds is returned.

    >>> section_kinds_from_memory_region('SRAM2_TEXT')
    ({<SectionKind.TEXT: 'text'>}, 'SRAM2')
    """
    out = set()
    for kind in SectionKind:
        specifier = f"_{kind}"
        if specifier in memory_region:
            out.add(kind)
            memory_region = memory_region.replace(specifier, "")
    if not out:
        # No listed kinds implies all of the kinds
        out = set(SectionKind)
    return (out, memory_region)


def print_linker_sections(list_sections: 'list[OutputSection]'):
    out = ''
    # A section can be collected more than once, e.g. when a source file is
    # listed twice in the relocation input or compiled into several objects.
    for section in sorted(set(list_sections)):
        template = PRINT_TEMPLATE if section.keep else PRINT_TEMPLATE_NOKEEP
        out += template.format(
            obj_file_name=section.obj_file_name, section_name=section.section_name
        )
    return out


def string_create_helper(
    kind: SectionKind,
    memory_type: str,
    full_list_of_sections: 'dict[SectionKind, list[OutputSection]]',
    load_address_in_flash: bool,
    is_copy: bool,
    phdrs: dict[str, str],
    lma: str | None = None,
) -> str:
    linker_string = ''

    if load_address_in_flash:
        if is_copy:
            phdr_template = LOAD_ADDRESS_LOCATION_FLASH
        else:
            phdr_template = LOAD_ADDRESS_LOCATION_FLASH_NOCOPY
    else:
        if kind is SectionKind.NOINIT:
            phdr_template = LOAD_ADDRESS_LOCATION_NOLOAD
        else:
            phdr_template = LOAD_ADDRESS_LOCATION_BSS

    load_address_string = phdr_template.format(
        memory_type, phdr=phdrs.get(memory_type, ''), lma=lma or 'ROMABLE_REGION'
    )

    if full_list_of_sections[kind]:
        # Create a complete list of funcs/ variables that goes in for this
        # memory type
        tmp = print_linker_sections(full_list_of_sections[kind])
        if region_is_default_ram(memory_type) and kind in (
            SectionKind.DATA,
            SectionKind.BSS,
            SectionKind.NOINIT,
        ):
            linker_string += tmp
        else:
            fields = {
                "mem": memory_type.lower(),
                "mem_upper": memory_type.upper(),
                "kind": kind.value,
                "kind_name": kind,
                "linker_sections": tmp,
                "load_address": load_address_string,
                "options": "(NOLOAD)" if kind is SectionKind.NOINIT else "",
            }

            if not region_is_default_ram(memory_type) and kind is SectionKind.RODATA:
                linker_string += LINKER_SECTION_SEQ_MPU.format(
                    align_size=mpu_align.get(memory_type, 0),
                    **fields,
                )
            else:
                if region_is_default_ram(memory_type) and kind in (
                    SectionKind.TEXT,
                    SectionKind.LITERAL,
                ):
                    linker_string += LINKER_SECTION_SEQ_MPU.format(align_size=0, **fields)
                else:
                    linker_string += LINKER_SECTION_SEQ.format(**fields)
            if load_address_in_flash:
                linker_string += SECTION_LOAD_MEMORY_SEQ.format(**fields)
    return linker_string


def generate_linker_script(
    linker_file: str,
    sram_data_linker_file: str,
    sram_bss_linker_file: str,
    complete_list_of_sections: dict[MemoryRegion, dict[SectionKind, list[OutputSection]]],
    phdrs: dict[str, str],
    lmas: dict[str, str],
) -> None:
    gen_string = ''
    gen_string_sram_data = ''
    gen_string_sram_bss = ''

    for region_key, full_list_of_sections in sorted(complete_list_of_sections.items()):
        is_copy = bool("|COPY" in region_key)
        memory_type = region_key.split("|", 1)[0]
        lma = lmas.get(memory_type)

        if region_is_default_ram(memory_type) and is_copy:
            gen_string += MPU_RO_REGION_START.format(
                mem=memory_type.lower(), mem_upper=memory_type.upper()
            )

        gen_string += string_create_helper(
            SectionKind.LITERAL,
            memory_type,
            full_list_of_sections,
            True,
            is_copy,
            phdrs,
            lma,
        )
        gen_string += string_create_helper(
            SectionKind.TEXT, memory_type, full_list_of_sections, True, is_copy, phdrs, lma
        )
        gen_string += string_create_helper(
            SectionKind.RODATA, memory_type, full_list_of_sections, True, is_copy, phdrs, lma
        )

        if region_is_default_ram(memory_type) and is_copy:
            gen_string += MPU_RO_REGION_END.format(mem=memory_type.lower())

        data_sections = (
            string_create_helper(
                SectionKind.DATA,
                memory_type,
                full_list_of_sections,
                True,
                True,
                phdrs,
                lma,
            )
            + string_create_helper(
                SectionKind.BSS,
                memory_type,
                full_list_of_sections,
                False,
                True,
                phdrs,
            )
            + string_create_helper(
                SectionKind.NOINIT,
                memory_type,
                full_list_of_sections,
                False,
                False,
                phdrs,
            )
        )

        if region_is_default_ram(memory_type):
            gen_string_sram_data += data_sections
        else:
            gen_string += data_sections

    # finally writing to the linker file
    with open(linker_file, "w") as file_desc:
        file_desc.write(gen_string)

    with open(sram_data_linker_file, "w") as file_desc:
        file_desc.write(gen_string_sram_data)

    with open(sram_bss_linker_file, "w") as file_desc:
        file_desc.write(gen_string_sram_bss)


def generate_memcpy_code(memory_type, full_list_of_sections, code_generation):
    generate_sections, memory_type = section_kinds_from_memory_region(memory_type)

    # Non-BSS sections get copied to the destination memory, except data in
    # main memory which gets copied automatically.
    for kind in (SectionKind.TEXT, SectionKind.RODATA, SectionKind.DATA):
        if region_is_default_ram(memory_type) and kind is SectionKind.DATA:
            continue

        if kind in generate_sections and full_list_of_sections[kind]:
            code_generation["copy_code"] += MEMCPY_TEMPLATE.format(
                mem=memory_type.lower(), kind=kind.value
            )
            code_generation["extern"] += EXTERN_LINKER_VAR_DECLARATION.format(
                mem=memory_type.lower(), kind=kind.value
            )

    # BSS sections in main memory are automatically zeroed; others need to have
    # zeroing code generated.
    if (
        SectionKind.BSS in generate_sections
        and full_list_of_sections[SectionKind.BSS]
        and not region_is_default_ram(memory_type)
    ):
        code_generation["zero_code"] += MEMSET_TEMPLATE.format(mem=memory_type.lower())
        code_generation["extern"] += EXTERN_LINKER_VAR_DECLARATION.format(
            mem=memory_type.lower(), kind=SectionKind.BSS.value
        )

    return code_generation


def dump_header_file(header_file, code_generation):
    code_string = ''
    # create a dummy void function if there is no code to generate for
    # bss/data/text regions

    code_string += code_generation["extern"]
    code_string += DATA_COPY_FUNCTION.format(code_generation["copy_code"] or "\treturn;")
    code_string += BSS_ZEROING_FUNCTION.format(code_generation["zero_code"] or "\treturn;")

    with open(header_file, "w") as header_file_desc:
        header_file_desc.write(SOURCE_CODE_INCLUDES)
        header_file_desc.write(code_string)


def parse_args():
    global args
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
        allow_abbrev=False,
    )
    parser.add_argument(
        "-i",
        "--input_rel_dict",
        required=True,
        type=argparse.FileType('r', encoding='utf-8'),
        help="input file with dict src:memory type(sram2 or ccm or aon etc)",
    )
    parser.add_argument("-o", "--output", required=False, help="Output ld file")
    parser.add_argument("-s", "--output_sram_data", required=False, help="Output sram data ld file")
    parser.add_argument("-b", "--output_sram_bss", required=False, help="Output sram bss ld file")
    parser.add_argument(
        "-c", "--output_code", required=False, help="Output relocation code header file"
    )
    parser.add_argument(
        "-f",
        "--compile-commands-file",
        required=True,
        help="CMake compile commands file (compile_commands.json) used to map "
        "relocated source files to their compiled object files",
    )
    parser.add_argument(
        "-R",
        "--default_ram_region",
        default='SRAM',
        help="Name of default RAM memory region for system",
    )
    parser.add_argument("-v", "--verbose", action="count", default=0, help="Verbose Output")
    args = parser.parse_args()


def canonicalize(base, path):
    # Normalize a possibly-relative path against its build directory and
    # collapse dot directories ('..', '.') so that equivalent paths compare equal.
    if not os.path.isabs(path):
        path = os.path.join(base, path)
    return os.path.normcase(str(Path(path).resolve()))


def build_source_to_obj_map(compile_commands_file):
    # Build a source-file -> object-files map from the CMake compilation
    # database (compile_commands.json). A source file compiled by several
    # targets has one entry per target; all of its objects are kept.
    obj_pattern = re.compile(r'-o\s+(\S+)')
    mapping = defaultdict(list)

    with open(compile_commands_file, encoding='utf-8') as file_desc:
        commands = json.load(file_desc)

    for entry in commands:
        directory = entry.get('directory', '')
        src = entry.get('file')

        # "output" field is optional and may not exist for all CMake versions:
        # Use it when available otherwise fallback to deduce the object file based
        # on the "-o <obj>" token of the recorded compile command.
        obj = entry.get('output')
        if not obj:
            command = entry.get('command', '')
            match = obj_pattern.search(command)
            obj = match.group(1) if match else None

        if not (src and obj):
            continue

        obj_abs = canonicalize(directory, obj)
        # Make sure the object file exists
        if os.path.exists(obj_abs):
            objs = mapping[canonicalize(directory, src)]
            if obj_abs not in objs:
                objs.append(obj_abs)

    return mapping


# return the absolute paths of the object files built from a source file.
def get_obj_filenames(src_to_obj, filename):
    # Look up the object files using the source -> objects map derived from
    # the CMake compilation database.
    # Returns an empty list when the source is not present in the database
    # (e.g. not compiled).
    #
    # Assume that the source path is always absolute. We therefore only need to collapse
    # any dot directory ('..'/'.') components so equivalent paths (between object
    # and source files) compare equal
    resolved = os.path.normcase(str(Path(filename).resolve()))
    return src_to_obj.get(resolved, [])


# Extracts all possible components for the input string:
# <mem_region>[\ :program_header]:<flag_1>[;<flag_2>...]:<file_1>[;<file_2>...][,filter]
# Returns a 5-tuple with them: (mem_region, program_header, flags, files, filter)
# If no `program_header` is defined, returns an empty string
# `LMA=<region>` is optional in flags. XIP copies default to ROMABLE_REGION
# if no directive for the destination specifies an LMA.
# If no `filter` is defined, returns an empty string
def parse_input_string(line):
    # Be careful when splitting by : to avoid breaking absolute paths on Windows
    mem_region, rest = line.split(':', 1)

    phdr = ''
    if mem_region.endswith(' '):
        mem_region = mem_region.rstrip()
        phdr, rest = rest.split(':', 1)

    flag_list, rest = rest.split(':', 1)
    flag_list = flag_list.split(';')

    # Split file list by semicolons, in part to support generator expressions
    file_list, symbol_filter = rest.split(',', 1)
    file_list = file_list.split(';')

    return mem_region, phdr, flag_list, file_list, symbol_filter


# Create a dict with key as memory type and (files, symbol_filter) tuple
# as a list of values.
def create_dict_wrt_mem() -> dict[str, list[tuple[str, str]]]:
    rel_dict: dict[str, list[tuple[str, str]]] = {}

    input_rel_dict = args.input_rel_dict.read().splitlines()
    if not input_rel_dict:
        sys.exit("Disable CONFIG_CODE_DATA_RELOCATION if no file needs relocation")

    for line in input_rel_dict:
        if ':' not in line:
            continue

        mem_region, phdr, flag_list, file_list, symbol_filter = parse_input_string(line)

        file_name_list = []
        for file_name in file_list:
            if glob.escape(file_name) != file_name:
                sys.exit(
                    f"Error: '{file_name}' looks like a pattern. Patterns are no longer "
                    "expanded by gen_relocate_app.py; expand them in CMake with "
                    "file(GLOB ...) and pass the resulting file names to "
                    "zephyr_code_relocate(FILES ...)."
                )
            if not os.path.exists(file_name):
                warnings.warn("File: " + file_name + " Not found", stacklevel=2)
                continue
            file_name_list.append(file_name)
        if len(file_name_list) == 0:
            continue
        if mem_region == '':
            continue
        if args.verbose:
            print("Memory region ", mem_region, " Selected for files:", file_name_list)

        # Apply filter on files
        file_name_filter_list = [(f, symbol_filter) for f in file_name_list]

        mem_region = "|".join((mem_region, phdr, *flag_list))

        if mem_region in rel_dict:
            rel_dict[mem_region].extend(file_name_filter_list)
        else:
            rel_dict[mem_region] = file_name_filter_list

    return rel_dict


def main():
    global mpu_align
    mpu_align = {}
    parse_args()
    # Deterministic source -> object mapping from the CMake compilation
    # database. This is the sole mechanism used to locate object files.
    src_to_obj = build_source_to_obj_map(args.compile_commands_file)

    linker_file = args.output
    sram_data_linker_file = args.output_sram_data
    sram_bss_linker_file = args.output_sram_bss
    rel_dict = create_dict_wrt_mem()
    phdrs: dict[str, str] = {}
    lmas: dict[str, str] = {}
    complete_list_of_sections: dict[MemoryRegion, dict[SectionKind, list[OutputSection]]] = (
        defaultdict(lambda: defaultdict(list))
    )

    # Create/or truncate file contents if it already exists
    # raw = open(linker_file, "w")

    # for each memory_type, create text/rodata/data/bss sections for all obj files
    for memory_type, files in rel_dict.items():
        full_list_of_sections: dict[SectionKind, list[OutputSection]] = defaultdict(list)

        for filename, symbol_filter in files:
            obj_filenames = get_obj_filenames(src_to_obj, filename)
            # the obj file wasn't found. Probably not compiled.
            if not obj_filenames:
                continue

            if args.verbose and len(obj_filenames) > 1:
                print("Source", filename, "compiled into several objects:", obj_filenames)

            for obj_filename in obj_filenames:
                file_sections = find_sections(obj_filename, symbol_filter)
                # Merge sections from file into collection of sections for all files
                for category, sections in file_sections.items():
                    full_list_of_sections[category].extend(sections)

        # cleanup and attach the sections to the memory type after cleanup.
        sections_by_category = assign_to_correct_mem_region(
            memory_type, full_list_of_sections, phdrs, lmas
        )
        for region, section_category_map in sections_by_category.items():
            for category, sections in section_category_map.items():
                complete_list_of_sections[region][category].extend(sections)

    generate_linker_script(
        linker_file,
        sram_data_linker_file,
        sram_bss_linker_file,
        complete_list_of_sections,
        phdrs,
        lmas,
    )

    code_generation = {"copy_code": '', "zero_code": '', "extern": ''}
    for mem_type, list_of_sections in sorted(complete_list_of_sections.items()):
        if "|COPY" in mem_type:
            mem_type = mem_type.split("|", 1)[0]
            code_generation = generate_memcpy_code(mem_type, list_of_sections, code_generation)

    dump_header_file(args.output_code, code_generation)


if __name__ == '__main__':
    main()
