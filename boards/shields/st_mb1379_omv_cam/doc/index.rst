.. _st_mb1379_omv_cam:

ST MB1379-OMV-CAM
#################

Overview
********

The MB1379 OMV camera module features an OV5640 sensor which can be
connected to any STM32 board having the 40-pin camera connector.

This is the same camera module which is also mounted on the
B-CAMS-OMV-MB1683, allowing it in that case to be connected using the
30-pin flex cable.

.. figure:: mb1379_front_side.webp

     MB1379 Front Image (Credit: STMicroelectronics.)

Requirements
************

The shield is used by relying on the ``dvp_cam_40``, ``st_cam_i2c`` and ``st_cam_dvp``
labels exposed by boards supported that interface.

The camera module bundle is compatible with all STM32 Discovery kits and
Evaluation boards featuring a 40-pin camera connector, such as the
STM32F769I-EVAL or the B-U585I-IOT02A.

Usage
*****

The shield can be used in any application by setting ``SHIELD`` to
``st_mb1379_omv_cam`` and adding the necessary device tree properties.

Set ``--shield "st_mb1379_omv_cam"`` when you invoke ``west build``. For example:

.. zephyr-app-commands::
   :zephyr-app: samples/subsys/video/capture
   :board: stm32f769i_eval
   :shield: st_mb1379_omv_cam
   :goals: build

References
**********

- `Schematics <https://www.st.com/resource/en/schematic_pack/mb1379-a01_schematic.pdf>`_
