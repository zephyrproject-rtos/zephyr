# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

import unittest
from pathlib import Path

import yaml


class TestStreamConsole(unittest.TestCase):
    def test_accelerometer_frame(self):
        frame = "XL data for lsm6dsv16x@0 7320515312ns (-0.387584, 0.224894, 9.766184)"
        for sample in ("stream_drdy", "6dof_fifo_stream"):
            with self.subTest(sample=sample):
                path = Path(__file__).parent / sample / "tests.yaml"
                tests = yaml.safe_load(path.read_text(encoding="utf-8"))["tests"]
                pattern = tests[f"sample.sensor.{sample}"]["harness_config"]["regex"][0]
                self.assertRegex(frame, pattern)
                self.assertNotRegex(frame.replace("XL", "GY"), pattern)
                self.assertNotRegex(frame[:-1], pattern)
