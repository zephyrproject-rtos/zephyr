:orphan:

.. espressif-openocd-debugging

OpenOCD Debugging
=================

Espressif chips require a custom OpenOCD build with ESP32-specific patches. It is
published as the `openocd-esp32`_ Python package, which ``west packages pip --install``
installs together with Zephyr's other Python dependencies (see :ref:`gs_python_deps`).
The build selects it automatically, so ``west debug`` uses it without extra options.

For detailed JTAG setup instructions, see `JTAG debugging for ESP32`_.

Host Setup
----------

On Linux, OpenOCD needs the ``libusb-1.0`` library and udev rules that give your user
access to the debug adapter. Set them up once:

#. Install ``libusb-1.0``. For example, on Ubuntu:

   .. code-block:: console

      sudo apt install libusb-1.0-0

   Without it, OpenOCD stops with ``error while loading shared libraries: libusb-1.0.so.0``.

#. Install the udev rules shipped with the ``openocd-esp32`` package, with the Python
   virtual environment active, then unplug and plug in the board:

   .. code-block:: console

      sudo cp "$(python3 -c 'import openocd_esp32, pathlib; print(pathlib.Path(openocd_esp32.__file__).parent)')/share/openocd/contrib/60-openocd.rules" /etc/udev/rules.d/
      sudo udevadm control --reload

   Without them, OpenOCD reports ``LIBUSB_ERROR_ACCESS``. The rules grant access to the
   ``plugdev`` group and to the user logged in locally. See :ref:`setting-udev-rules` for
   details.

Zephyr Thread Awareness
-----------------------

OpenOCD supports Zephyr RTOS thread awareness, allowing GDB to:

- List all threads with ``info threads``
- Display thread names, priorities, and states
- Switch between thread contexts
- Show backtraces for any thread

**Requirements:**

- `OpenOCD ESP32 v0.12.0-esp32-20251215`_ or later, which the ``openocd-esp32`` package
  provides
- Build with ``CONFIG_DEBUG_THREAD_INFO=y``

**Example:**

``west debug`` does not load the application, so flash it first:

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: <board>
   :goals: build flash debug
   :gen-args: -DCONFIG_DEBUG_THREAD_INFO=y

Using a Custom OpenOCD
----------------------

To use another OpenOCD build, such as one downloaded from `OpenOCD for ESP32`_, give its
path when building. It replaces the ``openocd-esp32`` package, and OpenOCD uses its own
scripts:

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: <board>
   :goals: build flash debug
   :gen-args: -DOPENOCD=/path/to/openocd/bin/openocd

If that OpenOCD does not find its scripts, also pass
``-DOPENOCD_DEFAULT_PATH=/path/to/openocd/share/openocd/scripts``. Setting either option
turns off the ``openocd-esp32`` package, so its OpenOCD never runs with scripts from
another release. Without sysbuild, the build can't tell ``-DOPENOCD`` apart from the
OpenOCD it finds by itself, such as the Zephyr SDK one, so giving that same path still
selects the package.

.. _`openocd-esp32`: https://pypi.org/project/openocd-esp32/
.. _`OpenOCD for ESP32`: https://github.com/espressif/openocd-esp32/releases
.. _`OpenOCD ESP32 v0.12.0-esp32-20251215`: https://github.com/espressif/openocd-esp32/releases/tag/v0.12.0-esp32-20251215
.. _`JTAG debugging for ESP32`: https://docs.espressif.com/projects/esp-idf/en/latest/esp32/api-guides/jtag-debugging/index.html
