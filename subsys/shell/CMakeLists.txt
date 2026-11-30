# SPDX-License-Identifier: Apache-2.0

add_subdirectory(modules)
add_subdirectory(backends)

if(CONFIG_SHELL_REMOTE_CLI)
  zephyr_sources_ifdef(
    CONFIG_SHELL
    shell_remote_cli.c
    shell_utils.c)
else()
  zephyr_sources_ifdef(
    CONFIG_SHELL
    shell.c
    shell_fprintf.c
    shell_utils.c
    shell_ops.c
    )
endif()

zephyr_sources_ifdef(CONFIG_SHELL_REMOTE shell_remote.c)

if(NOT CONFIG_SHELL_LOG_BACKEND_CUSTOM)
  zephyr_sources_ifdef(
    CONFIG_SHELL_LOG_BACKEND
    shell_log_backend.c
  )
endif()

zephyr_sources_ifdef(
  CONFIG_SHELL_HELP
  shell_help.c
  )

zephyr_sources_ifdef(
  CONFIG_SHELL_CMDS
  shell_cmds.c
  )

zephyr_sources_ifdef(
  CONFIG_SHELL_HISTORY
  shell_history.c
  )

zephyr_sources_ifdef(
  CONFIG_SHELL_WILDCARD
  shell_wildcard.c
  )

if(CONFIG_SHELL_SCRIPT)
  if("${CONFIG_SHELL_SCRIPT_PATH}" STREQUAL "")
    message(FATAL_ERROR
      "CONFIG_SHELL_SCRIPT_PATH must be set when CONFIG_SHELL_SCRIPT is enabled")
  endif()

  if(IS_ABSOLUTE "${CONFIG_SHELL_SCRIPT_PATH}")
    set(shell_script_path "${CONFIG_SHELL_SCRIPT_PATH}")
  else()
    set(shell_script_path "${APPLICATION_SOURCE_DIR}/${CONFIG_SHELL_SCRIPT_PATH}")
  endif()

  if(NOT EXISTS "${shell_script_path}")
    message(FATAL_ERROR "Shell script '${shell_script_path}' does not exist")
  endif()

  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${shell_script_path}")

  # Read the file verbatim, normalise line endings, then strip comment lines
  # (first non-whitespace char is '#') and blank lines.
  # NOTE: file(STRINGS) silently treats '#' as an inline comment prefix and
  # drops everything after it, so we must use file(READ) instead.
  file(READ "${shell_script_path}" _raw)
  string(REPLACE "\r\n" "\n" _raw "${_raw}")
  string(REPLACE "\r"   "\n" _raw "${_raw}")

  # Protect semicolons so string(REPLACE \n ;) won't eat them.
  string(REPLACE ";" "\\;" _raw "${_raw}")
  string(REPLACE "\n" ";" _script_lines "${_raw}")

  set(shell_script_content "")
  set(_shell_script_max_line 0)
  foreach(_line IN LISTS _script_lines)
    # Restore semicolons inside the line.
    string(REPLACE "\\;" ";" _line "${_line}")
    # Skip blank / whitespace-only lines and comment lines.
    string(STRIP "${_line}" _stripped)
    if("${_stripped}" STREQUAL "")
      continue()
    endif()
    string(SUBSTRING "${_stripped}" 0 1 _first)
    if("${_first}" STREQUAL "#")
      continue()
    endif()
    # Remember the longest line to reject scripts that the shell command
    # buffer cannot hold (the shell would silently truncate and execute it).
    string(LENGTH "${_line}" _line_len)
    if(_line_len GREATER _shell_script_max_line)
      set(_shell_script_max_line ${_line_len})
    endif()
    # Escape for C string literal, then append.
    string(REPLACE "\\" "\\\\" _line "${_line}")
    string(REPLACE "\"" "\\\"" _line "${_line}")
    string(APPEND shell_script_content "${_line}\\n")
  endforeach()

  math(EXPR _shell_script_max_cmd "${CONFIG_SHELL_CMD_BUFF_SIZE} - 1")
  if(_shell_script_max_line GREATER _shell_script_max_cmd)
    message(FATAL_ERROR
      "A line of '${shell_script_path}' is ${_shell_script_max_line} characters "
      "long, but the shell command buffer holds only ${_shell_script_max_cmd} "
      "characters (CONFIG_SHELL_CMD_BUFF_SIZE=${CONFIG_SHELL_CMD_BUFF_SIZE})")
  endif()

  set(shell_script_generated
    "${CMAKE_CURRENT_BINARY_DIR}/shell_script_generated.c")
  string(CONCAT shell_script_generated_content
    "/* Generated from ${shell_script_path}. Do not edit. */\n"
    "extern const char z_shell_script_content[];\n"
    "const char z_shell_script_content[] = \"${shell_script_content}\";\n"
  )

  # Only rewrite the file when its content changes, so that reconfiguring
  # does not force a rebuild.
  if(EXISTS "${shell_script_generated}")
    file(READ "${shell_script_generated}" shell_script_generated_old)
  else()
    set(shell_script_generated_old "")
  endif()

  if(NOT shell_script_generated_old STREQUAL shell_script_generated_content)
    file(WRITE "${shell_script_generated}" "${shell_script_generated_content}")
  endif()

  zephyr_sources(
    shell_script.c
    "${shell_script_generated}"
    )
endif()
