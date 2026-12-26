# Copyright (c) 2026 Dhruv Menon <dhruvmenon1104@gmail.com>
# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.28.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(llext_auth_test)

if(CONFIG_TEST_FLOOR_FAULTS)
  target_sources(app PRIVATE src/floor_faults.c src/its_store.c)
else()
  target_sources(app PRIVATE src/main.c src/its_store.c)
endif()
target_include_directories(app PRIVATE ${ZEPHYR_BASE}/subsys/llext/auth)

set(gen_dir ${ZEPHYR_BINARY_DIR}/include/generated)
set(ext_dir ${PROJECT_BINARY_DIR}/llext)
set(imgtool ${ZEPHYR_MCUBOOT_MODULE_DIR}/scripts/imgtool.py)

foreach(ext_name answer printer provider consumer)
  add_llext_target(${ext_name}_ext
    OUTPUT  ${ext_dir}/${ext_name}.llext
    SOURCES ${PROJECT_SOURCE_DIR}/src/${ext_name}_ext.c
  )
endforeach()
generate_inc_file_for_target(app ${ext_dir}/answer.llext ${gen_dir}/answer_elf.inc)

# An assembler resolves an absolute symbol itself, so patch one in after the build
add_llext_target(abs_raw_ext
  OUTPUT  ${ext_dir}/abs_raw.llext
  SOURCES ${PROJECT_SOURCE_DIR}/src/abs_ext.c
)
add_custom_command(
  OUTPUT ${ext_dir}/abs.llext
  COMMAND ${PYTHON_EXECUTABLE} ${PROJECT_SOURCE_DIR}/abs_sym.py abs_value 0x1234
    ${ext_dir}/abs_raw.llext ${ext_dir}/abs.llext
  DEPENDS abs_raw_ext ${ext_dir}/abs_raw.llext ${PROJECT_SOURCE_DIR}/abs_sym.py
)
add_custom_target(abs_ext DEPENDS ${ext_dir}/abs.llext)

# Sign <ext> with keys/<key>.pem into <img>.inc, passing ARGN to imgtool
function(sign_ext img ext key)
  set(out ${ext_dir}/${img}.bin)
  add_custom_command(
    OUTPUT ${out}
    COMMAND ${PYTHON_EXECUTABLE} ${imgtool} sign
      --key ${PROJECT_SOURCE_DIR}/keys/${key}.pem
      --header-size 0x20 --pad-header --slot-size 0x100000 --version 1.0.0 --non-bootable
      ${ARGN}
      ${ext_dir}/${ext}.llext ${out}
    DEPENDS ${ext}_ext ${ext_dir}/${ext}.llext ${PROJECT_SOURCE_DIR}/keys/${key}.pem
  )
  generate_inc_file_for_target(app ${out} ${gen_dir}/${img}.inc)
endfunction()

set(abi_1_0 --custom-tlv 0x00a0 0x01000000)
set(vendor_id --vid vendor.example)

sign_ext(answer_ok answer vendor --security-counter 3 ${vendor_id} --cid answer ${abi_1_0})
sign_ext(answer_v4 answer vendor --security-counter 4 ${vendor_id} --cid answer ${abi_1_0})
sign_ext(answer_unknown answer unknown --security-counter 3 ${vendor_id} --cid answer ${abi_1_0})
sign_ext(answer_ns answer vendor --security-counter 3 --vid other.example --cid answer ${abi_1_0})
sign_ext(answer_low answer vendor --security-counter 1 ${vendor_id} --cid answer ${abi_1_0})
sign_ext(answer_noabi answer vendor --security-counter 3 ${vendor_id} --cid answer)
sign_ext(answer_abi2 answer vendor --security-counter 3 ${vendor_id} --cid answer
  --custom-tlv 0x00a0 0x02000000
)
sign_ext(answer_minor answer vendor --security-counter 3 ${vendor_id} --cid answer
  --custom-tlv 0x00a0 0x01000100
)
sign_ext(answer_rsv answer vendor --security-counter 3 ${vendor_id} --cid answer ${abi_1_0}
  --custom-tlv 0x00b0 0x00
)
sign_ext(answer_restricted answer restricted --security-counter 3 --vid restricted.example
  --cid answer ${abi_1_0}
)
sign_ext(pinned_ok answer vendor --security-counter 3 ${vendor_id} --cid pinned ${abi_1_0})
sign_ext(ratchet_3 answer vendor --security-counter 3 ${vendor_id} --cid ratchet ${abi_1_0})
sign_ext(ratchet_5 answer vendor --security-counter 5 ${vendor_id} --cid ratchet ${abi_1_0})
sign_ext(printer_vendor printer vendor --security-counter 3 ${vendor_id} --cid printer ${abi_1_0})
sign_ext(printer_partner printer partner --security-counter 3 --vid partner.example
  --cid printer ${abi_1_0}
)
sign_ext(provider_a provider vendor --security-counter 3 ${vendor_id} --cid provider_a ${abi_1_0})
sign_ext(provider_b provider vendor --security-counter 3 ${vendor_id} --cid provider_b ${abi_1_0})
sign_ext(provider_partner provider partner --security-counter 3 --vid partner.example
  --cid provider ${abi_1_0}
)
sign_ext(consumer_ok consumer vendor --security-counter 3 ${vendor_id} --cid consumer ${abi_1_0})
sign_ext(provider_unknown provider unknown --security-counter 3 ${vendor_id} --cid provider_u
  ${abi_1_0}
)
sign_ext(abs_ok abs vendor --security-counter 3 ${vendor_id} --cid abs ${abi_1_0})
sign_ext(answer_rsa answer rsa --security-counter 3 --vid rsa.example --cid answer ${abi_1_0})
# Identity of the floor slot that main.c preloads
sign_ext(floored_3 answer vendor --security-counter 3 ${vendor_id}
  --cid 00112233445566778899aabbccddeeff ${abi_1_0}
)
