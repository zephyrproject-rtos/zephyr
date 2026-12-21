.. _fpga_regulator:

#####################
FPGA Regulator
#####################

Overview
********

This is a sample that turns on the correct regulator for the FPGA powerup on the LilyGo T-FPGA S3

Building
********

.. code-block::

   west build -b tfpga_s3/esp32s3/procpu ./zephyr/samples/boards/lilygo/tfpga_s3/fpga_regulator -p
