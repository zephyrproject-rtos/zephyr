.. _pm-device-runtime:

Device Runtime Power Management
###############################

Introduction
************

The device runtime power management (PM) framework is an active power management
mechanism which reduces the overall system power consumption by suspending the
devices which are idle or not used independently of the system state. It can be
enabled by setting :kconfig:option:`CONFIG_PM_DEVICE_RUNTIME`. In this model the device
driver is responsible for indicating when it needs the device and when it does not.
This information is used to determine when to suspend or resume a device based
on usage count.

When device runtime power management is enabled on a device, its state will be
initially set to a :c:enumerator:`PM_DEVICE_STATE_SUSPENDED` indicating it is
not used. On the first device request, it will be resumed and so put into the
:c:enumerator:`PM_DEVICE_STATE_ACTIVE` state. The device will remain in this
state until it is no longer used. At this point, the device will be suspended
until the next device request. If the suspension is performed synchronously the
device will be immediately put into the
:c:enumerator:`PM_DEVICE_STATE_SUSPENDED` state, whereas if it is performed
asynchronously, it will be put into the
:c:enumerator:`PM_DEVICE_STATE_SUSPENDING` state first and then into the
:c:enumerator:`PM_DEVICE_STATE_SUSPENDED` state when the action is run.

For devices on a power domain (via the devicetree 'power-domains' property), device runtime
power management automatically attempts to request and release the dependent domain
in response to :c:func:`pm_device_runtime_get` and :c:func:`pm_device_runtime_put`
calls on the child device.

For the power domain state to be controlled automatically, device runtime PM must be enabled
on the power domain device. To enable device runtime PM globally, enable
:kconfig:option:`CONFIG_PM_DEVICE_RUNTIME_DEFAULT_ENABLE`. To enable device runtime PM only for
select devices, set the ``zephyr,pm-device-runtime-auto`` devicetree property, or use
:c:func:`pm_device_runtime_enable` for the select devices.

Domains that lose power in a system state
=========================================

:kconfig:option:`CONFIG_POWER_DOMAIN_SOC_PM_STATE_RUNTIME` enables runtime-only
operation of :dtcompatible:`power-domain-soc-state-change` domains. Each
domain constrains the state and substate pairs in ``onoff-power-states`` until
its last runtime put has prepared its members. Enable runtime PM on the domain
and all its members. A device declared in ``power-domains`` as a member must
have a PM object; otherwise the domain keeps its constraints. Runtime PM
cannot be disabled once enabled on these devices. Obtain runtime references
before using members, including when changing their wakeup or busy state.
This mode requires boot-time domain initialization, static membership and a
single CPU with interrupts kept locked across system resume. Nested power
domains are not supported, and members can specify only one ``power-domains``
entry.

The last put calls the members' :c:enumerator:`PM_DEVICE_ACTION_TURN_OFF`
callbacks to prepare for possible power loss. A callback error keeps the
constraint in place and is reported by the domain's runtime put, including its
exit trace when enabled. The suspended child retains its domain reference so
that its next get can reuse it and its next suspend can retry the release.
Release references to the domain itself synchronously so preparation errors
can be returned. Member devices can still use asynchronous puts.
A preparation callback, including on failure, must leave its device able
to resume normally if power is retained. Member callbacks invoked by the
domain must not acquire runtime references to the same domain, even indirectly
through an immediate logging backend.

The SoC must honor the domain constraints before entering a power-losing state,
including on forced transitions. If the domain actually lost power, the SoC
reports the completed cycle to the domain with :c:func:`pm_device_action_run`,
first with :c:enumerator:`PM_DEVICE_ACTION_TURN_OFF` and then with
:c:enumerator:`PM_DEVICE_ACTION_TURN_ON`, before allowing interrupts to run.
Do not report a canceled entry. These notifications record the loss without
invoking member callbacks. If a suspended domain is notified of power loss
while it still constrains entry, the loss is recorded and ``TURN_OFF`` returns
``-EPERM``. On the next get, the domain restores its members
in supplier-first order according to their same-domain devicetree dependencies.
Suppliers outside the domain must already be available. A recovery error
fails the domain get, so no member can resume until the domain recovers.

Runtime device states
=====================

.. graphviz::
   :caption: Device states and transitions

    digraph {
        node [shape=box];
        init [shape=point];

        SUSPENDED [label=PM_DEVICE_STATE_SUSPENDED];
        ACTIVE [label=PM_DEVICE_STATE_ACTIVE];
        SUSPENDING [label=PM_DEVICE_STATE_SUSPENDING];

        init -> SUSPENDED;
        SUSPENDED -> ACTIVE;
        ACTIVE -> SUSPENDED;
        ACTIVE -> SUSPENDING [constraint=false]
        SUSPENDING -> SUSPENDED [constraint=false];
        SUSPENDED -> SUSPENDING [style=invis];
        SUSPENDING -> ACTIVE [style=invis];
    }

The device runtime power management framework has been designed to minimize
devices power consumption with minimal application work. Device drivers are
responsible for indicating when they need the device to be operational and
when they do not. Therefore, applications can not manually suspend or resume a
device. An application can, however, decide when to disable or enable runtime
power management for a device. This can be useful, for example, if an
application wants a particular device to be always active.

Design principles
*****************

When runtime PM is enabled on a device it will no longer be resumed or suspended
during system power transitions. Instead, the device driver is fully responsible
for indicating when the device is needed and when it is not. The device runtime PM API
uses reference counting to keep track of device's usage. This allows the API to
determine when a device needs to be resumed or suspended. The API uses the *get*
and *put* terminology to indicate when a device is needed or not, respectively.
This mechanism plays a key role when we account for device dependencies. For
example, if a bus device is used by multiple sensors, we can keep the bus active
until the last sensor has finished using it.

.. note::

    As of today, the device runtime power management API does not manage device
    dependencies other than power domains. This effectively means that, if a
    device depends on other devices to operate (e.g. a sensor may depend on a
    bus device), the bus will be resumed and suspended on every transaction.
    In general, it is more efficient to keep parent devices active when their
    children are used, since the children may perform multiple transactions
    in a short period of time.
    Until this feature is added, devices can manually *get* or *put* their
    dependencies.

The :c:func:`pm_device_runtime_get` function can be used by a device driver to
indicate it *needs* the device to be active or operational. This function will
increase device usage count and resume the device if necessary. Similarly, the
:c:func:`pm_device_runtime_put` function can be used to indicate that the device
is no longer needed. This function will decrease the device usage count and
suspend the device if necessary. Note that in both cases the
operation is carried out synchronously. The sequence diagram shown below
illustrates how a device can use this API and the expected sequence of events.

.. figure:: images/devr-sync-ops.svg

    Synchronous operation on a single device

The synchronous model is as simple as it gets. However, it may introduce
unnecessary delays since the application will not get the operation result until
the device is suspended (in case device is no longer used). It will likely not
be a problem if the operation is fast, e.g. a register toggle. However, the
situation will not be the same if suspension involves sending packets through a
slow bus. For this reason the device drivers can also make use of the
:c:func:`pm_device_runtime_put_async` function. This function will schedule
the suspend operation, again, if device is no longer used.


By default, asynchronous runtime PM operations are offloaded to the system work
queue. In this configuration, device drivers must not perform any blocking
operations during suspend, as this can stall the system work queue and
negatively impact system responsiveness.

If blocking behavior is required, for example when accessing a slow peripheral
or waiting for a bus transaction, a dedicated work queue must be used instead.
Applications can select the dedicated work queue by enabling
:kconfig:option:`CONFIG_PM_DEVICE_RUNTIME_USE_DEDICATED_WQ`. Drivers that
require it can select :kconfig:option:`CONFIG_PM_DEVICE_DRIVER_NEEDS_DEDICATED_WQ`,
which makes the dedicated work queue the default choice.

For targets with constrained resources that do not need asynchronous
operations, this functionality can be disabled altogether by
de-selecting :kconfig:option:`CONFIG_PM_DEVICE_RUNTIME_ASYNC`, reducing
memory usage and system complexity.


.. figure:: images/devr-async-ops.svg

    Asynchronous operation on a single device

Implementation guidelines
*************************

First, a device driver needs to implement the PM action callback used
by the PM subsystem to suspend or resume devices.

.. code-block:: c

    static int mydev_pm_action(const struct device *dev,
                               enum pm_device_action action)
    {
        switch (action) {
        case PM_DEVICE_ACTION_SUSPEND:
            /* suspend the device */
            ...
            break;
        case PM_DEVICE_ACTION_RESUME:
            /* resume the device */
            ...
            break;
        default:
            return -ENOTSUP;
        }

        return 0;
    }

The PM action callback calls are serialized by the PM subsystem, therefore, no
special synchronization is required.

To enable device runtime power management on a device, the driver needs to call
:c:func:`pm_device_runtime_enable` at initialization time. Note that this
function will suspend the device if its state is
:c:enumerator:`PM_DEVICE_STATE_ACTIVE`. In case the device is physically
suspended, the init function should call
:c:func:`pm_device_init_suspended` before calling
:c:func:`pm_device_runtime_enable`.

.. code-block:: c

    /* device driver initialization function */
    static int mydev_init(const struct device *dev)
    {
        int ret;
        ...

        /* OPTIONAL: mark device as suspended if it is physically suspended */
        pm_device_init_suspended(dev);

        /* enable device runtime power management */
        ret = pm_device_runtime_enable(dev);
        if (ret < 0) {
            return ret;
        }
    }

Device runtime power management can also be automatically enabled on a device
instance by adding the ``zephyr,pm-device-runtime-auto`` flag onto the corresponding
devicetree node. If enabled, :c:func:`pm_device_runtime_enable` is called immediately
after the ``init`` function of the device runs and returns successfully.

.. code-block:: dts

    foo {
        /* ... */
        zephyr,pm-device-runtime-auto;
    };

Assuming an example device driver that implements an ``operation`` API call, the
*get* and *put* operations could be carried out as follows:

.. code-block:: c

    static int mydev_operation(const struct device *dev)
    {
        int ret;

        /* "get" device (increases usage count, resumes device if suspended) */
        ret = pm_device_runtime_get(dev);
        if (ret < 0) {
            return ret;
        }

        /* do something with the device */
        ...

        /* "put" device (decreases usage count, suspends device if no more users) */
        return pm_device_runtime_put(dev);
    }

In case the suspend operation is *slow*, the device driver can use the
asynchronous API:

.. code-block:: c

    static int mydev_operation(const struct device *dev)
    {
        int ret;

        /* "get" device (increases usage count, resumes device if suspended) */
        ret = pm_device_runtime_get(dev);
        if (ret < 0) {
            return ret;
        }

        /* do something with the device */
        ...

        /* "put" device (decreases usage count, schedule suspend if no more users) */
        return pm_device_runtime_put_async(dev, K_NO_WAIT);
    }

Examples
********

Some helpful examples showing device runtime power management features:

* :zephyr_file:`tests/subsys/pm/device_runtime_api/`
* :zephyr_file:`tests/subsys/pm/device_power_domains/`
* :zephyr_file:`tests/subsys/pm/power_domain/`
