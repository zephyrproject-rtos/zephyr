.. zephyr:code-sample:: i2s_codec
   :name: I2S codec
   :relevant-api: i2s_interface

   Process an audio stream to codec.

Overview
********

This sample demonstrates how to use an I2S driver in a simple processing of
an audio stream. It configures and starts from memory buffer (sample sine wave) or from DMIC to
record i2s data and send to codec with DMA.

Requirements
************

This sample has been tested on mimxrt595_evk/mimxrt595s/cm33

Building and Running
********************

The code can be found in :zephyr_file:`samples/drivers/i2s/i2s_codec`.

To build and flash the application:

.. zephyr-app-commands::
   :zephyr-app: samples/drivers/i2s/i2s_codec
   :board: mimxrt595_evk/mimxrt595s/cm33
   :goals: build flash
   :compact:

To run you can connect earphones to the lineout connect and hear the sound
from DMIC or from memory buffer. Sample sine wave is included for reference.

Notes on supported platforms
****************************

``imx952_evk/mimx9529/m7`` and ``imx952_evk/mimx9529/m7/ddr``:
   The default build plays the test tone. To capture the two onboard PDM
   microphones at 16 kHz and play them through the WM8962 headphone jack,
   build with the microphone configuration and overlay:

   .. zephyr-app-commands::
      :zephyr-app: samples/drivers/i2s/i2s_codec
      :board: imx952_evk/mimx9529/m7
      :gen-args: -DEXTRA_CONF_FILE=boards/imx952_evk_pdm.conf -DEXTRA_DTC_OVERLAY_FILE=boards/imx952_evk_pdm.overlay -DCONFIG_BOARD_NXP_SPSDK_IMAGE=y
      :goals: build flash
      :compact:

   The overlay disables CAN1 because it shares pins with the microphones.
   Plug headphones into the 3.5 mm audio jack and speak near the onboard
   microphones to verify playback.

``rd_rw612_bga``:
   - The audio output is routed to the line-level audio output jack (``J2``), as
     this is the default configuration.
