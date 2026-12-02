:orphan:

LitePCIe endpoint controller
############################

The ``litex,pcie-epc`` driver implements the LitePCIe EPC CSR interface v2.
It requires the Tang Mega 138K Pro target's ``--with-pcie-epc`` option;
``--with-pcie`` exposes a different CSR and DMA interface. A bitstream with
the CSR interface v1 is not supported.

The controller supports one function and one 32-bit, non-prefetchable BAR0
of 1 MiB. A physically contiguous BAR buffer of that size is accessed by the
controller as a bus master; it must be uncached, or the application must
maintain cache coherence with host accesses. The function can instead
service the host accesses itself with :c:func:`pcie_epc_bar_access_enable`
and a BAR without a buffer. If the devicetree node has an interrupt, the
controller notifies the function of pending accesses. Otherwise, the
function polls for them. Configure the BAR before starting the controller
and stop the controller before changing or releasing the buffer.

:kconfig:option:`CONFIG_PCIE_EPC_LITEPCIE_DMA_HEAP_SIZE` gives the controller a
heap the functions allocate BAR buffers and transfer buffers from; it is
empty by default.

The outbound window lets the function access the memory of the host. It is
made of slots, 32 slots of 64 KiB by default, each mapped on a host bus
address aligned on 4 KiB. :c:func:`pcie_epc_mem_alloc_addr` allocates slots
and :c:func:`pcie_epc_map_addr` maps them. An access to the window is one
Memory Read or Write Request of one Dword; a write carries the byte enables
of the access. An access to a slot that is not mapped, or one the host does
not complete, reads all ones.

:c:func:`pcie_epc_raise_irq` sends an MSI. The hard IP does not report
whether the host has enabled MSI, and it has no INTx.

The configuration header and capabilities are fixed in the Gowin IP: vendor
0x22c2, device 0x1100, class 0x058000. The driver accepts the header an
endpoint function writes without programming it, and cannot add
capabilities. Link notifications are not implemented. The standard endpoint
test function cannot bind to this controller yet.

For the DDR AE350 build with SPI flash, JTAG and UART2, the devicetree node is::

   / {
       pcie_epc: pcie-epc@e8003000 {
           compatible = "litex,pcie-epc";
           reg = <0xe8003000 0x4c>, <0xe9000000 0x200000>;
           bar0-size = <0x100000>;
           max-functions = <1>;
       };
   };

Enable ``CONFIG_PCIE_ENDPOINT`` and ``CONFIG_PCIE_EPC``. Verify the addresses
against ``csr.csv`` for each bitstream, since other peripherals can change CSR
allocation. The second ``reg`` entry is the ``pcie_outbound`` memory region.
With an ``interrupts`` property, the controller notifies the function of each
host access to a BAR it services; without it the function polls. The
interrupt is the ``pcie_epc_interrupt`` user interrupt of the AE350, as a
source of its PLIC.

The CSR block starts with the control, BAR0 CPU base, BAR0 size and link
status words. Control bit 0 releases the PHY and endpoint reset; bit 1 enables
inbound bus transactions; bit 2 hands them to the function. The bits reset to
zero. The controller takes the BAR0 CPU base while bit 1 is clear. It
terminates the host requests to a disabled BAR: writes are dropped and reads
return all ones. The LitePCIe ``LitePCIeEPC`` module documents the other
words.

With the installed Gowin EDA available through ``GOWIN_HOME``,
``--with-pcie-epc`` generates the SERDES configuration from the matching
``.ipc`` and installed Gowin templates, then supplies it through ``set_csr``.
A pre-generated file can be selected with ``--pcie-csr``. A re-generated IP
can be selected with ``--pcie-phy-path``; ``--pcie-clk-freq`` must match its
TLP interface frequency.

The sample at ``samples/drivers/litepcie_epc`` demonstrates binding a shared
BAR function to the controller and includes a Linux host checker.
