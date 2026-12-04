package_helper CMakeLists preamble tests
=========================================

Build-only Twister tests for ``cmake -P <ZEPHYR_BASE>/cmake/package_helper.cmake``
application ``CMakeLists.txt`` replay (settings before ``find_package(Zephyr)``).

Requirements
------------

CMake **3.29 or newer** on the runner (``verify_package_helper.cmake`` fails
configure if preamble replay is unavailable).

Run (Twister)
-------------

.. code-block:: bash

   twister -T tests/cmake/package_helper_preamble -p native_sim --build-only

Fixtures
--------

+------------------+----------------------------------------+---------------------------+
| Directory        | Preamble (CMakeLists.txt)              | Verified via              |
+==================+========================================+===========================+
| extra_conf_file  | ``EXTRA_CONF_FILE`` → ``.conf``        | ``MODULES=kconfig``       |
+------------------+----------------------------------------+---------------------------+
| include_cmake    | ``include()`` sets extra conf          | ``MODULES=kconfig``       |
+------------------+----------------------------------------+---------------------------+
| dts_overlay      | ``DTC_OVERLAY_FILE`` → ``.overlay``    | ``MODULES=dts``           |
+------------------+----------------------------------------+---------------------------+
| add_subdirectory | ``EXTRA_CONF_FILE`` + subdir (warning) | ``MODULES=kconfig``       |
+------------------+----------------------------------------+---------------------------+

Each app ends configure with ``post_configure.cmake``, which includes
``common/verify_package_helper.cmake``. That runs package helper again without
passing the same settings on the CMake command line.