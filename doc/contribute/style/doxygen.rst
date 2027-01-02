.. _doxygen_style:

Doxygen Style Guidelines
########################

The Zephyr Project uses `Doxygen`_ to generate API documentation from source code comments. This
guide defines the conventions for documenting Zephyr public APIs consistently.

All the `Doxygen commands`_ are available for use even if they don't explicitly appear in this
document.

.. _Doxygen: https://www.doxygen.nl/
.. _Doxygen commands: https://www.doxygen.nl/manual/commands.html

To build and preview Zephyr's Doxygen documentation locally, refer to :ref:`zephyr_doc`.

General Rules
*************

All :term:`public header files and their public API symbols <public API>` (functions, structs,
enums, unions, typedefs, macros, and global variables):

- Must be fully documented (see :ref:`doxygen_internals` for exceptions)
- Must belong to at least one Doxygen group (see :ref:`doxygen_groups`)

You must use the following syntax when documenting public APIs:

- Use ``/**`` to start a block comment and ``*/`` to end it.
- Use ``/**<`` for trailing comments on the same line as a symbol.
- Use ``@`` (not ``\``) for Doxygen commands (e.g., ``@param`` not ``\param``).
- The ``@brief`` command is optional. If not used, the first sentence (ending with a period) is
  treated as the brief description.

Constructs meant only for internal use must be hidden from the public documentation, as described
in :ref:`doxygen_internals`.

What to document
================

For any API element that accepts, returns, or stores a value (function parameters, return values,
struct/union members, enum values, typedefs, and macros), their documentation must describe the
following items when applicable:

Semantics
  What this element represents and how callers/users should interpret it. Don't restate the
  identifier or the C type.

  Example:

  - Avoid: ``@param timeout Timeout value in ms.``
  - Prefer: ``@param timeout Maximum time to wait before returning, in milliseconds.``

Valid values
  What values are accepted, and how they are interpreted. Specify one or more of the following:

  - Range: minimum/maximum values (for example, the type is ``uint8_t`` but only 0–100 are valid).
  - Discrete set: permitted values, when only a subset is allowed.
  - Enum: whether the value must be a valid member of a given enum (and whether all enumerators are
    allowed or only a subset).
  - Flags/bitmasks: which bits are valid and whether combinations are allowed.
  - Nullability: whether ``NULL`` is allowed for pointer values, and what it means.

Units
  When the value represents a quantity, specify the unit and reference (for example, milliseconds vs
  ticks, Hertz, bytes). Use SI unit symbols when applicable, and write a space between the number
  and the unit symbol (for example, ``10 ms``).

Representation
  Any non-obvious encoding or scaling (for example, fixed-point scale, Q format, split integer and
  fractional fields, endianness requirements).

Ownership and lifetime
  For pointers/buffers, state who allocates/frees and how long the memory must remain valid. Note
  required size/alignment when relevant.

Writing style
=============

Brief descriptions should use the imperative mood (a verb phrase) rather than third-person prose.
This keeps API summaries consistent and scannable.

- Avoid:  "Transmits data through a pipe.", "This function gets the device state.".
- Prefer: "Transmit data through a pipe.", "Get the device state.", "Initialize the subsystem.".

Parameter and member descriptions may be sentence fragments, but they should remain descriptive and
avoid repeating the parameter/member name.


.. _doxygen_groups:

Groups
******

Groups organize related symbols into a hierarchy that helps users navigate the API.

- Define each group once with ``@defgroup``.

  - The provided title should be a short, descriptive name for the group.
    As groups inherently collapse various interfaces/API together, do *not* use "API" or "Interface"
    (or any other variant of these) terms in the title, as this would be redundant.
  - The brief description of the group should not paraphrase its title.

- Group names use `snake_case <https://en.wikipedia.org/wiki/Snake_case>`_.
- Use ``@ingroup`` to specify the parent group(s) a group belongs to.

Example:

.. code-block:: c
   :emphasize-lines: 2,3

   /**
    * @defgroup mqtt_socket MQTT Client library
    * @ingroup networking
    * @since 1.14
    * @version 0.8.0
    * @{
    */

    /* documented contents of the MQTT header file */

    /** @} */

.. note::

   A group may belong to multiple parent groups, so you may have multiple ``@ingroup`` commands.
   For example, device driver emulators typically appear both in "Emulator Interfaces" and "Device
   drivers" groups. See :c:group:`i2c_emul_interface` for an example.

.. important::

   A group with no parent becomes a top-level entry of the :ref:`api_overview`, whose categories
   are deliberately few. Always give a new group a parent with ``@ingroup``.

   The top-level entries are allowlisted in :zephyr_file:`doc/_doxygen/toplevel_groups.txt` and
   enforced by :zephyr_file:`scripts/ci/doxygen_toplevel_groups.py`. Adding a new one requires
   documentation maintainer approval.

.. _doxygen_api_versioning:

API Versioning
==============

Use ``@since`` and ``@version`` on group definitions (``@defgroup``) to document API history
and maturity:

- ``@since`` indicates the Zephyr release when the API was introduced (e.g., ``@since 3.7``)
- ``@version`` indicates the current API version, following semantic versioning

The version number reflects the API's maturity as defined in :ref:`api_overview`.

Example:

.. code-block:: c
   :caption: Example for an API introduced in Zephyr 1.14, with current version 0.8.0 (unstable).
   :emphasize-lines: 4,5

   /**
    * @defgroup mqtt_socket MQTT Client library
    * @ingroup networking
    * @since 1.14
    * @version 0.8.0
    * @{
    */

    /* documented contents of the MQTT header file */

    /** @} */

Files
*****

Each public header file must have an ``@file`` block at the top, appearing after the SPDX license
and copyright notice.

The ``@file`` block must also belong to a Doxygen group, typically the one defined in the same
header file. This allows users browsing by file to easily navigate to the associated group.

.. code-block:: c
   :emphasize-lines: 2,4

   /**
    * @file
    * @brief Public API for the GPIO driver.
    * @ingroup gpio_interface
    */

Type Definitions
****************

Document ``struct``, ``enum``, ``union``, and ``typedef`` definitions with a brief description.

Document each member (struct field, enum value, etc.) as well. It is recommended to use ``/**<``
trailing comments style when only a brief description is provided and it can fit on a single line.

.. code-block:: c
   :caption: Examples of fully documented enum, struct, and typedef.

   /** @brief Parity modes */
   enum uart_config_parity {
        UART_CFG_PARITY_NONE,   /**< No parity */
        UART_CFG_PARITY_ODD,    /**< Odd parity */
        UART_CFG_PARITY_EVEN,   /**< Even parity */
        UART_CFG_PARITY_MARK,   /**< Mark parity */
        UART_CFG_PARITY_SPACE,  /**< Space parity */
   };

   /**
    * GPIO pin configuration.
    *
    * Specifies direction, pull resistor, and interrupt settings.
    */
   struct gpio_config {
       uint32_t flags;    /**< Pin configuration flags. */
       gpio_pin_t pin;    /**< Pin number within the port. */
   };

   /**
    * @brief Identifies a set of pins associated with a port.
    *
    * The pin with index n is present in the set if and only if the bit
    * identified by (1U << n) is set.
    */
   typedef uint32_t gpio_port_pins_t;

Functions
*********

Parameters
==========

- Document parameters with ``@param`` in declaration order
- Use ``@param[out]`` for pointers the function writes to.
- Use ``@param[in,out]`` for pointers the function both reads and writes.
- You may omit direction specifiers for const pointers and scalars (implicitly input-only).

.. _doxygen_return_values:

Return Values
=============

- Use ``@return <description>`` for general descriptions (e.g., boolean or computed values).
- Use ``@retval <value> <description>`` for specific, discrete return values (typically error
  codes), starting with the success case (when applicable). The ``<value>`` must be provided as the
  first word, followed by the description (e.g., ``@retval -EINVAL Invalid arguments``, not
  ``@retval -EINVAL if invalid arguments``). The ``<value>`` is a single value: a number, a
  constant such as ``-EINVAL``, ``true``, ``false`` or ``NULL``. A range, a description or a
  placeholder such as ``<0``, ``negative`` or ``-errno`` belongs in ``@return``.

- Use a single ``@retval`` per value. When several conditions produce the same value, list them
  in that one ``@retval`` as a bulleted list.

- In a group that carries ``@retval_complete`` (see :ref:`doxygen_retval_complete`), the ``@retval``
  list of a function that returns an error code is complete: it names every error code the
  function returns, and a caller may assume that no other value is returned.

- A function that forwards error codes it cannot enumerate says so in a ``@return`` line that
  names their source, and still lists the codes it produces itself with ``@retval``. This is
  reserved for errors from code the API does not own, such as a callback provided by the
  application or a wrapped third-party library. It is not used for the implementations of the API
  itself, such as the drivers of a driver class. The ``@retval`` entries remain valid for the
  conditions they describe, but a listed code may then also come from the named source.

- A function that only forwards the result of another function refers to it instead of repeating
  its list (e.g., ``@return a value from i2c_transfer()``).

Example:

.. code-block:: c
   :caption: Examples of fully documented functions.

   /**
    * @brief Write data to the TX queue from a provided buffer
    *
    * @param dev Pointer to the device structure for the driver instance.
    * @param buf Pointer to a buffer containing the data to transmit.
    * @param size Number of bytes to write. This value has to be equal or smaller
    *        than the size of the channel's TX memory block configuration.
    *
    * @retval 0 on success.
    * @retval -EIO The interface is not in READY or RUNNING state.
    * @retval -EBUSY Returned without waiting.
    * @retval -EAGAIN Waiting period timed out.
    * @retval -ENOMEM No memory in TX slab queue.
    * @retval -EINVAL
    *     - @p buf is NULL.
    *     - @p size is larger than the TX queue memory block.
    */
   int i2s_buf_write(const struct device *dev, void *buf, size_t size);

   /**
    * @brief Initialize a device.
    *
    * @param dev Device to be initialized.
    *
    * @return 0 on success, or a negative errno value returned by the initialization function
    *         of the device.
    * @retval -EALREADY Device is already initialized.
    */
   int device_init(const struct device *dev);

   /**
    * @brief Helper function for converting struct sensor_value to float.
    *
    * @param val A pointer to a sensor_value struct.
    * @return The converted value.
    */
   static inline float sensor_value_to_float(const struct sensor_value *val)
   {
       return (float)val->val1 + (float)val->val2 / 1000000;
   }

.. _doxygen_retval_complete:

Complete return values
======================

Add ``@retval_complete`` to the ``@defgroup`` block of an API, next to ``@since`` and ``@version``,
to state that the return values documented for its functions are complete and that its
implementations return no other error code, as described in :ref:`api_return_codes`. It applies to
the group and to the groups nested in it, and adds a note saying so to the generated documentation.

.. code-block:: c

   /**
    * @brief Interfaces for widgets.
    * @defgroup widget_interface Widget
    * @since 4.5
    * @version 0.1.0
    * @retval_complete
    * @ingroup io_interfaces
    * @{
    */

In such a group:

- Every function that returns a value documents it, whatever its type.
- A function that returns error codes lists each of them with ``@retval``. A ``@return`` line on
  its own is enough only for a value that is not an error code, or to refer to the function whose
  result is forwarded.
- Every ``@retval`` names a single value, including the entries that were there before the group
  was marked.

When to add it:

- A new API group carries ``@retval_complete`` from the start.
- An existing group gets it once its documentation and all its in-tree implementations follow
  the rules. Until then the ``@retval`` lists of its functions are not necessarily complete.
- Once added, it is not removed.

:zephyr_file:`scripts/ci/doxygen_retval.py` enforces the rules on return values for the groups that
carry ``@retval_complete``, and rejects new ``@retval`` entries without a single value everywhere.


Macros
******

For function-like macros, document parameters like you would for functions.

.. code-block:: c
   :caption: Example of a fully documented function-like macro.

   /**
    * @brief Get a node's (only) register block size
    *
    * Equivalent to DT_REG_SIZE_BY_IDX(node_id, 0).
    *
    * @param node_id node identifier
    * @return node's only register block's size
    */
   #define DT_REG_SIZE(node_id) DT_REG_SIZE_BY_IDX(node_id, 0)

.. _doxygen_sphinx_xrefs:

Referencing the main documentation
**********************************

API documentation can reference content from the main, Sphinx-based documentation using the
commands described below. In the generated API documentation pages, these references are rendered
as hyperlinks pointing back to the corresponding page of the main documentation.

``@kconfig{<option>}``
  Reference a Kconfig option by its full name (including the ``CONFIG_`` prefix). This is the
  Doxygen counterpart of the :rst:role:`kconfig:option` role.

  Example: ``@kconfig{CONFIG_GPIO}``

``@kconfig_regex{<regex>}``
  Reference all the Kconfig options matching a regular expression, as a link to the Kconfig search
  page with the pattern pre-filled. This is the Doxygen counterpart of the
  :rst:role:`kconfig:option-regex` role. As commas have a special meaning in Doxygen commands, they
  must be escaped with a backslash.

  Example: ``@kconfig_regex{CONFIG_SECURE_STORAGE_ITS_.*_CUSTOM}``

``@dtcompatible{<compatible>}``
  Reference a Devicetree binding by its compatible string. This is the Doxygen counterpart of the
  :rst:role:`dtcompatible` role. As commas have a special meaning in Doxygen commands, they must be
  escaped with a backslash.

  Example: ``@dtcompatible{zephyr\,input-longpress}``

``@rstref{<target>}`` or ``@rstref{<text> <target>}``
  Reference any documentation page or section by its reference label (or document name), similar to
  the Sphinx :rst:role:`ref` role. When no custom text is provided, the title of the referenced
  page or section is used as the link text.

  Example: ``@rstref{zephyr_licensing}`` or ``@rstref{the licensing page <zephyr_licensing>}``

References are checked when the documentation is built: a reference to a Kconfig option, binding,
or label that does not exist causes a documentation build warning.

.. note::

   These commands expand to plain text when the Doxygen documentation is built standalone, i.e.
   without the rest of the documentation. See :ref:`zephyr_doc` for more details.

.. _doxygen_rfc_refs:

Referencing IETF RFCs
*********************

``@rfc{<number>}`` or ``@rfc{<number>,<anchor>}``
  Reference an IETF RFC by number, optionally pointing to an anchor within it. This is the
  Doxygen counterpart of the :rst:role:`rfc` role and renders as a hyperlink to the RFC on the
  IETF Datatracker.

  The anchor is passed through verbatim, so it can target anything the Datatracker defines for
  that RFC, such as ``section-3.1``, ``appendix-B.1.2``, ``figure-2``, or ``table-1``. Which
  anchors exist depends on the RFC: figures and tables are only anchored on RFCs rendered from
  their XML source.

  Do not put whitespace after the comma: Doxygen keeps it as part of the argument, where it ends
  up inside the URL fragment. The rendered link text still looks correct, so a broken anchor is
  only noticeable when following the link.

  Example: ``@rfc{7519}``, ``@rfc{8613,section-3.1}`` or ``@rfc{8613,appendix-B.1.2}``

.. _doxygen_internals:

Hiding internal details
***********************

Use ``@cond INTERNAL_HIDDEN`` / ``@endcond`` to hide internal details from generated documentation.

You may still optionally document these internal symbols to provide a useful reference to internal
users.

.. code-block:: c
   :emphasize-lines: 7,11

   /** Timer structure.
    *
    * Opaque type for a timer object. All the fields in this structure are internal and should not
    * be accessed outside of kernel code.
    */
   struct k_timer {
       /** @cond INTERNAL_HIDDEN */

       /* ... internal members ... */

       /** @endcond */
   };

.. _doxygen_driver_backend:

Driver Backend API
******************

Driver subsystems expose a public API for applications and a "backend" API for driver implementers.

While the backend API is not intended to be used directly by applications, it still constitutes a
public contract between the subsystem and driver implementers and must therefore be properly
documented. It typically includes the driver operations structure, typedefs defining the signature
of each operation, and, in some cases, additional helper types or macros that are useful for driver
implementation.

Backend API Doxygen group
=========================

Use ``@def_driverbackendgroup`` to create a subgroup that is a child of the main API group and that
will contain all the symbols associated with the backend API. This command takes two arguments: a
human-readable name for the backend API (typically the same as the parent group) and the parent
group identifier.

.. code-block:: c

   /**
    * @def_driverbackendgroup{Haptics,haptics_interface}
    * @{
    */

   /* callback typedefs, driver ops struct, helpers ... */

   /** @} */

Driver operations typedefs
==========================

Define a ``typedef`` for each driver operation. The detailed description may reference the
corresponding public API function as it often has a similar signature.

.. code-block:: c

   /**
    * @brief Set the haptic device to stop output.
    * See haptics_stop_output() for argument description.
    */
   typedef int (*haptics_stop_output_t)(const struct device *dev);

Driver operations structure
===========================

Annotate the struct with ``@driver_ops{Name}`` (where *Name* matches the name passed to
``@def_driverbackendgroup``). For each member, use ``@driver_ops_mandatory`` or
``@driver_ops_optional`` to indicate whether the driver must implement it, and ``@copybrief`` to
inherit the brief from the public API function:

.. code-block:: c

   /**
    * @driver_ops{Haptics}
    */
   __subsystem struct haptics_driver_api {
       /**
        * @driver_ops_mandatory @copybrief haptics_start_output
        */
       haptics_start_output_t start_output;
       /**
        * @driver_ops_mandatory @copybrief haptics_stop_output
        */
       haptics_stop_output_t stop_output;
       /**
        * @driver_ops_optional @copybrief haptics_register_error_callback
        */
       haptics_register_error_callback_t register_error_callback;
   };

.. _doxygen_conditional_code:

Conditional code
****************

To ensure conditionally-compiled code appears in documentation, use either of the following
approaches:

1. Add the Kconfig macro (``CONFIG_...``) that is gating the code to the ``PREDEFINED`` list in
   :zephyr_file:`doc/zephyr.doxyfile.in`. This makes the code visible to Doxygen during
   documentation generation.

#. Alternatively, you can rely on the ``__DOXYGEN__`` macro being set to make the conditional code
   visible to Doxygen, as this macro is automatically defined by Doxygen.

.. code-block:: c
   :emphasize-lines: 3,9

   struct coap_packet {
       uint8_t *data;  /**< User allocated buffer. */
   #if defined(CONFIG_COAP_KEEP_USER_DATA) || defined(__DOXYGEN__)
       /**
        * Application-specific user data.
        * @kconfig_dep{CONFIG_COAP_KEEP_USER_DATA}
        */
       void *user_data;
   #endif
   };

.. _doxygen_kconfig_dep:

Kconfig Dependencies
====================

The ``@kconfig_dep`` command can be used to document the Kconfig option(s) that are required in
order for an API symbol to be available to the user. The command can be used with one, two or three
Kconfig options.

For example, adding ``@kconfig_dep{CONFIG_PM,CONFIG_SMP}`` to the Doxygen documentation of an API
symbol will cause the generated documentation to include a note reading: "Available only when the
following Kconfig options are enabled: ``CONFIG_PM``, ``CONFIG_SMP``.".

You can see an example of ``@kconfig_dep`` usage in the documentation of :c:struct:`coap_packet`.
