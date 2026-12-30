.. SPDX-License-Identifier: GPL-2.0

=================================================================================
Charging bypass for MT6899, MT6899Z on POCO X7 Pro (rodin) and POCO X8 Pro (klee)
=================================================================================

Copyright (C) 2026 Sissiogamer1 <sissiogamer1@proton.me>

The ``charging_bypass`` driver provides a software charging bypass for
MediaTek MT6899 and MT6899Z devices such as the POCO X7 Pro and the POCO X8 Pro. It uses existing
vendor charger interfaces to pause battery charging while keeping the
adapter path connected, and lowers the primary charger input voltage
limit while the pause is active to obtain more adapter power under load.

The mechanism has two parts:

* ``battery/smart_chg`` provides the vendor navigation charge-pause slot:
  Writing ``3\n`` enables the navigation pause with a zero SOC threshold, while
  writing ``2\n`` disables it. These are extracted OEM commands.
* ``primary_chg/input_voltage_limit`` is the primary charger minimum input
  voltage regulation (MIVR). While the driver owns the pause, it saves the
  current value on first use when it is within the supported 3900..4600 mV
  range, writes 4200 mV on every monitor pass, and restores the saved value
  when the bypass is disabled. The vendor charger resets MIVR periodically
  (approximately every second) without necessarily updating the cached sysfs
  value, so the driver unconditionally reasserts the target from a periodic
  monitor (200 ms) while the pause is owned.

The battery remains connected to the system.
This is a software charging pause, not an electrical battery disconnect, and the adapter power path still has its own current and voltage limits.
Under heavy load the battery may supplement the adapter.
The driver never writes USB input suspend, raw charge-pump registers, charge-pump mode overrides, or battery charge termination and current-limit controls.
This method has been tested using as charger Xiaomi's 90W HyperCharge Combo (Type-A) (MDY-15-EK) (SKU BHR07ZBEU) on POCO X7 Pro, and is known to work with Xiaomi's 100W Charging Combo (Type-A) (MDY-19-ER) (SKU BHR095VEU) on POCO X8 Pro even if with smaller power gains, behavior may vary depending on the charger's output rating, but the results should be the same as long as it has a nominal 5V/3A (15W max) output rating

Configuration and build
=======================

``CONFIG_CHARGING_BYPASS`` enables the driver:

.. code-block:: kconfig

   config CHARGING_BYPASS
           bool "Charging bypass interface"
           depends on OF && SYSFS && POWER_SUPPLY=y

The option is a ``bool`` and must be built into the kernel Image. It is
enabled in ``arch/arm64/configs/suzumi_defconfig`` and defaults to off in
other configurations. There are no exported vendor symbols, no new
vendor-module ABI, no module parameters, and no replacement vendor_boot
image or recovery requirement.

Components:

* ``drivers/misc/charging_bypass.c``
  Driver state, ownership and rollback handling, MIVR policy, periodic
  monitor, battery-neutral observation, and sysfs attributes.
* ``fs/sysfs/charging_supply.c``
  Guarded access to the vendor power-supply sysfs attributes used by the
  bypass. Only the listed attributes and two fixed write operations are
  reachable from built-in code.
* ``include/linux/charging_bypass.h``
  Internal declarations shared by the driver and the sysfs accessor.
  These symbols are not exported to modules.
* ``Documentation/misc-devices/charging-bypass.rst``
  This document.

At init the driver checks for ``mediatek,MT6899`` compatibility and then
polls for the ``battery`` power supply. It retries every two seconds up to
60 times after the initial lookup before giving up. Once found, it holds a
power-supply reference and creates the attribute group on the battery
device. If the attribute group cannot be created, it releases the reference
and logs the error.

Sysfs interface
===============

All attributes are located under
``/sys/class/power_supply/battery/``. The writable attributes have mode
0644 and the status attributes have mode 0444. Only a privileged
userspace controller should be allowed to write the controls, normally
through ownership and SELinux policy.

================================ ====== =============================================
Attribute                        Mode   Description
================================ ====== =============================================
``bypass_charging``              0644   Owned bypass request and applied state
``bypass_charge``                0644   Alias of ``bypass_charging``
``bypass_charging_supported``    0444   Vendor pause and CP-state attributes readable
``bypass_charging_active``       0444   Sustained battery-neutral observation
``bypass_charging_diagnostics``  0444   Driver state and last error details
================================ ====== =============================================

``bypass_charging`` and ``bypass_charge``
-----------------------------------------

Writing either attribute parses a boolean with ``kstrtobool()`` and applies
the request synchronously before returning. Input rejected by
``kstrtobool()`` leaves driver state and the observation window unchanged:

* ``1`` requests the owned charge pause and the MIVR boost.
* ``0`` releases the owned pause, if any, and restores the saved MIVR.

The value read back is the applied state, not merely the last requested
value. It returns ``1`` only when the driver owns the pause and
``battery/smart_chg`` currently reports the navigation pause bit, and
``0`` otherwise. A read error from the vendor attribute is returned as an
error rather than being hidden.

Enable returns ``-EBUSY`` if the vendor navigation pause is already set
and is not owned by this driver. The stock packed getter cannot recover
the original battery percentage threshold of an unknown owner, so an existing navigation
pause is never taken over or cleared. Enable returns a readback error if
the pause command cannot be confirmed, and attempts to roll the pause
back first. A disable request never issues the vendor disable command
unless the driver owns the pause; the only other place that issues it is
the rollback attempt after a failed enable.

Any accepted boolean write resets the battery-neutral observation window,
even if applying the request then fails. If the driver still owns the
pause after a write attempt, it schedules or resets the MIVR monitor. The
monitor remains active while the driver owns the pause, including after a
failed enable rollback or failed disable, and stops rescheduling when
ownership is released. An enable whose pause operation succeeds returns
success even if the MIVR boost fails; the failure is recorded in
``mivr_error`` and retried by the monitor. On success, the driver emits a
power-supply changed uevent. The kernel does not store the request; it
starts disabled after reboot.

``bypass_charging_supported``
-----------------------------

Returns ``1`` when both ``battery/smart_chg`` and
``usb/cp_sm_run_state`` can be read through the accessor, and ``0``
otherwise. It does not require an active request and does not modify any
charging state. The getter checks readability only; it does not verify
write permission or that a later enable request will succeed.

Enable requests require the ``battery/smart_chg`` pause interface and
fail with its error if it cannot be used. An initial state-read failure
returns without writing; if an attempted pause write or confirmation
fails, the driver attempts rollback first. A missing charge-pump status
attribute makes this getter return ``0`` and leaves
``bypass_charging_active`` at ``0``, but does not by itself prevent
enabling the pause. A missing MIVR attribute is recorded in
``mivr_error`` while the pause can still be enabled.

``bypass_charging_active``
--------------------------

Returns ``1`` only while the driver owns the navigation pause and all of
the following observations hold continuously for at least three seconds:

* ``battery/smart_chg`` navigation pause bit is set;
* ``usb/cp_sm_run_state`` is ``0`` (charge pump stopped);
* ``usb/online`` indicates the USB path is online;
* ``usb/input_suspend`` is ``0``;
* ``usb/pmic_vbus`` is between 4200 mV and 6000 mV inclusive;
* BMS ``POWER_SUPPLY_PROP_CURRENT_NOW`` is within +/-100000 uA.

The observation is maintained by the driver monitor, which samples these
conditions every 200 ms while the bypass is owned. Samples separated by
more than two seconds restart the three-second confirmation window. A
missing or failing measurement, an inactive bypass, an out-of-range
current, or an invalid VBUS reading resets the window and reports ``0``.
When the bypass is not owned or the pause bit is absent, the monitor skips
the USB and battery-current measurements. Reading the attribute reports
the cached observation without side effects, so any polling interval sees
the result and a controller does not need to poll at a fixed rate for the
three-second window to accumulate. The cached value can lag a state change
by at most one monitor period.

Because the battery remains connected, this attribute reports an
empirically neutral battery-current observation, not a physical isolation
claim and not a guarantee of zero current under all loads. If the battery
supplements the adapter, the attribute reports ``0`` honestly. The coarse
battery status string (for example ``Charging`` or ``Not charging``)
alone is not a reliable confirmation.

``bypass_charging_diagnostics``
-------------------------------

Returns a single line of space-separated key/value pairs:

.. code-block:: text

   api=3 backend=smart-chg-pause owned=<0|1> last_error=<errno> requested=<0|1> mivr_boosted=<0|1> saved_mivr=<mV> mivr_error=<errno> evidence=battery-neutral-observation

Always-present fields:

``api=3``
    Interface version for these diagnostics.

``backend=smart-chg-pause``
    Implemented mechanism: vendor navigation pause plus MIVR boost.

``owned``
    ``1`` while the driver tracks ownership of the navigation pause,
    ``0`` otherwise. External loss of the pause is cleared on the next
    monitor run, normally about 200 ms later.

``last_error``
    Result of the last synchronous enable/disable write: ``0`` on success
    or a negative errno on failure.

``requested``
    Last boolean request accepted by the write handler, including a request
    that subsequently failed.

``mivr_boosted``
    ``1`` after the driver changes MIVR until the saved value is
    restored, including while a failed restore awaits retry.

``saved_mivr``
    Saved original MIVR value in millivolts, or ``0`` when no value is
    currently saved.

``mivr_error``
    Last error from the MIVR read, range check, boost, verify, monitor,
    or restore path; ``0`` after a successful operation.

``evidence=battery-neutral-observation``
    The active observation is based on sampled battery current.

Driver behavior and state handling
==================================

Navigation pause ownership
--------------------------

The driver interprets ``battery/smart_chg`` using bit 0 as the charging
function bit and bit 1 as the navigation pause bit. A pause write is
accepted only after readback confirms that bit 0 is clear and bit 1
matches the requested state. Other smart-charging bits and slots remain
under vendor control.

The state machine is:

* **Enable, not owned, pause bit clear:** write the navigation pause
  command, verify readback, set ``owned``, and apply the MIVR boost.
* **Enable, not owned, pause bit already set:** return ``-EBUSY`` without
  writing the vendor attribute.
* **Enable, already owned with pause bit set:** leave the pause alone,
  reapply and verify MIVR, and keep the monitor active.
* **Enable, already owned with pause bit clear:** write and confirm the
  pause again using the same rollback path as a fresh enable; if rollback
  releases ownership, restore any saved MIVR.
* **Enable fails after attempting the pause:** attempt to write the disable
  command. If rollback confirms the pause is clear, release ownership and
  restore any saved MIVR. If rollback fails, check the live state and keep
  ownership only if the pause is still present (or the state cannot be
  read), so a later disable can release it.
* **Disable while owned:** write the disable command and verify readback.
  On pause success clear ``owned`` and attempt to restore saved MIVR; a
  restore failure is recorded in ``mivr_error`` without turning the pause
  release into an error. On pause failure leave ownership intact, keep the
  MIVR monitor enforcing the boost, and return the error.
* **Disable while not owned:** attempt to restore any saved MIVR and do not
  touch the vendor pause. A restore failure there is also reported only in
  ``mivr_error``.
* **Monitor read failure:** keep ownership, record the error in
  ``mivr_error``, and reschedule the 200 ms check.
* **Monitor sees the pause bit cleared externally:** release ownership,
  restore saved MIVR, and stop the monitor.

MIVR boost and restoration
--------------------------

While the driver owns the pause, on the first pass it reads the current
MIVR value and requires the value to be within the 3900..4600 mV accessor
range before saving it; a value outside that range is left untouched and
reported as ``-ERANGE`` in ``mivr_error``. On that pass and every monitor
pass after it, the driver writes 4200 mV through
``primary_chg/input_voltage_limit`` and verifies readback, unconditionally,
because the vendor may reset the hardware register while the cached sysfs
value still reads 4200 mV. The saved original is kept so it can be restored.
The accessor only accepts integer MIVR writes in the 3900..4600 mV range
and the boost target is inside that range.

Lower MIVR lets VBUS sag under load, which allows the primary charger path
to draw more current before limiting the input. In tests on the target
platform, 4200 mV raised usable input power under load compared with the
4600 mV default, while 3900 mV gave no consistent further gain and left
less voltage margin. The vendor charger may reset MIVR after about one
second, so the delayed monitor runs every 200 ms while the driver owns the
pause and unconditionally reasserts 4200 mV on each run.

On disable, rollback, or external loss of the pause, if the driver changed
MIVR it writes the saved original MIVR and verifies readback. If
restoration fails, the saved value and boosted flag are retained and
``mivr_error`` is set so a later disable request retries the restore; a
failed restore does not change the success return of a pause release that
already succeeded. A successful restore clears the saved value, the
boosted flag, the saved millivolt value, and the MIVR error. The driver
marks the boost applied once the raw MIVR write succeeds, even if the
verification read fails, so a partially confirmed change is still
restored.

Locking and work items
----------------------

A single mutex serializes charging control and observation state, vendor
pause/MIVR operations, and the battery-neutral observation window. All
driver-initiated vendor callbacks and MIVR verifications are performed
synchronously while holding this mutex. The mutex is dropped before
scheduling work, emitting a power-supply uevent, or returning from the
monitor and sysfs handlers. The periodic monitor is a delayed work item on
``system_wq``. The attach poller is also a delayed work item on
``system_wq``.

Accessor safety
===============

The vendor values used by the bypass are exposed as custom power-supply
sysfs attributes rather than standard ``power_supply`` properties, and the
vendor helper symbols are not a stable exported interface. The driver
therefore calls the existing sysfs show/store callbacks through the
built-in accessor in ``fs/sysfs/charging_supply.c`` instead of resolving
vendor symbols, using private structure layouts, opening filesystem paths,
or installing probes.

The accessor is deliberately limited to:

* reads of ``battery/smart_chg``;
* reads of ``usb/cp_sm_run_state``, ``usb/online``,
  ``usb/input_suspend``, and ``usb/pmic_vbus``;
* reads of ``primary_chg/input_voltage_limit``;
* writes of ``3\n`` or ``2\n`` to ``battery/smart_chg`` through the
  navigation pause helper;
* integer writes of 3900..4600 mV to
  ``primary_chg/input_voltage_limit`` through the MIVR helper.

No other attribute or caller-supplied command is reachable. In
particular, ``usb/input_suspend`` is read only for status and is never
written, and no charge-pump mode or raw register interface is used.

For each callback the accessor takes a ``power_supply`` reference with
``power_supply_get_by_name()``, takes the parent ``kernfs_node`` under
``sysfs_symlink_target_lock``, looks up the file node, and obtains a
``kernfs_get_active()`` reference. It verifies the node is a regular file
under the expected kobject with a valid private attribute pointer and
``sysfs_ops``, checks the file mode for the requested direction, and calls
``ops->show()`` or ``ops->store()`` while the active reference is held.
Show callbacks receive a zeroed, page-aligned page because vendor show
methods may use ``sysfs_emit()``; store buffers are NUL-terminated. The
parent lookup reference is released after the file lookup, and the node,
active, and power-supply references are released in reverse order on
every path. The held file node keeps its parent node alive for the
expected-kobject check.

Persistence and userspace integration
=====================================

The kernel is stateless with respect to charging preferences. It boots
disabled in an unowned state, does not store a battery percentage
threshold or saved MIVR value across reboot, and does not automatically
restore a previous request. A privileged userspace controller owns
persistence, optional thresholds, and boot restoration. Closing a Settings
screen or application does not release an accepted kernel request.

The existing attribute names and diagnostics keys are kept for userspace
compatibility. A controller should check ``bypass_charging_supported``,
write the desired request, verify ``bypass_charging``, and optionally
monitor ``bypass_charging_active`` and ``bypass_charging_diagnostics``.
Power-supply changed uevents notify listeners after successful writes.

The kernel does not add a ROM Settings switch, Android service, SELinux
policy, or module parameters.

Limitations
===========

* The mechanism pauses charging through vendor policy; it does not
  physically isolate the battery from the system. If a sample observes
  the battery supplementing the adapter under load, the observation
  attribute resets and reports ``0`` until a fresh three-second neutral
  window completes.
* Adapter input remains limited by the active power path and PD contract.
  MIVR lowering raises the usable primary-path current but cannot exceed
  the path or adapter limits, and does not make charge-pump-only high-power
  contracts available while the charge pump is stopped.
* Vendor charger, thermal, and safety loops remain authoritative. The
  driver does not override battery charge-current or termination controls,
  charge-pump mode, thermal mitigation, or input suspend. Its only
  charging-voltage change is the primary charger MIVR described above.
* If ``battery/smart_chg`` is missing or unusable, enable requests fail.
  Missing status or MIVR attributes are reflected by
  ``bypass_charging_supported``, ``bypass_charging_active``, or
  ``mivr_error`` as described above.
* The driver is built-in only and has no module unload path.

Validation on the target ROM
============================

Before distributing, boot the built kernel with the target device's stock
vendor modules and verify:

* ``bypass_charging_supported`` returns ``1``.
* Enabling confirms the navigation pause and starts the MIVR boost;
  diagnostics show ownership and no error.
* If the current MIVR is outside 3900..4600 mV, enabling leaves it
  unchanged and reports ``-ERANGE`` in ``mivr_error``.
* Under controlled load, the saved MIVR is restored on disable and the
  vendor resumes normal charging.
* ``bypass_charging_active`` follows the documented neutral-current
  conditions and returns ``0`` when the pause bit disappears externally.
* An already-set unowned navigation pause returns ``-EBUSY`` without being
  modified or cleared.
* Disabling, cable reconnect, and reboot restoration behave as expected,
  and no kernel WARNING, BUG, or Oops is produced.

A successful kernel build is not a device test on Shinkai. Include adapter
voltage/current, battery current, charge-pump state, MIVR readback, and
temperature in the trace when validating MIVR behavior.

Example usage
=============

With sufficient privileges:

.. code-block:: sh

   cat /sys/class/power_supply/battery/bypass_charging_supported
   echo 1 > /sys/class/power_supply/battery/bypass_charging
   cat /sys/class/power_supply/battery/bypass_charging
   cat /sys/class/power_supply/battery/bypass_charging_active
   cat /sys/class/power_supply/battery/bypass_charging_diagnostics
   echo 0 > /sys/class/power_supply/battery/bypass_charging
