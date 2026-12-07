.. _test_hardware_setup:

Tests that need hardware
########################

Many driver tests only make sense on a board that is wired for them: two pins
connected to each other, a sensor on a bus, a loopback cable between two
peripherals. This page describes how such a test states what it needs, how a
board provides it, and what is kept out of the test. It is the model the
in-tree driver tests are moving to; :zephyr_file:`tests/drivers/gpio/gpio_basic_api`
is the reference example.

Roles
*****

The **test** states what it needs once, as a devicetree binding, and reads
everything it needs to know about the board from the node a board provides.
The test does not know which boards exist.

The **board** provides that node, with the pins or devices it has wired, in a
file named after the board inside the test. Which boards are wired is visible
only there, as data.

The **fixture**, named in :file:`tests.yaml` and in the hardware map
(:ref:`twister_fixtures`), is the statement that the wiring the node describes
is actually in place on a given board in a lab. Twister runs the test only on
boards whose map lists the fixture.

The test's binding
******************

A test that needs wiring defines a binding under its own :file:`dts/bindings/`
with a compatible of the form ``test-<name>``, for example
``test-gpio-basic-api``. The binding is the complete list of what the test
needs from a board:

* the resources to use, as phandles and phandle arrays (``out-gpios``,
  ``io-channels``, a bus phandle);
* the limits of the wiring that change what the test checks, as properties
  with a default that means "no limit" (``settle-time-ms``,
  ``skip-pull-test``, a tolerance, a maximum frequency).

A limit a board hits that the binding cannot express is a missing property of
the binding, not a reason for a board-specific Kconfig fragment or a scenario.
The binding's description says how the node is wired and names the fixture.

In the sources the node is the only source of board knowledge:

.. code-block:: c

   #define TEST_NODE DT_INST(0, test_gpio_basic_api)

   #if !DT_NODE_HAS_STATUS_OKAY(TEST_NODE)
   #error "No test-gpio-basic-api node: the board does not describe its GPIO loopback"
   #endif

   #define SETTLE_TIME_MS DT_PROP(TEST_NODE, settle_time_ms)

Code that checks ``CONFIG_BOARD_*`` or ``CONFIG_SOC_*`` to adapt to a board
is a sign that a property is missing. The exception is a simulated platform
that has to connect the wire in software (the emulated GPIO driver, BabbleSim
pin shorts); that code goes in a source file of its own, built only for that
platform, and is the only place such symbols appear.

The board's file
****************

A board is enrolled by one file, :file:`boards/<board>.overlay`, where
``<board>`` is the board target with ``/`` replaced by ``_``
(``nrf5340dk_nrf5340_cpuapp.overlay``). When the same pins hold for every
board of a SoC, :file:`socs/<soc>.overlay` enrolls them all. The build picks
these files up by name (:ref:`application-configuration-directory`), so nothing in
:file:`tests.yaml` refers to them.

The file contains the test node and whatever the node depends on, such as
enabling the GPIO or interrupt controller the pins belong to:

.. code-block:: devicetree

   / {
           resources {
                   compatible = "test-gpio-basic-api";
                   out-gpios = <&gpio1 10 0>;
                   in-gpios = <&gpio1 11 0>;
           };
   };

   &gpiote20 {
           status = "okay";
   };

Boards wired the same way on a standard header need no file each: a scenario
stacks the header's pin pair on every board that has the header and no node of
its own (see below).

A :file:`boards/<board>.conf` fragment is only for a Kconfig option the board
needs to build or run the test at all (an interrupt mode its driver cannot
use, a larger console buffer). It never carries test behavior: a test does not
define Kconfig options for boards to set.

Scenarios
*********

The scenarios in :file:`tests.yaml` vary the software under test, not the
boards. A test with wiring has:

* one scenario that runs on the board's own wiring and carries the fixture in
  ``common``;
* a scenario per configuration of the code under test worth covering: a
  Kconfig axis (``extra_configs``), or a driver mode set in devicetree, applied
  as an overlay stacked on the board's with
  ``extra_args: EXTRA_DTC_OVERLAY_FILE=<file>``. Such a scenario is scoped by a
  ``filter`` on the driver that has the feature, or, until a driver exposes
  the capability in Kconfig or devicetree, by ``platform_allow`` naming the
  boards whose driver has it;
* a scenario per additional pin pair or device of a board that the test can
  also run on, with its own fixture, when the board offers more than one
  wiring. Its overlay replaces the board's (``extra_dtc_overlay_files``), so it
  describes the whole wiring, and the scenario lists the boards the overlay is
  written for.
* a scenario per standard header the test can be wired on (an Arduino R3
  header, for example), for the boards that have the header and no node of
  their own. Its overlay is stacked (``EXTRA_DTC_OVERLAY_FILE``) and holds the
  node for the header's pins, and the filter
  ``dt_compat_enabled_num("<compat>", 1)`` leaves out the boards whose own
  node makes it a second one, so a board's file always wins. The header's
  ``depends_on`` entry (``arduino_gpio``) keeps the overlay off boards without
  the header.

Twister applies ``extra_dtc_overlay_files`` as ``DTC_OVERLAY_FILE``, which
replaces the board's overlay; ``EXTRA_DTC_OVERLAY_FILE`` stacks on it.

Overlays applied by scenarios live at the top of the test directory, named
after the scenario. :file:`boards/` and :file:`socs/` hold only the files the
build picks by board name.

What a scenario does not do:

* enroll boards: no ``platform_allow`` or ``platform_exclude`` to say which
  boards are wired, no ``filter`` on a board's or SoC's Kconfig symbol, and no
  "customized boards" scenario that exists only because some boards have their
  own file;
* override a board: a scenario that chooses pins on a header never replaces
  the file of a board that has one;
* set a board's limits: ``extra_configs`` setting a test Kconfig option for
  the boards of one scenario is the limit of the wiring and belongs in the
  node.

Simulated boards whose wiring is made in software need no fixture. Until a
platform can state which fixtures it provides, they run from a copy of the
scenario with an empty ``harness_config``.

Checklist for a new board
*************************

#. Read the test's binding and its README.
#. Wire the board as the binding describes, and add
   :file:`boards/<board>.overlay` with the node. A board wired on a standard
   header the test has a scenario for needs no file.
#. Set the limit properties the wiring needs; do not touch :file:`tests.yaml`
   or the sources.
#. Add the fixture to the board's hardware map entry.
#. Run the default scenario on the board: ``west twister -p <board>
   --device-testing --hardware-map <map> -T <test>``.
