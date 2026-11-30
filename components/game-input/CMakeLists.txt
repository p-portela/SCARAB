# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Pedro Portela
# game-input: the GDK input runtime the title loads by ordinal.
#
# The title imports GameInputCreate by ordinal 1 (GameInput.dll!#1), so the
# artifact must exist on the search path and pin that ordinal. Readings, reading
# callbacks, rumble, battery and device status are real (XInput where there is a
# pad, the documented stand-in where there is not); raw device reports, haptics,
# force-feedback effects, dispatchers and aggregate devices refuse by name.
# G17 drives the vtable positions.

add_library(gameinput SHARED src/gameinput.cpp)
target_link_libraries(gameinput PRIVATE kernel32)
scarab_configure_shared(gameinput "${CMAKE_CURRENT_SOURCE_DIR}/gameinput.def")
scarab_strict_warnings(gameinput)
