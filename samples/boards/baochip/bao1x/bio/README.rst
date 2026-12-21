.. zephyr:code-sample:: bao1x-bio
   :name: Baochip bao1x BIO core

   Run a Zephyr image on a BIO core of the bao1x and print its console.

Overview
********

The Baochip bao1x has a VexRiscv application core, the ``vex`` CPU cluster, and four BIO
cores, the ``bio0`` to ``bio3`` CPU clusters: PicoRV32 RV32E I/O processors with 4 KiB of
RAM each and neither interrupts nor CSRs.

:ref:`sysbuild` builds five images for this sample: the application in ``bio_core``, which
prints a greeting, once for each BIO core, and the main image for the vex core, which
embeds the four. The main image loads the image of each BIO core into the RAM of that
core, starts the cores, and prints the RAM console of each core, the last 128 bytes of its
RAM.

Building and Running
********************

.. zephyr-app-commands::
   :zephyr-app: samples/boards/baochip/bao1x/bio
   :board: dabao/bao1x/vex
   :goals: build run
   :west-args: --sysbuild
   :compact:

Sample Output
=============

.. code-block:: console

   *** Booting Zephyr OS build v4.5.0 ***
   Started 4 BIO cores
   BIO core 0: Hello from dabao/bao1x/bio0
   BIO core 1: Hello from dabao/bao1x/bio1
   BIO core 2: Hello from dabao/bao1x/bio2
   BIO core 3: Hello from dabao/bao1x/bio3
