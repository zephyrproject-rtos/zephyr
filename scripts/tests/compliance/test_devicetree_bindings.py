# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

from pathlib import Path


def test_binding_default_description(tmp_path, monkeypatch):
    monkeypatch.syspath_prepend(str(Path(__file__).resolve().parents[2] / 'ci'))
    import check_compliance as cc

    monkeypatch.chdir(tmp_path)
    monkeypatch.setattr(cc, 'GIT_TOP', tmp_path, raising=False)
    cc.git('init', '-q')
    bindings = Path('dts/bindings')
    bindings.mkdir(parents=True)
    common = bindings / 'common.yaml'
    common.write_text('properties:\n  rate: {type: int, description: Reset frequency in Hz}\n')
    binding = bindings / 'vnd,test.yaml'
    binding.write_text(
        'description: Test device\n'
        'compatible: "vnd,test"\n'
        'include: common.yaml\n'
        'properties:\n'
        '  old: {type: int, default: 1}\n'
    )
    cc.git('add', 'dts')
    monkeypatch.setattr(cc, 'COMMIT_RANGE', cc.git('write-tree'), raising=False)

    # A common binding can itself introduce an undocumented default.
    with common.open('a') as f:
        f.write('  delay: {type: int, default: 5, description: "  "}\n')

    # Only newly added defaults without a local or inherited description should fail.
    with binding.open('a') as f:
        f.write(
            '  rate: {default: 100}\n'
            '  retries: {type: int, default: 0}\n'
            '  mode: {type: string, default: slow, description: Reset mode}\n'
            'child-binding:\n'
            '  properties:\n'
            '    delays:\n'
            '      type: array\n'
            '      default:\n'
            '        - 1\n'
            '        - 2\n'
        )
    check = cc.DevicetreeBindingsCheck()
    check.run()

    assert [(f.file, f.line) for f in check.fmtd_failures] == [
        (str(common), 3),
        (str(binding), 7),
        (str(binding), 13),
    ]
    assert 'delay' in check.fmtd_failures[0].desc
    assert 'retries' in check.fmtd_failures[1].desc
    assert 'delays' in check.fmtd_failures[2].desc
