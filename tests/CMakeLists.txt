# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Pedro Portela
# The verification gates, registered with CTest so the command is identical on
# every host:
#
#     ctest --test-dir build --output-on-failure
#
# On Windows the executables run natively; elsewhere they are Windows PEs run
# through SCARAB_TEST_LAUNCHER (Wine). That decision is made once, in
# cmake/scarab-platform.cmake. tests/run_tests.sh is a thin wrapper that also
# builds first, for the Linux cross workflow.

set(_t "${CMAKE_SOURCE_DIR}/tests")
set(_inc
  "${CMAKE_SOURCE_DIR}/components/extension-wrapper"
  "${CMAKE_SOURCE_DIR}/components/extension-wrapper/src"
  "${CMAKE_BINARY_DIR}/components/extension-wrapper/generated"
  "${SCARAB_VENDOR}/d3d12/include")

# ---------------------------------------------------------------------------
# wrapper self-test: the wrapper's own logic with no GPU and no device.
# A null PC object is passed on purpose - QI routing, refcounting, validation and
# unknown-slot logging must all behave without one.
# ---------------------------------------------------------------------------
add_executable(wrapper_selftest "${_t}/wrapper_selftest_main.cpp"
               $<TARGET_OBJECTS:scarab_wrapper_impl>)
target_include_directories(wrapper_selftest PRIVATE ${_inc})
target_link_libraries(wrapper_selftest PRIVATE ole32 oleaut32 uuid user32 kernel32)
scarab_configure_exe(wrapper_selftest)

# ---------------------------------------------------------------------------
# integration test: bridge -> wrapper -> real PC D3D12, end to end. Creates a
# console DMA command list and checks the object that comes back serves both the
# console IID and the standard PC interfaces.
# ---------------------------------------------------------------------------
add_executable(integration_test "${_t}/integration_test.cpp")
target_include_directories(integration_test PRIVATE ${_inc})
scarab_configure_exe(integration_test)

# The integration test loads d3d12_xs.dll by name and the bridge then looks for
# d3d12_xs_wrap.dll beside it. Put all three together in the build tree so the
# test works the same natively on Windows and under Wine, with no PATH games.
#
# Staged as an explicit file-level rule rather than a POST_BUILD step on the test
# executables: a POST_BUILD only fires when *its own* target is out of date, so a
# change to the bridge alone would leave a stale DLL beside an up-to-date test -
# which silently tests the wrong binary.
set(SCARAB_TEST_STAGE_DIR "${CMAKE_BINARY_DIR}/tests")
set(_staged "")
foreach(_name d3d12_xs.dll d3d12_xs_wrap.dll)
  string(REPLACE ".dll" "" _tgt "${_name}")
  add_custom_command(
    OUTPUT "${SCARAB_TEST_STAGE_DIR}/${_name}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${SCARAB_TEST_STAGE_DIR}"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            $<TARGET_FILE:${_tgt}> "${SCARAB_TEST_STAGE_DIR}"
    DEPENDS ${_tgt}
    COMMENT "Staging ${_name} beside the WinPE tests")
  list(APPEND _staged "${SCARAB_TEST_STAGE_DIR}/${_name}")
endforeach()
add_custom_target(scarab_stage_tests ALL DEPENDS ${_staged})
add_dependencies(wrapper_selftest scarab_stage_tests)
add_dependencies(integration_test scarab_stage_tests)

# ---------------------------------------------------------------------------
# gates
# ---------------------------------------------------------------------------
# G5: tooling unit tests
add_test(NAME G5_tools
  COMMAND "${SCARAB_PYTHON}" "${_t}/test_tools.py")
set_tests_properties(G5_tools PROPERTIES ENVIRONMENT "SCARAB_VENDOR=${SCARAB_VENDOR}")

# G1: export contract, byte-exact against the genuine console runtime
add_test(NAME G1_export_contract
  COMMAND "${SCARAB_PYTHON}" "${_t}/test_export_contract.py"
          "$<TARGET_FILE:d3d12_xs>" "${SCARAB_VENDOR}/x64_dx12/d3d12_xs.dll")

# G3 / G4: the Windows executables, launched however this host launches them
set(_launch ${SCARAB_TEST_LAUNCHER})
add_test(NAME G3_wrapper_selftest
  COMMAND ${_launch} "$<TARGET_FILE:wrapper_selftest>")
add_test(NAME G4_integration
  COMMAND ${_launch} "$<TARGET_FILE:integration_test>")
set_tests_properties(G3_wrapper_selftest G4_integration PROPERTIES
  WORKING_DIRECTORY "$<TARGET_FILE_DIR:integration_test>")

# G6: the shader emitter half of the pipeline. Produces real DXIL with DXC and
# verifies the container part-by-part. SKIPs (77) when the vendor DXC is not
# linked, so the suite stays meaningful on a machine without the artifacts.
if(TARGET dxc_emit_test)
  add_test(NAME G6_dxil_emitter
    COMMAND ${_launch} "$<TARGET_FILE:dxc_emit_test>"
            "${SCARAB_VENDOR}/x64_dx12/dxcompiler.dll" "test.dxil")
  set_tests_properties(G6_dxil_emitter PROPERTIES
    SKIP_RETURN_CODE 77
    WORKING_DIRECTORY "$<TARGET_FILE_DIR:dxc_emit_test>")
endif()

# G7: the bridge must identify its own backend correctly. The Linux path *is*
# the D3D12 -> Vulkan bridge, and a path-based guess once labelled Wine's builtin
# (vkd3d-proton) as Microsoft's runtime and warned about a mismatch that did not
# exist. Runs the integration test and reads the bridge's log. The launcher is
# passed through so the test can tell which host it is on (empty -> native).
add_test(NAME G7_backend_identity
  COMMAND "${SCARAB_PYTHON}" "${_t}/test_backend_identity.py"
          "${_launch}" "$<TARGET_FILE:integration_test>")
set_tests_properties(G7_backend_identity PROPERTIES
  SKIP_RETURN_CODE 77
  WORKING_DIRECTORY "$<TARGET_FILE_DIR:integration_test>")

# G2 is the build itself: the wrapper compiles only if `override` matches the
# real header for all 53 device and 76 command-list methods. There is nothing
# left to run, which is the point - it cannot pass while being wrong.

# ---------------------------------------------------------------------------
# memory-adapter: the layer's own semantics (flag translation, swizzle policy,
# the xmem shim) with no GPU. Honest by design: the self-test fails rather
# than passes when a shape drifts.
# ---------------------------------------------------------------------------
add_executable(memory_adapter_selftest "${_t}/memory_adapter_selftest.cpp")
target_include_directories(memory_adapter_selftest PRIVATE
  "${CMAKE_SOURCE_DIR}/components/memory-adapter/include")
target_link_libraries(memory_adapter_selftest PRIVATE scarab_memory_adapter kernel32 user32)
scarab_configure_exe(memory_adapter_selftest)

add_test(NAME G8_memory_adapter
  COMMAND "${_launch}" "$<TARGET_FILE:memory_adapter_selftest>")
set_tests_properties(G8_memory_adapter PROPERTIES
  WORKING_DIRECTORY "$<TARGET_FILE_DIR:memory_adapter_selftest>")

# ---------------------------------------------------------------------------
# G15: the shader warm-up pass and its cache. The archive is built in-process
# from the documented framing (deflate is vendored for exactly this), so the gate
# needs no game data. It asserts the walk counts, the cache round-trip, that the
# seam really answers from the cache rather than re-deriving a refusal, that a
# truncated / wrong-magic / stale cache is refused by name instead of being
# served as empty, and that the version the cache carries is the translator's
# build-time identity -- so a translator change retires an old cache by itself.
# ---------------------------------------------------------------------------
add_executable(shader_cache_test "${_t}/shader_cache_test.cpp")
target_include_directories(shader_cache_test PRIVATE
  "${CMAKE_SOURCE_DIR}/components/shader-bridge/include")
scarab_use_build_info(shader_cache_test)
target_link_libraries(shader_cache_test PRIVATE scarab_shader_warmup kernel32)
scarab_configure_exe(shader_cache_test)

add_test(NAME G15_shader_warmup
  COMMAND ${_launch} "$<TARGET_FILE:shader_cache_test>")
set_tests_properties(G15_shader_warmup PROPERTIES
  WORKING_DIRECTORY "$<TARGET_FILE_DIR:shader_cache_test>")

# ---------------------------------------------------------------------------
# G16: the C++ HLSL emitter against the Python one, over the corpus. The Python
# is the implementation whose operand layout was measured; the C++ is the port
# the layer will use, so a difference in text (a refusal's wording included) is
# a port bug, not a style choice. Skips when the corpus is not linked in.
# ---------------------------------------------------------------------------
add_executable(hlsl_emit_test "${_t}/hlsl_emit_test.cpp")
target_include_directories(hlsl_emit_test PRIVATE
  "${CMAKE_SOURCE_DIR}/components/shader-bridge/include")
target_link_libraries(hlsl_emit_test PRIVATE scarab_shader_warmup kernel32)
scarab_configure_exe(hlsl_emit_test)

# ---------------------------------------------------------------------------
# G17: the instruction walk against the reference decoder. VIctory's
# gfx10/mod.rs is an independent implementation of the same silicon, proven by
# rendering this title; tools/decode_reference.py reimplements its length rules
# and requires our walk to agree boundary-for-boundary on every stream. Skips
# when the corpus is not linked in.
# ---------------------------------------------------------------------------
add_test(NAME G17_decode_reference
  COMMAND "${SCARAB_PYTHON}" "${CMAKE_SOURCE_DIR}/tools/decode_reference.py"
          "${SCARAB_ARTIFACTS}/rdna2/rdna2")
set_tests_properties(G17_decode_reference PROPERTIES
  SKIP_RETURN_CODE 77
  TIMEOUT 600)

add_test(NAME G16_hlsl_parity
  COMMAND "${SCARAB_PYTHON}" "${CMAKE_SOURCE_DIR}/tools/hlsl_parity.py"
          "${SCARAB_ARTIFACTS}/shaders"
          --exe "$<TARGET_FILE:hlsl_emit_test>" --launcher "${_launch}" --limit 250)
set_tests_properties(G16_hlsl_parity PROPERTIES
  SKIP_RETURN_CODE 77
  WORKING_DIRECTORY "$<TARGET_FILE_DIR:hlsl_emit_test>")

# ---------------------------------------------------------------------------
# G27: the emitter refuses by name when the IR will not build. C4 re-sourced that
# refusal from the IR (the linear-walk fallback is gone), a path the corpus never
# reaches -- the IR builds on 25,321 of 25,321 streams -- so it is probed with
# hostile input: a real container whose entry program has had its terminator
# removed. Both emitters must refuse; the wording is pinned.
# ---------------------------------------------------------------------------
add_test(NAME G27_emit_ir_refusal
  COMMAND "${SCARAB_PYTHON}" "${CMAKE_SOURCE_DIR}/tests/emit_ir_refusal_check.py"
          "${SCARAB_ARTIFACTS}/shaders"
          --exe "$<TARGET_FILE:hlsl_emit_test>" --launcher "${_launch}")
set_tests_properties(G27_emit_ir_refusal PROPERTIES
  SKIP_RETURN_CODE 77
  TIMEOUT 300
  WORKING_DIRECTORY "$<TARGET_FILE_DIR:hlsl_emit_test>")

# ---------------------------------------------------------------------------
# xg oracle: compare the shim against the vendor xg_xs.dll. The vendor library
# is the only answer this project has -- reading its decompiled C is not
# proof, calling it is. Exits 77 (skip) when the vendor DLL is absent.
# ---------------------------------------------------------------------------
add_executable(xg_oracle_test "${_t}/xg_oracle_test.cpp")
target_include_directories(xg_oracle_test PRIVATE
  "${CMAKE_SOURCE_DIR}/components/memory-adapter/include")
target_link_libraries(xg_oracle_test PRIVATE scarab_memory_adapter kernel32 user32)
scarab_configure_exe(xg_oracle_test)

# The built shim is passed as a third argument: the ports compared above live in
# memory_adapter.cpp, but what the title loads is the exported entry points, and
# those carry the vendor's positional argument order and return convention.
# Comparing them against the vendor directly is what caught the validation
# adapter answering a boolean where the vendor answers 0/non-zero.
add_dependencies(xg_oracle_test xg_xs)
add_test(NAME G9_xg_oracle
  COMMAND ${_launch} "$<TARGET_FILE:xg_oracle_test>"
          "${SCARAB_VENDOR}/x64_dx12/xg_xs.dll" "$<TARGET_FILE:xg_xs>")
set_tests_properties(G9_xg_oracle PROPERTIES
  SKIP_RETURN_CODE 77
  WORKING_DIRECTORY "$<TARGET_FILE_DIR:xg_oracle_test>")

# ---------------------------------------------------------------------------
# launcher: a fixture PE with one app-local import and one TLS callback. The
# loader must map it, bind the import, run the callback and reach main. The
# same test then points the loader at the title's own exe in --list mode, where
# our shims must resolve and the console DLLs we do not ship must be named.
# ---------------------------------------------------------------------------
add_library(fixture_dep SHARED "${_t}/fixture_dep.c")
scarab_configure_shared(fixture_dep "${_t}/fixture_dep.def")

add_executable(loader_fixture "${_t}/loader_fixture.c")
target_link_libraries(loader_fixture PRIVATE fixture_dep)
scarab_configure_exe(loader_fixture)

# The game-input shim is wired in by its own step; until the target exists the
# check below reports SKIP and the rest of G10 is unaffected.
set(_gdk_dlls "$<TARGET_FILE:xgameruntime>")
if (TARGET gameinput)
    list(APPEND _gdk_dlls "$<TARGET_FILE:gameinput>")
endif()
add_test(NAME G10_launcher
  COMMAND "${SCARAB_PYTHON}" "${_t}/test_loader.py" "${_launch}"
          "$<TARGET_FILE:scarab_launch>" "$<TARGET_FILE:loader_fixture>"
          "$<TARGET_FILE:xmem>" "$<TARGET_FILE:d3d12_xs>"
          "${SCARAB_ARTIFACTS}/early_xmas/game_scarlett_master.exe"
          "${CMAKE_SOURCE_DIR}/tools" ${_gdk_dlls})
set_tests_properties(G10_launcher PROPERTIES
  SKIP_RETURN_CODE 77
  WORKING_DIRECTORY "$<TARGET_FILE_DIR:loader_fixture>")

# ---------------------------------------------------------------------------
# G11: present-adapter. The console DXGI presentation surface translated onto
# PC DXGI: the mode/present/upscale/swap-chain translation tables and the
# notification/statistics path, driven by a mocked swapchain so no GPU is
# needed. Honest by design -- a lossy translation is reported and an
# unsupported one is refused, never silently accepted.
# ---------------------------------------------------------------------------
add_subdirectory("${CMAKE_SOURCE_DIR}/components/present-adapter"
                 "${CMAKE_BINARY_DIR}/components/present-adapter")

add_executable(present_adapter_selftest "${_t}/present_adapter_selftest.cpp")
target_include_directories(present_adapter_selftest PRIVATE
  "${CMAKE_SOURCE_DIR}/components/present-adapter/include")
target_link_libraries(present_adapter_selftest PRIVATE scarab_present_adapter kernel32 user32)
scarab_configure_exe(present_adapter_selftest)

add_test(NAME G11_present_adapter
  COMMAND ${_launch} "$<TARGET_FILE:present_adapter_selftest>")
set_tests_properties(G11_present_adapter PROPERTIES
  WORKING_DIRECTORY "$<TARGET_FILE_DIR:present_adapter_selftest>")

# ---------------------------------------------------------------------------
# G12: game-runtime. The GDK family surface the title calls through
# QueryApiImpl, exercised through the exported ABI: the XASYNC task queue (real
# worker threads, manual dispatch, delayed submission, termination) and the
# XAsync block lifecycle (run, status, result size, cancel, completion routine).
# SKIPs (77) when the shim DLL is not built.
# ---------------------------------------------------------------------------
add_executable(game_runtime_selftest "${_t}/game_runtime_selftest.cpp")
scarab_configure_exe(game_runtime_selftest)

add_test(NAME G12_game_runtime
  COMMAND ${_launch} "$<TARGET_FILE:game_runtime_selftest>" "$<TARGET_FILE:xgameruntime>")
set_tests_properties(G12_game_runtime PROPERTIES
  SKIP_RETURN_CODE 77
  WORKING_DIRECTORY "$<TARGET_FILE_DIR:game_runtime_selftest>")

# ---------------------------------------------------------------------------
# G13: xcrdapi. The console's DirectStorage, driven through the exported ABI:
# DStorageGetFactory by name, then the returned IDStorageFactoryX2's slots by
# index. Slot order is asserted behaviourally against the console header's own
# declaration (slot 4 opens a file, slot 8 takes the staging-buffer enum), the
# refused slots must refuse by name with the out pointer nulled, and OpenFile /
# GetHandle are checked against a real file's real bytes. Needs no GPU and no
# console. SKIPs (77) when the shim DLL is not built.
# ---------------------------------------------------------------------------
add_executable(xcrdapi_selftest "${_t}/xcrdapi_selftest.cpp")
scarab_configure_exe(xcrdapi_selftest)

add_test(NAME G13_xcrdapi
  COMMAND ${_launch} "$<TARGET_FILE:xcrdapi_selftest>" "$<TARGET_FILE:xcrdapi>")
set_tests_properties(G13_xcrdapi PROPERTIES
  SKIP_RETURN_CODE 77
  WORKING_DIRECTORY "$<TARGET_FILE_DIR:xcrdapi_selftest>")

# ---------------------------------------------------------------------------
# G18: game input. Not a DLL test: the shim is compiled into this binary with
# SCARAB_GAMEINPUT_TEST so the test can drive a pad without hardware, and every
# call goes through the published vtable position. Assertions: the reading's
# shape (kind, 6 axes, 14 buttons), the state round-trip, next/previous/temporal
# direction against the sample history, a reading callback firing on a change and
# stopping when stopped, and a non-gamepad kind refusing instead of pretending.
# ---------------------------------------------------------------------------
add_executable(gameinput_selftest "${_t}/gameinput_selftest.cpp")
target_link_libraries(gameinput_selftest PRIVATE kernel32 user32)
scarab_configure_exe(gameinput_selftest)

add_test(NAME G18_gameinput
  COMMAND ${_launch} "$<TARGET_FILE:gameinput_selftest>")
set_tests_properties(G18_gameinput PROPERTIES
  WORKING_DIRECTORY "$<TARGET_FILE_DIR:gameinput_selftest>")

# ---------------------------------------------------------------------------
# G19: audio (chad / XDSP). The shim is compiled into this binary, so the test
# drives the same code the DLL ships: connect/activate/submit/deactivate/
# disconnect, each documented invalid parameter refused by name, the buffer rules
# (inside the memory registered at connect, 16-byte aligned) enforced, the
# sequence numbers and status block advancing, silence in the output block as the
# stated divergence, and stale handles refused instead of dereferenced.
# ---------------------------------------------------------------------------
add_executable(audio_selftest "${_t}/audio_selftest.cpp")
target_link_libraries(audio_selftest PRIVATE kernel32)
scarab_configure_exe(audio_selftest)

add_test(NAME G19_audio
  COMMAND ${_launch} "$<TARGET_FILE:audio_selftest>")
set_tests_properties(G19_audio PROPERTIES
  WORKING_DIRECTORY "$<TARGET_FILE_DIR:audio_selftest>")

# ---------------------------------------------------------------------------
# G14: console-mount. The console drive letters onto host directories. A path
# must be rewritten only when it names a mounted console letter, and handed on
# untouched otherwise: a host path silently rewritten opens the wrong file, and
# a console path silently passed through is what made the title's own assert
# unattributable in the first place.
# ---------------------------------------------------------------------------
add_executable(console_mount_selftest "${_t}/console_mount_selftest.cpp")
target_link_libraries(console_mount_selftest PRIVATE scarab_console_mount kernel32)
scarab_configure_exe(console_mount_selftest)

add_test(NAME G14_console_mount
  COMMAND ${_launch} "$<TARGET_FILE:console_mount_selftest>")
set_tests_properties(G14_console_mount PROPERTIES
  WORKING_DIRECTORY "$<TARGET_FILE_DIR:console_mount_selftest>")

# ---------------------------------------------------------------------------
# G20: build identity. The launcher bakes the commit it was built from into
# itself (tools/gen_build_info.py), so a report from a title run names its
# build. This gate proves the baked value is true: the generated header agrees
# with the checkout (sha and dirty flag), and `scarab_launch --version` reads
# the same sha back out of the running binary. SKIPs (77) with no git checkout,
# which has no commit to name.
# ---------------------------------------------------------------------------
add_test(NAME G20_build_identity
  COMMAND "${SCARAB_PYTHON}" "${_t}/test_build_info.py" "${_launch}"
          "${SCARAB_BUILD_INFO_HEADER}" "$<TARGET_FILE:scarab_launch>")
set_tests_properties(G20_build_identity PROPERTIES
  SKIP_RETURN_CODE 77
  WORKING_DIRECTORY "$<TARGET_FILE_DIR:scarab_launch>")

# ---------------------------------------------------------------------------
# G21 / G22: the FSSM per-stage record -- the code span, and the root parameters
# and used resources that say where a console shader's bindings arrive. G21 builds
# its own payloads and asserts every malformed one is refused by name; G22 diffs
# the C++ decoder against the Python reference (tools/fssm_record.py) over the
# corpus, so a port that drifts a field offset fails instead of passing quietly.
# ---------------------------------------------------------------------------
add_executable(shader_record_test "${_t}/shader_record_test.cpp")
target_link_libraries(shader_record_test PRIVATE scarab_shader_chain kernel32)
scarab_configure_exe(shader_record_test)

add_test(NAME G21_shader_record
  COMMAND ${_launch} "$<TARGET_FILE:shader_record_test>")
set_tests_properties(G21_shader_record PROPERTIES
  WORKING_DIRECTORY "$<TARGET_FILE_DIR:shader_record_test>")

add_test(NAME G22_record_parity
  COMMAND "${SCARAB_PYTHON}" "${_t}/fssm_record_parity.py" "${_launch}"
          "$<TARGET_FILE:shader_record_test>" "${SCARAB_ARTIFACTS}/shaders")
set_tests_properties(G22_record_parity PROPERTIES
  SKIP_RETURN_CODE 77
  TIMEOUT 600
  WORKING_DIRECTORY "$<TARGET_FILE_DIR:shader_record_test>")

# ---------------------------------------------------------------------------
# G23 / G24: the instruction stream as an IR with a control-flow graph -- the
# representation Phase C needs before the emitter can grow past a handful of
# opcodes (docs/plans/2026-12-01-shader-translation-layer.md). G23 builds its own
# streams from real gfx10 encodings and asserts the decoded operands, the implicit
# registers, the block structure and every refusal by name. G24 diffs the C++ IR
# against the independent Python boundary model over the corpus, instruction for
# instruction, so the two cannot silently disagree about where an instruction ends.
# ---------------------------------------------------------------------------
add_executable(shader_ir_test "${_t}/shader_ir_test.cpp")
target_link_libraries(shader_ir_test PRIVATE scarab_shader_chain kernel32)
scarab_configure_exe(shader_ir_test)

add_test(NAME G23_shader_ir
  COMMAND ${_launch} "$<TARGET_FILE:shader_ir_test>")
set_tests_properties(G23_shader_ir PROPERTIES
  WORKING_DIRECTORY "$<TARGET_FILE_DIR:shader_ir_test>")

add_test(NAME G24_ir_corpus
  COMMAND "${SCARAB_PYTHON}" "${_t}/shader_ir_check.py" "${_launch}"
          "$<TARGET_FILE:shader_ir_test>" "${SCARAB_ARTIFACTS}/rdna2/rdna2")
set_tests_properties(G24_ir_corpus PROPERTIES
  SKIP_RETURN_CODE 77
  TIMEOUT 600
  WORKING_DIRECTORY "$<TARGET_FILE_DIR:shader_ir_test>")

# ---------------------------------------------------------------------------
# G26: resource tracing -- each descriptor a shader reads, joined to the root
# parameter that carries it (Phase C3). The join key (root_slot plus root_type,
# because several entries share a slot) is measured, not assumed; the C++ half
# builds its own payloads and asserts the rule, and the corpus half asserts that
# every used resource in a corpus sample resolves.
# ---------------------------------------------------------------------------
add_executable(shader_resource_test "${_t}/shader_resource_test.cpp")
target_link_libraries(shader_resource_test PRIVATE scarab_shader_chain kernel32)
scarab_configure_exe(shader_resource_test)

add_test(NAME G26_resource_trace
  COMMAND ${_launch} "$<TARGET_FILE:shader_resource_test>")
set_tests_properties(G26_resource_trace PROPERTIES
  WORKING_DIRECTORY "$<TARGET_FILE_DIR:shader_resource_test>")

add_test(NAME G26_resource_corpus
  COMMAND "${SCARAB_PYTHON}" "${_t}/shader_resource_check.py" "${_launch}"
          "$<TARGET_FILE:shader_resource_test>" "${SCARAB_ARTIFACTS}/shaders")
set_tests_properties(G26_resource_corpus PROPERTIES
  SKIP_RETURN_CODE 77
  TIMEOUT 600
  WORKING_DIRECTORY "$<TARGET_FILE_DIR:shader_resource_test>")

# ---------------------------------------------------------------------------
# G25: the EXEC guard on every instruction -- Phase C2's first half. Until the
# guard is known, EXEC cannot be removed: a lane-masked instruction under a mask
# needs a per-lane guard, and one whose guard cannot be decided must be refused
# rather than emitted unguarded. The gate builds real gfx10 streams, checks the
# classification (FULL / MASKED / UNKNOWN) and every refusal by name.
# ---------------------------------------------------------------------------
add_executable(shader_structure_test "${_t}/shader_structure_test.cpp")
target_link_libraries(shader_structure_test PRIVATE scarab_shader_chain kernel32)
scarab_configure_exe(shader_structure_test)

add_test(NAME G25_guard_analysis
  COMMAND ${_launch} "$<TARGET_FILE:shader_structure_test>")
set_tests_properties(G25_guard_analysis PROPERTIES
  WORKING_DIRECTORY "$<TARGET_FILE_DIR:shader_structure_test>")

add_test(NAME G25_guard_corpus
  COMMAND "${SCARAB_PYTHON}" "${_t}/guard_analysis_check.py" "${_launch}"
          "$<TARGET_FILE:shader_structure_test>" "${SCARAB_ARTIFACTS}/rdna2/rdna2")
set_tests_properties(G25_guard_corpus PROPERTIES
  SKIP_RETURN_CODE 77
  TIMEOUT 600
  WORKING_DIRECTORY "$<TARGET_FILE_DIR:shader_structure_test>")

