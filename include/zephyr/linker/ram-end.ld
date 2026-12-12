/* Please keep in sync with cmake/linker_script/common/ram-end.cmake */

/* Added after the very last allocation that might land in RAM to define the various
 * end-of-used-memory symbols
 */

    SECTION_PROLOGUE(.last_ram_section, (NOLOAD),)
    {
#ifdef LAST_RAM_ALIGN
	LAST_RAM_ALIGN
#endif
	_image_ram_end = .;
	_image_ram_size = _image_ram_end - _image_ram_start;
	_end = .; /* end of image */
	z_mapped_end = .;
    } GROUP_NOLOAD_LINK_IN(RAMABLE_REGION, ROMABLE_REGION)

#ifdef CONFIG_MMU
    ASSERT((z_mapped_end - z_mapped_start + CONFIG_KERNEL_VM_OFFSET) <= CONFIG_KERNEL_VM_SIZE,
	"Kernel image does not fit in the kernel's virtual address space, \
	increase CONFIG_KERNEL_VM_SIZE")
#endif
