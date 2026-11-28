# Copyright (c) 2018 Foundries.io
#
# SPDX-License-Identifier: Apache-2.0

# This file checks if all the expected runners are exported by
# ZephyrBinaryRunner.get_runners(). This by design means the list of available
# runners is duplicated between where they are defined and this check.
# So duplicate code is expected and tolerated for this test file.
#
# pylint: disable=duplicate-code

from runners.core import ZephyrBinaryRunner


def test_runner_imports():
    # Ensure that all runner modules are imported and returned by
    # get_runners().
    #
    # This is just a basic sanity check against errors introduced by
    # tree-wide refactorings for runners that don't have their own
    # test suites.
    runner_names = set(r.name() for r in ZephyrBinaryRunner.get_runners())

    expected = set((
        # zephyr-keep-sorted-start
        'alif_flash',
        'amebaflash',
        'arc-nsim',
        'bflb_flash_command',
        'bflb_mcu_tool',
        'bflb_ram_loader',
        'blackmagicprobe',
        'bossac',
        'canopen',
        'copy',
        'dediprog',
        'dfu-util',
        'ecpprog',
        'esp32',
        'ezflashcli',
        'gd32isp',
        'hi3861',
        'hifive1',
        'iar',
        'intel_adsp',
        'intel_cyclonev',
        'jlink',
        'linkserver',
        'lldbac',
        'mdb-hw',
        'mdb-nsim',
        'minichlink',
        'misc-flasher',
        'mpcli',
        'mplab_ipe',
        'native',
        'nrfjprog',
        'nrfutil',
        'nxp_s32dbg',
        'openfpgaloader',
        'openocd',
        'probe-rs',
        'pyocd',
        'qemu',
        'renode',
        'renode-robot',
        'rfp',
        'rtkprog',
        'rtsflash',
        'sftool',
        'silabs_commander',
        'smpmgr',
        'spi_burn',
        'spsdk',
        'stlink_gdbserver',
        'stm32cubeprogrammer',
        'stm32flash',
        'sy1xx',
        'teensy',
        'trace32',
        'uf2',
        'universal_flash_loader',
        'vegadude',
        'wchisp',
        'wlink',
        'xsdb',
        'xtensa',
        # zephyr-keep-sorted-stop
    ))
    assert runner_names == expected
