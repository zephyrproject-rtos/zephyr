# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

target_include_directories(app PRIVATE ${CMAKE_CURRENT_LIST_DIR})

target_sources(app PRIVATE ${CMAKE_CURRENT_LIST_DIR}/stop_wraps.c)

target_link_options(app PUBLIC
  "LINKER:--wrap=z_impl_zsock_socket"
  "LINKER:--wrap=z_impl_zsock_bind"
  "LINKER:--wrap=z_impl_zsock_accept"
  "LINKER:--wrap=z_impl_zsock_recvfrom"
  "LINKER:--wrap=z_impl_zsock_sendto"
  "LINKER:--wrap=z_impl_zsock_sendmsg"
  "LINKER:--wrap=z_impl_zsock_shutdown"
  "LINKER:--wrap=zvfs_close"
  "LINKER:--wrap=z_impl_k_thread_create"
  "LINKER:--wrap=z_impl_k_wakeup"
  "LINKER:--wrap=z_impl_k_thread_join"
)
