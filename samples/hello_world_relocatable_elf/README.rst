.. zephyr:code-sample:: hello_world_relocatable_elf
   :name: Hello World (Relocatable ELF)

   Print "Hello World" from a self-relocating PIE image and verify its
   runtime address matches (or differs from) its link-time address.

Overview
********

A variant of the :zephyr:code-sample:`hello_world` sample built as a
self-relocating position-independent executable. After linking, the build
raises the load address (the LMA, or ``PhysAddr`` in ``readelf -l`` output) of
every segment by ``SAMPLE_LOAD_OFFSET`` (``0x1000`` by default). QEMU's ELF
loader places each segment at its LMA, so the image runs away from the address
it was linked for and has to relocate itself.

At runtime the sample prints the address ``main()`` was linked at, derived
from the load offset recorded by the early self-relocation code, and the
address ``main()`` is actually running at. It asserts that the recorded load
offset equals ``SAMPLE_LOAD_OFFSET`` and that a statically initialized pointer
to ``main()`` was relocated to the address ``main()`` runs at, which needs
:kconfig:option:`CONFIG_ASSERT`, enabled in ``prj.conf``. A failed assertion
stops the sample before it prints the "Relocation OK" line that twister looks
for.

When the software ISR table is generated
(:kconfig:option:`CONFIG_GEN_SW_ISR_TABLE`), the sample also checks that every
handler in the table lies in the text region and that both connected and
unconnected entries are present, then prints an "ISR table OK" line. No
interrupt is triggered for this check.

On boards with an APLIC in direct delivery mode
(:kconfig:option:`CONFIG_RISCV_APLIC_DIRECT`), such as
``qemu_riscv32/qemu_virt_riscv32/aia-direct``, the sample also registers an
interrupt with :c:macro:`IRQ_CONNECT`, sets it pending through the APLIC
``setipnum`` register and waits for the handler. The build generates the ISR
table from ``zephyr_pre0.elf``, so the handler only runs with the expected
argument if the table was relocated to the run-time address. On success the
sample prints an "Interrupt OK" line.

Requirements
************

Position-independent executables need an LLVM toolchain: the GNU linker in the
Zephyr SDK does not support ``-pie`` for bare-metal RISC-V targets. Use the
Zephyr SDK LLVM (``ZEPHYR_TOOLCHAIN_VARIANT=zephyr/llvm``) or another LLVM
toolchain with a position-independent C library. The libc must be built with
``-fPIC``, which is why ``prj.conf`` selects the picolibc module instead of the
toolchain's prebuilt libc.

Building and Running
********************

This application can be built and executed on QEMU as follows:

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world_relocatable_elf
   :host-os: unix
   :board: qemu_riscv32
   :gen-args: -DZEPHYR_TOOLCHAIN_VARIANT=zephyr/llvm
   :goals: run
   :compact:

To build for another board, change "qemu_riscv32" above to that board's name.
Pass ``-DSAMPLE_LOAD_OFFSET=<offset>`` to use a different offset, or ``0`` to
run the image at its link address. The offset must be a multiple of 16, the
stack pointer alignment, otherwise the configuration fails.

Sample Output
=============

.. code-block:: console

    *** Booting Zephyr OS build v4.5.0-5380-gc49c0ca32a2c ***
    main() linked at:  0x800004e2
    main() running at: 0x800014e2
    Relocation OK: load offset 0x1000
    ISR table OK: 1036 entries checked, 2 connected

The two addresses differ by ``SAMPLE_LOAD_OFFSET``. The exact addresses and the
number of ISR table entries depend on the toolchain, libc and board.

Exit QEMU by pressing :kbd:`CTRL+A` :kbd:`x`.
