.. _iar_ide:

IAR Embedded Workbench
######################

This guide describes how to set up, build, and debug Zephyr's :zephyr:code-sample:`multi-thread-blinky`
sample in the IAR Embedded Workbench for Arm v10.10.2 or later, a cross-platform IDE on Ubuntu or Windows.

Get the IDE
***********

Download and install IAR Embedded Workbench for Arm. See :ref:`toolchain_iar_arm` for details.

Initialize a new workspace
**************************

These instructions use the multi-thread-blinky sample, but the same steps apply to any Zephyr application
and :ref:`workspace layout <west-workspaces>`.

#. Make sure you have a working Zephyr development environment configured for the IAR Arm Toolchain
   (see :ref:`toolchain_iar_arm`).

#. In your shell, navigate to your Zephyr workspace (typically :file:`zephyrproject` in your home
   directory) and perform an initial build:

   .. code-block:: shell

      west build -b <board> zephyr/samples/basic/threads -p

   .. note:: Make sure that the ``<board>`` meets the :zephyr:code-sample:`multi-thread-blinky`
             requirements, or simply choose a compatible sample.

Create a project
****************

This section describes how to create an Embedded Workbench Project so that you can develop, build and debug
your Zephyr applications directly from the IDE.

#. Launch the IDE:

   .. tabs::

      .. group-tab:: Ubuntu

         .. code-block:: bash

            /opt/iar/ewarmc/common/bin/iaride &

      .. group-tab:: Windows

         .. code-block:: bat

            /iar/ewarmc-10.10.2/common/bin/iaride.exe

#. Click :guilabel:`Create project` on the Welcome screen (:menuselection:`Help --> Welcome`) or
   select :menuselection:`Project --> Add or Create --> Create New Project...` from the main menu.

   .. figure:: img/iar_ew_welcome.webp
      :align: center
      :alt: Welcome to IAR Embedded Workbench

#. Select :guilabel:`Attach to pre-configured CMake directory` and click :guilabel:`OK`.

   .. figure:: img/iar_ew_new_project.webp
      :align: center
      :alt: Create New Project window

#. Browse to the build directory created by west (typically :file:`zephyrproject/build`) and
   click :guilabel:`Open`.

#. Enter a name and a destination for the Embedded Workbench project File (``*.ewp``) and
   click :guilabel:`Save As`.

Build the project
*****************

#. Build the project by selecting :menuselection:`Project --> Make` or press :kbd:`F7`.

#. When prompted, enter a name and destination for the workspace (``*.eww``) and
   click :guilabel:`Save As`.

   .. note:: The build log shows progress, warnings, and errors.

Enable the C-SPY RTOS plugin for Zephyr
***************************************

IAR C-SPY Debugger includes a Zephyr RTOS awareness plugin.

#. Select the project node in the Workspace window.

#. Go to :menuselection:`Project --> Options` or press :kbd:`Alt` + :kbd:`F7`.

#. Under :menuselection:`Debugger --> Plugins`, enable
   the :guilabel:`Zephyr` plugin.

   .. figure:: img/iar_cspy_plugins.webp
      :align: center
      :alt: IAR C-SPY Plugins

The **IAR C-SPY RTOS Awareness** plugin for Zephyr can automatically track and display:

- :ref:`Threads <threads_v2>` — Name, Priority, State, and Stack Usage
- :ref:`Semaphores <semaphores_v2>` — Count and Limit
- :ref:`Mutexes <mutexes_v2>` — Owning thread, Lock count, and
  the owner's original priority

Enable the following options in your application's :file:`samples/basic/threads/prj.conf` (or equivalent, see :ref:`application` for details):

.. code-block:: cfg

   CONFIG_TRACING=y
   CONFIG_TRACING_OBJECT_TRACKING=y
   CONFIG_DEBUG_THREAD_INFO=y
   CONFIG_DEBUG_OPTIMIZATIONS=y

Or if using menuconfig:

- Enable :menuselection:`Subsystems and OS Services --> Tracing Support`
- Under :menuselection:`Subsystems and OS Services --> Tracing Support`, select :guilabel:`Object tracking`
- Under :menuselection:`Subsystems and OS Services --> Debugging Options`, select :guilabel:`Thread awareness support`
- Under :menuselection:`Build and Link Features --> Compiler Options --> Optimization level`, select :guilabel:`Optimize debugging experience`

Then rebuild with :menuselection:`Project --> Rebuild All`.

Configuring the debugger for your board
***************************************

#. Select the project node in the Workspace window.

#. Go to :menuselection:`Project --> Options` or press :kbd:`Alt` + :kbd:`F7`.

#. Under :menuselection:`General --> Target`,
   set "Use Core or Device" to :guilabel:`Device`, and
   "Device" to the corresponding SoC for your board.

#. Under :menuselection:`Debugger --> Setup`, set
   "Driver" to the one matching your debug probe.

   Refer to `Debugger Options`_ for more information.

Start debugging
***************

#. In the :guilabel:`Workspace`, unfold :file:`app/src/main.c` and
   place breakpoints by clicking in the left gutter of the code editor.

#. Make sure your board's debug port is connected to your PC.
   Start a debug session by one of the following methods:

   - click on the :guilabel:`▶` button in the main toolbar, or
   - select :menuselection:`Debug --> Download and Debug`, or
   - press :kbd:`Ctrl` + :kbd:`D`.

   A successful debug session will display the debug toolbar and modify the main menu.

   .. figure:: img/iar_cspy_session.webp
      :align: center
      :alt: IAR C-SPY Debugger session
      :width: 100%

#. Open the plugin views from the main menu:

   - :menuselection:`Zephyr --> Thread List`
   - :menuselection:`Zephyr --> Mutex List`
   - :menuselection:`Zephyr --> Semaphore List`

#. When a breakpoint is hit, or the execution is halted, the plugin lists are updated.

   .. figure:: img/iar_cspy_threads.webp
      :align: center
      :alt: IAR C-SPY RTOS Awareness Plugin for Zephyr
      :width: 100%


Refer to the `IAR C-SPY Debugging Online Documentation`_ for a detailed description of the
debugger capabilities.

.. _Debugger Options: https://docs.iar.com/ewarm/10.1x/en/c-spy-debugging/debugger-options.html

.. _IAR C-SPY Debugging Online Documentation: https://docs.iar.com/ewarm/10.1x/en/c-spy-debugging/preface/contents.html
