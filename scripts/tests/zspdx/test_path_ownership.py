# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

import ntpath
import posixpath
from types import SimpleNamespace

import pytest
from zspdx import walker as walker_module
from zspdx.model import SBOMComponent
from zspdx.walker import Walker, WalkerConfig


@pytest.mark.parametrize(
    ('path_module', 'source', 'base', 'expected'),
    [
        (ntpath, r'C:\Repos\Falcon\src\main.c', 'C:/Repos/Falcon', True),
        (ntpath, r'C:\SDK\include\stdint.h', 'C:/SDK', True),
        (ntpath, r'c:\repos\falcon\src\main.c', r'C:\Repos\Falcon', True),
        (ntpath, r'C:\Repos\Falcon\build\x.c', 'C:/Repos/Falcon/build/', True),
        (ntpath, r'C:\Repos\Falcon-other\x.c', 'C:/Repos/Falcon', False),
        (ntpath, r'D:\SDK\x.h', 'C:/SDK', False),
        (ntpath, r'C:\Repos\Falcon\..\x.c', 'C:/Repos/Falcon', False),
        (ntpath, r'C:\Repos\Falcon\x.c', '', False),
        (posixpath, '/repos/falcon/src/main.c', '/repos/falcon/', True),
        (posixpath, '/repos/Falcon/main.c', '/repos/falcon', False),
        (posixpath, '/repos/falcon-other/main.c', '/repos/falcon', False),
    ],
)
def test_native_path_containment(monkeypatch, path_module, source, base, expected):
    monkeypatch.setattr(walker_module, 'os', SimpleNamespace(path=path_module))
    walker = Walker(WalkerConfig())
    assert walker._is_within(source, base) is expected


def test_component_ownership_windows(monkeypatch):
    monkeypatch.setattr(walker_module, 'os', SimpleNamespace(path=ntpath))
    walker = Walker(WalkerConfig(include_sdk=True))
    walker.component_app = SBOMComponent(name='app-sources', base_dir='C:/Repos/Falcon')
    walker.component_sdk = SBOMComponent(name='sdk-sources', base_dir='C:/SDK')
    walker.component_zephyr = SBOMComponent(name='zephyr-sources', base_dir=r'C:\west')
    module = SBOMComponent(name='module-sources', base_dir='C:/west/modules/test')
    walker.component_zephyr_modules['test'] = module
    build = SBOMComponent(name='app', base_dir='C:/Repos/Falcon/build')
    other = SBOMComponent(name='kernel', base_dir='C:/Repos/Falcon/build')
    walker.component_build_targets = {'app': build, 'kernel': other}
    assert walker.find_owning_component(r'C:\Repos\Falcon\src\main.c') is walker.component_app
    assert walker.find_owning_component(r'C:\SDK\include\stdint.h') is walker.component_sdk
    assert walker.find_owning_component(r'C:\west\modules\test\lib.c') is module
    assert walker.find_owning_component(r'C:\Repos\Falcon\build\gen.c', other) is other
    assert walker.find_owning_component(r'D:\outside\x.c') is None


def test_build_artifact_and_link_paths_windows(monkeypatch):
    # Use native Windows path semantics without requiring a Windows filesystem.
    class PathProxy:
        def __getattr__(self, name):
            if name in ('exists', 'isfile'):
                return lambda path: True
            return getattr(ntpath, name)

    monkeypatch.setattr(walker_module, 'os', SimpleNamespace(path=PathProxy()))
    walker = Walker(WalkerConfig())
    walker.setup_documents()
    root = 'C:/Repos/Falcon/build'
    walker.cm = SimpleNamespace(paths_build=root, paths_source='C:/Repos/Falcon')
    app = SBOMComponent(name='app', base_dir=root)
    dep = SBOMComponent(name='kernel', base_dir=root)
    walker.sbom_graph.add_component(app, 'build')
    walker.sbom_graph.add_component(dep, 'build')
    dep_target = SimpleNamespace(
        name='kernel', target=SimpleNamespace(artifacts=['zephyr/kernel/libkernel.a'])
    )
    dep_file = walker.add_build_file(dep_target, dep)
    app_target = SimpleNamespace(
        name='app',
        target=SimpleNamespace(
            artifacts=['app/libapp.a'],
            sources=[SimpleNamespace(path='C:/Repos/Falcon/src/main.c')],
            dependencies=[SimpleNamespace(id='kernel::@123')],
            link_command_fragments=[
                SimpleNamespace(
                    fragment=r'C:\Repos\Falcon\build\zephyr\kernel\libkernel.a', role='libraries'
                )
            ],
        ),
    )
    app_file = walker.add_build_file(app_target, app)
    walker.collect_target_dependencies([dep_target], app_target, app)
    walker.collect_linked_libraries(app_target, app, app_file)
    assert walker.pending_sources == []  # already-built libraries must not be re-added
    assert (
        'file',
        app_file.path,
        'file',
        dep_file.path,
        'STATIC_LINK',
    ) in walker.pending_relationships
    assert dep_file.path == r'C:\Repos\Falcon\build\zephyr\kernel\libkernel.a'
    walker.collect_pending_source_files(app_target, app, app_file)
    assert walker.pending_sources == [(r'C:\Repos\Falcon\src\main.c', app)]
