# SPDX-FileCopyrightText: Copyright (c) 2026 TOKITA Hiroshi
# SPDX-License-Identifier: Apache-2.0

message(FATAL_ERROR
  "The image runs from the LiteX boot ROM, which is read-only and cannot be "
  "written by west flash."
)
