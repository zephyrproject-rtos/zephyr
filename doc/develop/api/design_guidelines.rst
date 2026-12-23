.. _design_guidelines:

API Design Guidelines
#####################

Zephyr development and evolution is a group effort, and to simplify
maintenance and enhancements there are some general policies that should
be followed when developing a new capability or interface.

All public API must be documented using Doxygen. See :ref:`doxygen_style` for details.

Using Callbacks
***************

Many APIs involve passing a callback as a parameter or as a member of a
configuration structure.  The following policies should be followed when
specifying the signature of a callback:

* The first parameter should be a pointer to the object most closely
  associated with the callback.  In the case of device drivers this
  would be ``const struct device *dev``.  For library functions it may be a
  pointer to another object that was referenced when the callback was
  provided.

* The next parameter(s) should be additional information specific to the
  callback invocation, such as a channel identifier, new status value,
  and/or a message pointer followed by the message length.

* The final parameter should be a ``void *user_data`` pointer carrying
  context that allows a shared callback function to locate additional
  material necessary to process the callback.

An exception to providing ``user_data`` as the last parameter may be
allowed when the callback itself was provided through a structure that
will be embedded in another structure.  An example of such a case is
:c:struct:`gpio_callback`, normally defined within a data structure
specific to the code that also defines the callback function.  In those
cases further context can accessed by the callback indirectly by
:c:macro:`CONTAINER_OF`.

Examples
========

* The requirements of :c:type:`k_timer_expiry_t` invoked when a system
  timer alarm fires are satisfied by::

    void handle_timeout(struct k_timer *timer)
    { ... }

  The assumption here, as with :c:struct:`gpio_callback`, is that the
  timer is embedded in a structure reachable from
  :c:macro:`CONTAINER_OF` that can provide additional context to the
  callback.

* The requirements of :c:type:`counter_alarm_callback_t` invoked when a
  counter device alarm fires are satisfied by::

    void handle_alarm(const struct device *dev,
                      uint8_t chan_id,
		      uint32_t ticks,
		      void *user_data)
    { ... }

  This provides more complete useful information, including which
  counter channel timed-out and the counter value at which the timeout
  occurred, as well as user context which may or may not be the
  :c:struct:`counter_alarm_cfg` used to register the callback, depending
  on user needs.

Conditional Data and APIs
*************************

APIs and libraries may provide features that are expensive in RAM or
code size but are optional in the sense that some applications can be
implemented without them.  Examples of such feature include
:kconfig:option:`capturing a timestamp <CONFIG_CAN_RX_TIMESTAMP>` or
:kconfig:option:`providing an alternative interface <CONFIG_SPI_ASYNC>`.  The
developer in coordination with the community must determine whether
enabling the features is to be controllable through a Kconfig option.

In the case where a feature is determined to be optional the following
practices should be followed.

* Any data that is accessed only when the feature is enabled should be
  conditionally included via ``#ifdef CONFIG_MYFEATURE`` in the
  structure or union declaration.  This reduces memory use for
  applications that don't need the capability.
* Function declarations that are available only when the option is
  enabled should be provided unconditionally.  Add a note in the
  description that the function is available only when the specified
  feature is enabled, referencing the required Kconfig symbol by name.
  In the cases where the function is used but not enabled the definition
  of the function shall be excluded from compilation, so references to
  the unsupported API will result in a link-time error.
* Where code specific to the feature is isolated in a source file that
  has no other content that file should be conditionally included in
  ``CMakeLists.txt``::

    zephyr_sources_ifdef(CONFIG_MYFEATURE foo_funcs.c)
* Where code specific to the feature is part of a source file that has
  other content the feature-specific code should be conditionally
  processed using ``#ifdef CONFIG_MYFEATURE``.

See :ref:`doxygen_conditional_code` for details on
how to ensure conditional code is visible to Doxygen and included in the
public API documentation.

Subsystem Namespaces
********************

A subsystem can define its own naming conventions for symbols as long as the
scheme does not collide with Zephyr naming conventions (see
:ref:`naming_conventions`). The naming convention should include a namespace
prefix (for example, ``bt_`` for Bluetooth LE, or ``net_`` for networking) to
limit possible collisions with symbols defined by an application.

.. _api_return_codes:

Return Codes
************

Zephyr uses the standard error codes in ``errno.h`` for all APIs. As a general
rule, ``0`` indicates success, and a negative ``errno.h`` code indicates an
error condition.

Implementations of an API, for example an API for accessing a peripheral might
implement only a subset of the functions that is required for minimal operation.
A distinction is needed between APIs that are not supported and those that are
not implemented or optional:

- APIs that are supported but not implemented shall return ``-ENOSYS``.

- Optional APIs that are not supported by the hardware should be implemented and
  the return code in this case shall be ``-ENOTSUP``.

- When an API is implemented, but the particular combination of options
  requested in the call cannot be satisfied by the implementation the call shall
  return ``-ENOTSUP``. (For example, a request for a level-triggered GPIO interrupt on
  hardware that supports only edge-triggered interrupts)

The error codes of a function are part of the API. The API documentation lists every error code
a function returns together with the condition that produces it (see
:ref:`doxygen_return_values`), and this list is binding for all implementations of the API.

An API that follows the rules below is marked with ``@retval_complete`` in its documentation (see
:ref:`doxygen_retval_complete`). A new API follows them from the start. An existing API is marked
once its implementations have been brought in line; until then, do not assume that the error
codes it documents are complete.

- An implementation, for example a driver of a driver class or a backend of a subsystem, returns
  only the documented codes, each for the documented condition. This lets an application handle an
  error in the same way with every implementation.

- An error code received from a lower layer is translated to the code the API defines for that
  condition instead of being passed through unchanged. For example, a sensor driver does not return
  the error code of a failed bus transfer as is, but the code the sensor API documents for a
  communication failure. Log the original code where it is translated, so that it remains available
  for debugging.

- An API defines a small set of error codes with a meaning that is the same for all its functions,
  and uses ``-EIO`` for failures of the hardware or of the layers below that the caller cannot
  tell apart.

- An error code is added to the API documentation before an implementation starts to return it.

A function may forward error codes that the API cannot enumerate only when they come from code
the API does not own, such as a callback provided by the application. The documentation of the
function then names that source.
