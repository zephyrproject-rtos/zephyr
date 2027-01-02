.. _toolchain_iar_arm:

IAR Arm Toolchain
#################

The IAR Arm Toolchain can be used as an alternative to the default Zephyr SDK toolchain for building Zephyr applications targeting Arm architectures.

Installation
************

#. Install `IAR Arm Toolchain`_ v9.70.1 or newer:

   - IAR Embedded Workbench for Arm, or
   - IAR Build Tools for Arm

   .. note:: If required by your toolchain version, make sure you have `downloaded`_ and `installed`_ the latest version of the IAR License Management Tools.

#. Install the :ref:`Zephyr SDK <toolchain_zephyr_sdk>`.

   .. tip:: You do not need the full multi-architecture Zephyr SDK. Install only the ARM toolchain with:

            .. code-block:: console

                west sdk install --gnu-toolchains arm-zephyr-eabi

            or, when using the interactive installer / setup script, select only the ``arm-zephyr-eabi`` toolchain.
            This saves several gigabytes of disk space.

#. :ref:`Set these environment variables <env_vars>`:

   - Set :envvar:`ZEPHYR_TOOLCHAIN_VARIANT` to ``iar``.
   - Set :envvar:`IAR_TOOLCHAIN_PATH` to the IAR toolchain installation directory (the ``arm`` subdirectory).

#. To check that you have set these variables correctly in your current environment,
   follow these example shell sessions (the :envvar:`IAR_TOOLCHAIN_PATH` values may be different on your system):

   .. tabs::

      .. group-tab:: Ubuntu

         .. code-block:: bash

            echo $ZEPHYR_TOOLCHAIN_VARIANT
            iar
            echo $IAR_TOOLCHAIN_PATH
            /opt/iar/cxarm/arm

      .. group-tab:: Windows

         .. code-block:: bat

            > echo %ZEPHYR_TOOLCHAIN_VARIANT%
            iar
            > echo %IAR_TOOLCHAIN_PATH%
            C:\iar\cxarm-<version>\arm

.. note:: The IAR toolchain uses ``ilink``, which is incompatible with Zephyr’s standard GNU ld linker-script template.
          Linking therefore relies on Zephyr’s CMAKE_LINKER_GENERATOR and may require additional configuration or custom linker scripts for some boards or features.

.. note:: Only Zephyr’s ``minimal libc`` is supported.
          C++ is not currently supported.

.. note:: Trusted Firmware (TF-M) is not currently supported.

.. note:: Some Zephyr subsystems and modules contain C or assembly that relies on GNU compiler/assembler intrinsics or extensions.
          These parts may fail to build or run correctly until they are updated for the IAR toolchain.

.. note:: Assembly files – All ``.S`` files are assembled with the GNU Assembler (``arm-zephyr-eabi-as``) from the Zephyr SDK rather than the IAR Assembler.
          This is by design and normally transparent to the user.

Local ISR table generation
**************************

:kconfig:option:`CONFIG_ISR_TABLES_LOCAL_DECLARATION` can be enabled explicitly.
This toolchain retains the legacy default. Metadata headers and registration records use
``__no_alloc`` storage and nonloaded linker placement. These records may remain in the
ELF for build-time analysis, but must not be allocated or overlap a load segment.
The final ELF checker verifies those constraints independently of the generated tables.

.. _IAR Arm Toolchain: https://www.qt.io/development/iar-embedded-tools/mcu-architectures/arm

.. _downloaded: https://links.iar.com/lmsc-tools

.. _installed: https://docs.iar.com/lmsc/en/installation.html

.. _toolchain_env_var:
