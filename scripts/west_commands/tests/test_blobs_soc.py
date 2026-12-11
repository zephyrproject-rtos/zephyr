# SPDX-FileCopyrightText: Copyright (c) 2026 Espressif Systems (Shanghai) Co., Ltd.
#
# SPDX-License-Identifier: Apache-2.0

import argparse

import pytest
import zephyr_module
from conftest import _FakeConfig

from blobs import Blobs


def make_blob(path, socs=None):
    return {
        'module': 'hal_test',
        'path': path,
        'abspath': f'/modules/hal_test/zephyr/blobs/{path}',
        'status': zephyr_module.BLOB_NOT_PRESENT,
        'click-through': False,
        'socs': socs or [],
    }


BLOBS = [
    make_blob('lib/common/libcommon.a'),
    make_blob('lib/soc_a/libwifi.a', ['soc_a']),
    make_blob('lib/soc_b/libwifi.a', ['soc_b']),
    make_blob('lib/soc_ab/libbt.a', ['soc_a', 'soc_b']),
    make_blob('img/soc_a/fw.bin', ['soc_a']),
]


@pytest.fixture
def fetch(monkeypatch):
    def _fetch(socs=None, allow_regex=None):
        cmd = Blobs()
        cmd.config = _FakeConfig()
        fetched = []
        warnings = []
        monkeypatch.setattr(cmd, 'get_wanted_blobs_metadata', lambda _args: BLOBS)
        monkeypatch.setattr(cmd, 'get_blob', lambda _args, blob: fetched.append(blob['path']))
        monkeypatch.setattr(cmd, 'verify_blob', lambda _blob: True)
        monkeypatch.setattr(cmd, 'wrn', warnings.append)
        args = argparse.Namespace(socs=socs, allow_regex=allow_regex, auto_accept=False)
        cmd.fetch(args)
        return fetched, warnings

    return _fetch


def test_fetch_without_soc_fetches_all(fetch):
    fetched, warnings = fetch()

    assert fetched == [blob['path'] for blob in BLOBS]
    assert warnings == []


def test_fetch_soc_selects_only_tagged(fetch):
    fetched, warnings = fetch(socs=['soc_a'])

    assert fetched == ['lib/soc_a/libwifi.a', 'lib/soc_ab/libbt.a', 'img/soc_a/fw.bin']
    assert warnings == []


def test_fetch_several_socs(fetch):
    fetched, _ = fetch(socs=['soc_a', 'soc_b'])

    assert fetched == [blob['path'] for blob in BLOBS if blob['socs']]


def test_fetch_soc_combines_with_allow_regex(fetch):
    fetched, _ = fetch(socs=['soc_a'], allow_regex='lib/.*')

    assert fetched == ['lib/soc_a/libwifi.a', 'lib/soc_ab/libbt.a']


def test_fetch_unknown_soc_warns(fetch):
    fetched, warnings = fetch(socs=['soc_a', 'soc_x'])

    assert 'lib/soc_b/libwifi.a' not in fetched
    assert len(warnings) == 1
    assert "'soc_x'" in warnings[0]


def test_list_formats_socs_as_comma_separated(monkeypatch):
    cmd = Blobs()
    lines = []
    monkeypatch.setattr(cmd, 'get_wanted_blobs_metadata', lambda _args: BLOBS[:4])
    monkeypatch.setattr(cmd, 'inf', lines.append)
    cmd.list(argparse.Namespace(format='{path} {socs}'))

    assert lines == [
        'lib/common/libcommon.a ',
        'lib/soc_a/libwifi.a soc_a',
        'lib/soc_b/libwifi.a soc_b',
        'lib/soc_ab/libbt.a soc_a,soc_b',
    ]


def test_process_blobs_defaults_socs_to_empty(tmp_path):
    meta = {
        'name': 'hal_test',
        'blobs': [{'path': 'lib/libx.a', 'sha256': '0' * 64, 'license-path': 'LICENSE'}],
    }

    blobs = zephyr_module.process_blobs(tmp_path, meta)

    assert blobs[0]['socs'] == []


@pytest.mark.parametrize('subcmd', ['list', 'clean'])
def test_soc_rejected_outside_fetch(subcmd):
    cmd = Blobs()
    cmd.config = _FakeConfig()
    args = argparse.Namespace(subcmd=[subcmd], modules=[], format=None, socs=['soc_a'])

    with pytest.raises(SystemExit):
        cmd.do_run(args, None)
