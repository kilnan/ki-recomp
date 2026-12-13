cmake_minimum_required(VERSION 3.20)
project(ki_recomp LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Original game data never lives in the repository. The extracted code image
# (see tools/extract_game_code.sh) is an input of the build.
set(KI_CODE_IMAGE "${CMAKE_SOURCE_DIR}/data/kipack-out/rom-0.bin" CACHE FILEPATH
    "KI 1 L1.5D game code image (rom-0, loaded at 0x88000000)")
set(KI_CODE_IMAGE_SHA1 "ed875b9f2a0d1bccf79ff63189c37488ee718659" CACHE STRING
    "expected SHA1 of KI_CODE_IMAGE")
set(KI_DATA_IMAGES "${CMAKE_SOURCE_DIR}/data/kipack-out/rom-1.bin@88033900;${CMAKE_SOURCE_DIR}/data/kipack-out/rom-2.bin@88033880"
    CACHE STRING "read-only data images (FILE@VRAM) the translator reads jump tables from")
set(KI_FUNCTIONS "8802d560;8802d774;880176f0;8801a1e8;8802d694;8802dc94;880274c8;8801905c;880107a8;880123d4;88011dac;88010d8c;88010d78;88010da8" CACHE STRING "semicolon-separated guest functions to recompile")
set(KI_PYTHON "${CMAKE_SOURCE_DIR}/.venv/bin/python" CACHE FILEPATH "Python with rabbitizer installed")

if(MSVC)
  add_compile_options(/W4)
else()
  add_compile_options(-Wall -Wextra -Wno-unused-label)
endif()
if(MINGW)
  # x86-64 Windows: SSE4.2 and POPCNT (x86-64-v2: Intel from 2008, AMD from
  # 2011), so std::floor is one instruction instead of a call. The HD floors use
  # it for every pixel; the sky stage draws 20% faster, pictures bit for bit the
  # same (no FMA). MSYS2 leaves CMAKE_SYSTEM_PROCESSOR empty: ask the compiler.
  include(CheckCXXCompilerFlag)
  check_cxx_compiler_flag(-march=x86-64-v2 KI_HAS_X86_64_V2)
  if(KI_HAS_X86_64_V2)
    add_compile_options(-march=x86-64-v2)
  endif()
endif()
if(MINGW)
  # Windows (mingw-w64, see tools/windows/): the C++ runtime is linked in, so
  # the executables need no DLL but SDL2.dll; the stack is as large as the
  # main thread's on macOS and Linux (the Windows default is 1 MB).
  add_link_options(-static -Wl,--stack,8388608)
endif()

# ADSP-2105 core for the DCS sound board, derived from MAME (BSD-3-Clause, see third_party/adsp2100).
add_library(adsp2105 STATIC third_party/adsp2100/adsp2105.cpp)
target_include_directories(adsp2105 PUBLIC third_party/adsp2100)
if(NOT MSVC)
  target_compile_options(adsp2105 PRIVATE -Wno-sign-compare -O2)
endif()

add_library(ki_runtime STATIC runtime/src/runtime.cpp runtime/src/kinst_board.cpp runtime/src/dcs.cpp)
target_include_directories(ki_runtime PUBLIC runtime/include)
target_link_libraries(ki_runtime PUBLIC adsp2105)

# A recompiled-code library defines the function table (ki::kFunctionTable) that
# the runtime looks entries up in, so the two static libraries depend on each
# other. Single-pass linkers (GNU ld) need the code library again after the
# runtime; Apple's linker does not mind.
function(ki_code_library target)
  target_link_libraries(${target} PUBLIC ki_runtime)
  if(NOT APPLE)
    target_link_libraries(${target} INTERFACE "$<TARGET_FILE:${target}>")
  endif()
endfunction()

set(GEN_DIR "${CMAKE_BINARY_DIR}/gen")
set(GEN_SRC "${GEN_DIR}/recompiled.cpp")
set(func_args "")
foreach(f IN LISTS KI_FUNCTIONS)
  list(APPEND func_args --func ${f})
endforeach()
set(data_deps "")
foreach(d IN LISTS KI_DATA_IMAGES)
  list(APPEND func_args --data ${d})
  string(REGEX REPLACE "@[0-9a-fA-F]+$" "" d_file "${d}")
  list(APPEND data_deps "${d_file}")
endforeach()
add_custom_command(
  OUTPUT "${GEN_SRC}" "${GEN_DIR}/recompiled.lst"
  COMMAND ${CMAKE_COMMAND} -E make_directory "${GEN_DIR}"
  COMMAND "${KI_PYTHON}" "${CMAKE_SOURCE_DIR}/tools/kirecomp/kirecomp.py"
          --image "${KI_CODE_IMAGE}" --vram 88000000 --expect-sha1 ${KI_CODE_IMAGE_SHA1}
          ${func_args} --no-timing --out "${GEN_SRC}" --listing "${GEN_DIR}/recompiled.lst"
  DEPENDS "${CMAKE_SOURCE_DIR}/tools/kirecomp/kirecomp.py" "${KI_CODE_IMAGE}" ${data_deps}
  COMMENT "Recompiling guest functions: ${KI_FUNCTIONS}"
  VERBATIM)

add_library(ki_recompiled STATIC "${GEN_SRC}")
ki_code_library(ki_recompiled)

add_executable(compare_case tests/compare_case.cpp)
target_link_libraries(compare_case PRIVATE ki_recompiled)

# Runtime self-test with synthetic values only (no game data needed).
add_executable(runtime_selftest tests/runtime_selftest.cpp tests/empty_function_table.cpp)
target_link_libraries(runtime_selftest PRIVATE ki_runtime)

enable_testing()
add_test(NAME runtime_selftest COMMAND runtime_selftest)
file(GLOB _cases LIST_DIRECTORIES true "${CMAKE_SOURCE_DIR}/traces/poc/*")
foreach(case_dir IN LISTS _cases)
  if(IS_DIRECTORY "${case_dir}" AND EXISTS "${case_dir}/exit_regs.txt")
    get_filename_component(case_name "${case_dir}" NAME)
    add_test(NAME "poc_${case_name}" COMMAND compare_case "${case_dir}")
  endif()
endforeach()

# ---- whole program -------------------------------------------------------------
# Every entry point the translator can find (jal targets, code pointers in the
# data images) plus the entry and the exception handler, split into
# KI_SPLIT units so they compile in parallel. With cycle accounting and
# interrupt polling, for running on the board model.
option(KI_BUILD_FULL "build the whole-program executable ki_run" ON)
if(KI_BUILD_FULL)
  set(KI_SPLIT 16 CACHE STRING "number of generated translation units for the whole program")
  # Return sites that mid-game snapshots (tools/mame_snapshot.py) continue at
  # after their entry function returns: in the main loop after the per-frame
  # call at 0x880007e0, after the dispatcher call at 0x8800099c, and in the
  # main loop at 0x8802aa24 after its call to 0x88003e08.
  set(KI_EXTRA_ENTRIES "880007e8;880009a4;8802af78;88000694" CACHE STRING "additional entry points for the whole program")
  set(extra_args "")
  foreach(e IN LISTS KI_EXTRA_ENTRIES)
    list(APPEND extra_args --func ${e})
  endforeach()
  # Recompiled functions replaced by hand-written code in src/overrides/ (the
  # translation stays available as func_<addr>_original).
  set(KI_OVERRIDES "880107a8;8800e188;88018c98;88030b9c;88023008;8802309c;8803108c;8801aa00;8801aaf0;8801abe0;8801ad14;8801ae48;8801af80;8801b9ac;8801baec;8801bc28;8801bd68;8801c740;8801c820;8801c900;8801ca10;8801cb1c;8801cc30;8800c598;880250f4;8800153c" CACHE STRING "functions provided by src/overrides")
  set(KI_OVERRIDE_SOURCES src/overrides/sprites.cpp src/overrides/fight.cpp)
  set(override_args "")
  foreach(o IN LISTS KI_OVERRIDES)
    list(APPEND override_args --override ${o})
  endforeach()
  set(FULL_DIR "${CMAKE_BINARY_DIR}/gen_full")
  set(full_srcs "${FULL_DIR}/recompiled_table.cpp")
  math(EXPR last "${KI_SPLIT} - 1")
  foreach(k RANGE ${last})
    list(APPEND full_srcs "${FULL_DIR}/recompiled_${k}.cpp")
  endforeach()
  set(data_args "")
  foreach(d IN LISTS KI_DATA_IMAGES)
    list(APPEND data_args --data ${d})
  endforeach()
  add_custom_command(
    OUTPUT ${full_srcs} "${FULL_DIR}/recompiled.h"
    COMMAND "${KI_PYTHON}" "${CMAKE_SOURCE_DIR}/tools/kirecomp/kirecomp.py"
            --image "${KI_CODE_IMAGE}" --vram 88000000 --expect-sha1 ${KI_CODE_IMAGE_SHA1} ${data_args}
            --func 88000000 --func 880266c8 ${extra_args} --discover --discover-pointers ${override_args}
            --out-dir "${FULL_DIR}" --split ${KI_SPLIT}
    DEPENDS "${CMAKE_SOURCE_DIR}/tools/kirecomp/kirecomp.py" "${KI_CODE_IMAGE}" ${data_deps}
    COMMENT "Recompiling the whole program"
    VERBATIM)
  add_library(ki_full_code STATIC ${full_srcs} ${KI_OVERRIDE_SOURCES})
  target_include_directories(ki_full_code PRIVATE "${FULL_DIR}")
  ki_code_library(ki_full_code)
  # The huge dispatch functions make -O2 very slow to compile; -O1 is enough for now.
  if(NOT MSVC)
    target_compile_options(ki_full_code PRIVATE -O1 -Wno-unused-parameter)
  endif()
  if(MINGW)
    target_compile_options(ki_full_code PRIVATE -Wa,-mbig-obj)  # more sections than plain COFF allows
  endif()
  # The boot EPROM's own code (reset vector, hardware init, the decompressor
  # that unpacks the game into DRAM), so the program can start from the
  # player's ROM instead of a MAME snapshot (ki_run/ki_play --boot rom).
  set(KI_BOOT_ROM_IMAGE "${CMAKE_SOURCE_DIR}/data/roms/kinst/ki-l15d.u98" CACHE FILEPATH
      "KI 1 boot EPROM U98, L1.5D (the code at its start runs at 0xbfc00000)")
  set(KI_BOOT_ROM_SHA1 "607394d4ba1713f38c2cb5159303cace9cde991e" CACHE STRING "expected SHA1 of KI_BOOT_ROM_IMAGE")
  set(BOOT_GEN "${CMAKE_BINARY_DIR}/gen_boot/boot_recompiled.cpp")
  add_custom_command(
    OUTPUT "${BOOT_GEN}"
    COMMAND "${KI_PYTHON}" "${CMAKE_SOURCE_DIR}/tools/kirecomp/kirecomp.py"
            --image "${KI_BOOT_ROM_IMAGE}" --vram bfc00000 --alias 9fc00000 --code-size 0xe48
            --expect-sha1 ${KI_BOOT_ROM_SHA1} --func bfc00000 --discover --jr-ra-jumps
            --table-symbol kBootFunctionTable --out "${BOOT_GEN}"
    DEPENDS "${CMAKE_SOURCE_DIR}/tools/kirecomp/kirecomp.py" "${KI_BOOT_ROM_IMAGE}"
    COMMENT "Recompiling the boot ROM"
    VERBATIM)
  add_library(ki_boot_rom_code STATIC "${BOOT_GEN}")
  ki_code_library(ki_boot_rom_code)
  if(NOT MSVC)
    target_compile_options(ki_boot_rom_code PRIVATE -O1 -Wno-unused-parameter)
  endif()

  # compare_case against the whole program and the board model (for captures of
  # functions that call other code or touch I/O).
  add_executable(compare_full tests/compare_case.cpp)
  target_compile_definitions(compare_full PRIVATE KI_COMPARE_FULL)
  target_link_libraries(compare_full PRIVATE ki_full_code)

  # Same program generated with a per-instruction trace hook (lockstep debugging).
  option(KI_BUILD_TRACE "build ki_run_trace" OFF)
  if(KI_BUILD_TRACE)
    set(TRACE_DIR "${CMAKE_BINARY_DIR}/gen_trace")
    set(trace_srcs "${TRACE_DIR}/recompiled_table.cpp")
    foreach(k RANGE ${last})
      list(APPEND trace_srcs "${TRACE_DIR}/recompiled_${k}.cpp")
    endforeach()
    add_custom_command(
      OUTPUT ${trace_srcs} "${TRACE_DIR}/recompiled.h"
      COMMAND "${KI_PYTHON}" "${CMAKE_SOURCE_DIR}/tools/kirecomp/kirecomp.py"
              --image "${KI_CODE_IMAGE}" --vram 88000000 --expect-sha1 ${KI_CODE_IMAGE_SHA1} ${data_args}
              --func 88000000 --func 880266c8 ${extra_args} --discover --discover-pointers --trace ${override_args}
              --out-dir "${TRACE_DIR}" --split ${KI_SPLIT}
      DEPENDS "${CMAKE_SOURCE_DIR}/tools/kirecomp/kirecomp.py" "${KI_CODE_IMAGE}" ${data_deps}
      COMMENT "Recompiling the whole program with trace hooks"
      VERBATIM)
    add_library(ki_trace_code STATIC ${trace_srcs} ${KI_OVERRIDE_SOURCES})
    target_include_directories(ki_trace_code PRIVATE "${TRACE_DIR}")
    ki_code_library(ki_trace_code)
    if(NOT MSVC)
      target_compile_options(ki_trace_code PRIVATE -O1 -Wno-unused-parameter)
    endif()
    add_executable(ki_run_trace src/ki_run.cpp src/ki_boot.cpp src/ki_fight.cpp src/ki_sprites.cpp)
    target_link_libraries(ki_run_trace PRIVATE ki_boot_rom_code ki_trace_code)
  endif()

  # Reading the player's MAME set directly: kinst.chd through libchdr
  # (BSD-3-Clause), kinst.zip through the miniz it bundles (MIT). Fetched at a
  # fixed revision; not part of this repository.
  option(KI_WITH_CHD "read kinst.chd and kinst.zip directly (fetches libchdr)" ON)
  if(KI_WITH_CHD)
    include(FetchContent)
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
    set(CHDR_WANT_TESTS OFF CACHE BOOL "" FORCE)
    set(MINIZ_ARCHIVE_APIS ON CACHE BOOL "" FORCE)
    set(MINIZ_STDIO ON CACHE BOOL "" FORCE)
    FetchContent_Declare(libchdr
      GIT_REPOSITORY https://github.com/rtissera/libchdr.git
      GIT_TAG 607694ca0812edfc9cc2030c64634fc2393668de)  # 2026-09-27
    FetchContent_MakeAvailable(libchdr)
    if(NOT MSVC)
      target_compile_options(chdr-static PRIVATE -w)
      target_compile_options(miniz PRIVATE -w)
    endif()
    add_library(ki_hd STATIC src/ki_hd.cpp src/ki_pool.cpp src/ki_sprites.cpp src/ki_model3d.cpp src/ki_model3d_gl.cpp)
    find_package(Threads REQUIRED)
    target_link_libraries(ki_hd PUBLIC ki_runtime miniz Threads::Threads)
    if(APPLE)
      target_link_libraries(ki_hd PUBLIC "-framework OpenGL")  # 3D models on the GPU (ki_model3d_gl.cpp)
    elseif(WIN32)
      target_link_libraries(ki_hd PUBLIC opengl32 gdi32 user32)  # the same through WGL (ki_gl_win32.h)
    endif()
    target_include_directories(ki_hd PRIVATE "${libchdr_SOURCE_DIR}/deps/miniz-3.1.2")
    add_library(ki_files STATIC src/ki_files.cpp)
    target_link_libraries(ki_files PUBLIC chdr-static miniz)
    target_include_directories(ki_files PRIVATE "${libchdr_SOURCE_DIR}/include"
                               "${libchdr_SOURCE_DIR}/deps/miniz-3.1.2")
  endif()

  add_library(ki_boot STATIC src/ki_boot.cpp src/ki_fight.cpp)
  target_link_libraries(ki_boot PUBLIC ki_boot_rom_code ki_runtime)
  if(KI_WITH_CHD)
    add_executable(ki_run src/ki_run.cpp)
    target_link_libraries(ki_run PRIVATE ki_boot ki_hd ki_full_code)
    target_compile_definitions(ki_run PRIVATE KI_HAVE_HD)
  else()
    add_executable(ki_run src/ki_run.cpp src/ki_sprites.cpp)
    target_link_libraries(ki_run PRIVATE ki_boot ki_full_code)
  endif()

  # DCS model against a MAME capture (tools/mame_dcs_capture.py); not a ctest
  # because the capture is derived from the game and lives in traces/.
  add_executable(dcs_replay tests/dcs_replay.cpp)
  target_link_libraries(dcs_replay PRIVATE ki_boot ki_full_code)
  target_include_directories(dcs_replay PRIVATE src)

  # Windowed player: needs SDL2 (on macOS: brew install sdl2-compat or sdl2).
  find_package(SDL2 CONFIG QUIET)
  if(SDL2_FOUND)
    add_executable(ki_play src/ki_play.cpp src/ki_pad.cpp src/ki_pad_ui.cpp src/ki_console.cpp)
    if(WIN32)
      # A window application (no console), started through SDL's WinMain; the
      # manifest makes file names UTF-8, which is what SDL hands the program.
      set_target_properties(ki_play PROPERTIES WIN32_EXECUTABLE ON)
      enable_language(RC)
      target_sources(ki_play PRIVATE tools/windows/ki_play.rc)
      target_link_libraries(ki_play PRIVATE SDL2::SDL2main)  # before SDL2, which it calls
      # Windows finds DLLs next to the executable, not on CMAKE_PREFIX_PATH:
      # copy SDL2.dll into the build folder so build\ki_play.exe starts from
      # any shell. MSYS2's SDL2 is sdl2-compat, which loads SDL3.dll (and that
      # libiconv-2.dll) from the same folder: copy those too when they are there.
      # Release zips ship the official SDL2.dll instead (tools/package_windows.sh).
      get_target_property(ki_sdl2_dll SDL2::SDL2 IMPORTED_LOCATION_RELEASE)
      if(NOT ki_sdl2_dll)
        get_target_property(ki_sdl2_dll SDL2::SDL2 IMPORTED_LOCATION)
      endif()
      if(ki_sdl2_dll)
        get_filename_component(ki_sdl2_dir "${ki_sdl2_dll}" DIRECTORY)
        set(ki_sdl_dlls "${ki_sdl2_dll}")
        foreach(ki_dll SDL3.dll libiconv-2.dll)
          if(EXISTS "${ki_sdl2_dir}/${ki_dll}")
            list(APPEND ki_sdl_dlls "${ki_sdl2_dir}/${ki_dll}")
          endif()
        endforeach()
        add_custom_command(TARGET ki_play POST_BUILD
          COMMAND ${CMAKE_COMMAND} -E copy_if_different ${ki_sdl_dlls} "$<TARGET_FILE_DIR:ki_play>"
          VERBATIM)
      endif()
    endif()
    target_link_libraries(ki_play PRIVATE SDL2::SDL2)
    if(KI_WITH_CHD)
      target_link_libraries(ki_play PRIVATE ki_files ki_hd)
      target_compile_definitions(ki_play PRIVATE KI_HAVE_FILES KI_HAVE_HD)
    endif()
    # Last, as in ki_run: with a single-pass linker the code library must come
    # after everything that brings the runtime in (see ki_code_library).
    target_link_libraries(ki_play PRIVATE ki_boot ki_full_code)
  else()
    message(STATUS "SDL2 not found: ki_play is not built")
  endif()
endif()
