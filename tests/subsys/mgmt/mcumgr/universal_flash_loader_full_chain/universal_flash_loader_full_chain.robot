*** Comments ***
# Copyright (c) 2026 MASSDRIVER EI (massdriver.space)
#
# SPDX-License-Identifier: Apache-2.0


*** Settings ***
Documentation     Universal Flash Loader full chain on Renode:
...               debug-load the UFL into SRAM over GDB, write the application
...               to internal flash over SMP, read it back, reset, and check
...               that the application boots from flash.

Library           OperatingSystem
Library           Process
Library           String
# ${KEYWORDS} is Zephyr's common Robot resource (passed by twister /
# west robot); it pulls in Renode's keywords (Setup, Execute Command, ...).
Resource          ${KEYWORDS}

Suite Setup       Suite Setup With Unique Resources
Suite Teardown    Suite Teardown With Cleanup
Test Teardown     Test Teardown


*** Variables ***
# Passed in by twister / west robot: ${ELF} ${RESC} ${UART} ${KEYWORDS}
# ${ELF} is the default sysbuild domain (the application to write).
${PROMPT}       uart:~$
# Boot partition because there is no MCUboot
${BOOT_SLOT}    0
${SMP_TOOL}     smpmgr-flash-img
${BANNER}       UFL chain payload booted


*** Test Cases ***
Should Write Application With Debug-Loaded UFL And Boot It
    Derive Paths
    Create Blank Machine

    # Step 1: debug-load the UFL into AXI SRAM, as a probe would
    GDB Load    ${UFL_ELF}
    # Only start after load
    Start Emulation
    # Prompt because it is Shell transport
    Wait For Prompt On Uart    ${PROMPT}    timeout=10
    SMP    os    echo    ping

    # Step 2 flash application
    Flash Application With Runner

    # Step 3 check partitions
    ${out}=    SMP    --loglevel    CRITICAL    flash-img    list    --json
    ${id}=    Evaluate    next(p['id'] for p in json.loads($out) if p['off'] == 0)    modules=json
    ${size}=    Get File Size    ${APP_BIN}

    # Step 4: read back
    ${size}=    Get File Size    ${APP_BIN}
    SMP    flash-img    read    --id    ${BOOT_SLOT}    --length    ${size}
    ...    ${OUTPUT DIR}/readback.bin
    ${cmp}=    Run Process    cmp    ${APP_BIN}    ${OUTPUT DIR}/readback.bin
    Should Be Equal As Integers    ${cmp.rc}    0    Readback differs from written image

    SMP    os    reset
    Wait For Line On Uart    ${BANNER}    timeout=10


*** Keywords ***
Suite Setup With Unique Resources
    # Private directory: no clash between parallel runs, easy cleanup
    ${tmp}=    Evaluate    tempfile.mkdtemp(prefix='ufl-chain-')    modules=tempfile
    Set Suite Variable    ${TMP_DIR}    ${tmp}
    Set Suite Variable    ${PTY}    ${tmp}/uart
    Setup
    # Let the OS pick a free TCP port, then hand it to Renode's GDB server
    ${port}=    Evaluate
    ...    (lambda s: (s.bind(('127.0.0.1', 0)), s.getsockname()[1], s.close())[1])(socket.socket())
    ...    modules=socket
    Set Suite Variable    ${GDB_PORT}    ${port}

Suite Teardown With Cleanup
    Teardown
    Remove Directory    ${TMP_DIR}    recursive=True

Derive Paths
    # Runners pass Renode-style paths ("@/abs/path"); strip for filesystem use
    ${elf}=    Evaluate    $ELF.removeprefix('@')
    ${resc}=    Evaluate    $RESC.removeprefix('@')
    # Walk path up until the sysbuild domains are found:
    # Depending on individual or twister build the tree is different
    ${build_dir}=    Evaluate
    ...    next(str(d) for d in pathlib.Path($elf).resolve().parents if (d / 'domains.yaml').is_file())
    ...    modules=pathlib

    ${sb_config}=    Get File    ${build_dir}/zephyr/.config
    ${names}=    Get Regexp Matches    ${sb_config}
    ...    (?m)^SB_CONFIG_FLASH_LOADER_NAME="([^"]*)"    1
    Should Not Be Empty    ${names}    SB_CONFIG_FLASH_LOADER_NAME not set in ${build_dir}/zephyr/.config
    Set Suite Variable    ${BUILD_DIR}    ${build_dir}
    ${app_domain}=    Evaluate
    ...    yaml.safe_load(open($build_dir + '/domains.yaml'))['default']
    ...    modules=yaml
    Set Suite Variable    ${APP_DOMAIN}    ${app_domain}

    Set Suite Variable    ${UFL_IMAGE}    ${names}[0]
    ${ufl_dir}=    Set Variable    ${build_dir}/${UFL_IMAGE}/zephyr

    ${gdb}=    Evaluate
    ...    yaml.safe_load(open($ufl_dir + '/runners.yaml'))['config'].get('gdb')
    ...    modules=yaml
    Should Not Be Equal    ${gdb}    ${None}    No gdb in ${ufl_dir}/runners.yaml
    Set Suite Variable    ${GDB}    ${gdb}

    ${app_dir}=    Set Variable    ${build_dir}/${APP_DOMAIN}
    Set Suite Variable    ${APP_BIN}    ${app_dir}/zephyr/zephyr.bin
    Set Suite Variable    ${UFL_ELF}    ${ufl_dir}/zephyr.elf
    # The board ships <board>.resc and <board>.repl side by side
    ${repl}=    Evaluate    os.path.splitext($resc)[0] + '.repl'    modules=os
    Set Suite Variable    ${REPL}    ${repl}

Create Blank Machine
    # Do not include ${RESC}: its reset macro LoadELFs the application into
    # flash, which would defeat the test. Build the machine from the board's
    # platform description only, so internal flash starts blank.
    Execute Command    mach create "h7"
    Execute Command    machine LoadPlatformDescription @${REPL}
    # Model BOOT_ADD0 = 0x08000000 (option-byte default): boot from internal flash
    Execute Command    macro reset "sysbus.cpu VectorTableOffset 0x08000000"
    Execute Command    runMacro $reset
    Execute Command    emulation CreateUartPtyTerminal "smp" "${PTY}" true
    Execute Command    connector Connect ${UART} smp
    Execute Command    machine StartGdbServer ${GDB_PORT}
    Create Terminal Tester    ${UART}

GDB Load
    [Arguments]    ${elf}
    ${r}=    Run Process    ${GDB}    -batch    -nx
    ...    -ex    target remote :${GDB_PORT}
    ...    -x    ${CURDIR}/universal_flash_loader_full_chain_robot_load_arm.gdb
    ...    ${elf}
    ...    timeout=30s    stderr=STDOUT
    Log    ${r.stdout}
    Should Be Equal As Integers    ${r.rc}    0    GDB load failed

Flash Application With Runner
    ${r}=    Run Process    west    flash
    ...    -d    ${BUILD_DIR}
    ...    --domain    ${APP_DOMAIN}
    ...    --no-rebuild
    ...    -r    universal_flash_loader
    ...    --dev-id    ${PTY}
    ...    cwd=%{ZEPHYR_BASE}    timeout=30s    stderr=STDOUT
    Log    ${r.stdout}
    Should Be Equal As Integers    ${r.rc}    0    west flash failed

SMP
    [Arguments]    @{args}
    ${r}=    Run Process    ${SMP_TOOL}    --port    ${PTY}    @{args}
    ...    timeout=30s    stderr=STDOUT
    Log    ${r.stdout}
    Should Be Equal As Integers    ${r.rc}    0    SMP command failed: ${args}
    RETURN    ${r.stdout}
