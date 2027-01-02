if(LINKER STREQUAL "armlink")
  set(ram_end_lma RAM_REGION)
else()
  set(ram_end_lma RAM)
endif()
zephyr_linker_section(NAME .last_ram_section VMA RAM LMA ${ram_end_lma} TYPE BSS)
zephyr_linker_section_configure(
  SECTION .last_ram_section
  INPUT ""
  SYMBOLS _end z_mapped_end
  KEEP
  )
