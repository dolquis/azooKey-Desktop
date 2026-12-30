cmake_minimum_required(VERSION 3.21)

# Match the MSVC launcher below during project()'s /showIncludes detection.
# Otherwise a non-English host can cache a localized dependency prefix while
# the actual build emits English, leaving Ninja with no header dependencies.
set(AZOOKEY_MSVC_VSLANG 1033)
if(CMAKE_HOST_WIN32)
  # Intentionally override the caller's language, including configure diagnostics.
  set(ENV{VSLANG} "${AZOOKEY_MSVC_VSLANG}")
endif()

# --- Compiler cache (sccache/ccache) -----------------------------------------
# Detected before project() so that, on MSVC, we can pick a debug-information
# format compatible with the cache. sccache/ccache cannot cache objects that
# share a PDB (the MSVC /Zi default); embedding debug info in the object
# (/Z7 via CMAKE_MSVC_DEBUG_INFORMATION_FORMAT=Embedded) restores cache hits.
# Opt out with -DAZOOKEY_USE_COMPILER_CACHE=OFF. CI provisions sccache via
# mozilla-actions/sccache-action; when sccache/ccache is absent (e.g. a plain
# local build) this stays a no-op. The Embedded switch is gated to Debug/
# RelWithDebInfo; azookey_project_options gives Release its own /Z7.
option(AZOOKEY_USE_COMPILER_CACHE
       "Use sccache/ccache as the compiler launcher when found on PATH" ON)
if(AZOOKEY_USE_COMPILER_CACHE AND NOT DEFINED CMAKE_CXX_COMPILER_LAUNCHER)
  find_program(AZOOKEY_COMPILER_CACHE NAMES sccache ccache)
  if(AZOOKEY_COMPILER_CACHE AND POLICY CMP0141)
    cmake_policy(SET CMP0141 NEW)
    set(CMAKE_MSVC_DEBUG_INFORMATION_FORMAT
        "$<$<CONFIG:Debug,RelWithDebInfo>:Embedded>")
  endif()
endif()

# C compiles the vendored SQLite amalgamation (learning/CMakeLists.txt).
project(azooKeyDesktopWindowsMvp LANGUAGES C CXX)

# clang-cl identifies as Clang but uses the MSVC ABI and linker conventions.
set(AZOOKEY_CLANG_CL OFF)
if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND
   CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC")
  set(AZOOKEY_CLANG_CL ON)
endif()

# Emit compile_commands.json in the build dir for clang-tidy and editor tooling
# (gitignored). The committed .clangd points clangd at the separately generated
# build/clangd database.
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Guard on the option too: find_program() caches AZOOKEY_COMPILER_CACHE, so a
# build dir first configured with the cache ON would otherwise keep setting the
# launcher even after re-configuring with -DAZOOKEY_USE_COMPILER_CACHE=OFF.
if(AZOOKEY_USE_COMPILER_CACHE AND AZOOKEY_COMPILER_CACHE)
  set(CMAKE_C_COMPILER_LAUNCHER "${AZOOKEY_COMPILER_CACHE}")
  set(CMAKE_CXX_COMPILER_LAUNCHER "${AZOOKEY_COMPILER_CACHE}")
  message(STATUS "Compiler cache enabled: ${AZOOKEY_COMPILER_CACHE}")
endif()

# Match the language used for /showIncludes detection above during normal Ninja
# builds, which can run outside this CMake process. Keep the compiler output in
# English so Ninja records header dependencies instead of silently storing an
# empty dependency set on non-English Windows hosts. Preserve any existing
# launcher (for example sccache) after the environment wrapper.
#
# sccache's MSVC cache key ignores the checkout path, and a hit replays the
# stored /showIncludes output verbatim. A hit from another checkout therefore
# makes Ninja track that checkout's headers, so header changes here do not
# rebuild those objects. Salt the key per source tree to keep hits local.
if(MSVC)
  set(_azookey_launcher_env "VSLANG=${AZOOKEY_MSVC_VSLANG}")
  if(CMAKE_CXX_COMPILER_LAUNCHER MATCHES "sccache")
    string(SHA1 _azookey_source_key "${CMAKE_SOURCE_DIR}")
    list(APPEND _azookey_launcher_env
         "SCCACHE_C_CUSTOM_CACHE_BUSTER=${_azookey_source_key}")
    unset(_azookey_source_key)
  endif()
  foreach(_azookey_lang IN ITEMS C CXX)
    set(_azookey_existing_launcher
        "${CMAKE_${_azookey_lang}_COMPILER_LAUNCHER}")
    set(CMAKE_${_azookey_lang}_COMPILER_LAUNCHER
        "${CMAKE_COMMAND};-E;env;${_azookey_launcher_env}")
    if(_azookey_existing_launcher)
      list(APPEND CMAKE_${_azookey_lang}_COMPILER_LAUNCHER
           ${_azookey_existing_launcher})
    endif()
  endforeach()
  unset(_azookey_existing_launcher)
endif()

option(AZOOKEY_BUILD_TESTS "Build unit tests" ON)
option(AZOOKEY_BUILD_DICT_TOOLS "Enable offline dictionary build tools" OFF)
option(AZOOKEY_BUILD_BENCH "Build bench tools" ON)
option(AZOOKEY_BUILD_TSF_TIP "Build the Windows TSF TIP and its tests" ON)
option(AZOOKEY_BUILD_RERANKER_DUMPER
       "Build the offline Tiny Reranker candidate dumper (needs llama.cpp)" OFF)
option(AZOOKEY_BUILD_FUZZERS "Build Clang/libFuzzer targets" OFF)
# MSIX Option A（external-location / identity package, M28）では、実行体に
# side-by-side manifest の <msix> 要素を埋め込まないと Add-AppxPackage
# -ExternalLocation で登録しても runtime に package identity が付かない
# （Package.Current が null）。埋め込みは inference-host/CMakeLists.txt が行う。
# MSVC 以外のツールチェーン検証や、identity 無しの実行体が必要な場合は OFF。
option(AZOOKEY_EMBED_MSIX_IDENTITY
       "Embed pkg/msix/azookey_inference_host.exe.manifest into the host executable (MSVC)" ON)
option(AZOOKEY_ENABLE_ASAN "Enable AddressSanitizer for supported targets" OFF)
option(AZOOKEY_ENABLE_UBSAN "Enable UndefinedBehaviorSanitizer for supported targets" OFF)
option(AZOOKEY_ENABLE_TSAN "Enable ThreadSanitizer for supported targets" OFF)
option(AZOOKEY_ENABLE_MSVC_ANALYZE "Run MSVC /analyze on the first-party targets" OFF)
option(AZOOKEY_ENABLE_COVERAGE
       "Enable Clang source-based coverage instrumentation for supported targets" OFF)

if(AZOOKEY_BUILD_FUZZERS AND NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  message(FATAL_ERROR
    "AZOOKEY_BUILD_FUZZERS requires a Clang toolchain with libFuzzer support")
endif()
option(AZOOKEY_FETCH_GOOGLETEST
       "Download GoogleTest via FetchContent when it is not found locally" OFF)
option(AZOOKEY_FETCH_LLAMA_CPP
       "Download llama.cpp via FetchContent when no local source tree is provided" OFF)
option(AZOOKEY_FETCH_WIL
       "Download WIL via FetchContent for Windows RAII helpers" OFF)
option(AZOOKEY_FETCH_ONNXRUNTIME
       "Download the pinned ONNX Runtime prebuilt for the neural reranker (Windows)" OFF)
option(AZOOKEY_REQUIRE_ONNXRUNTIME
       "Fail to configure without ONNX Runtime; the release presets set this" OFF)
set(AZOOKEY_LLAMA_CPP_SOURCE_DIR "" CACHE PATH
    "Path to an existing llama.cpp source tree to add_subdirectory")
set(AZOOKEY_WIL_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/wil" CACHE PATH
    "Path to an existing WIL source tree to add_subdirectory")
set(AZOOKEY_LLAMA_CPP_GIT_TAG
    "7fe450e19305b828c199d602c23a8337aaa1f03b" CACHE STRING
    "Pinned llama.cpp revision used when AZOOKEY_FETCH_LLAMA_CPP is ON")
set(AZOOKEY_WIL_GIT_TAG
    "cbf677fb0a942557d08fd129f4c106a76247b2ec" CACHE STRING
    "Pinned WIL revision used when AZOOKEY_FETCH_WIL is ON")
set(AZOOKEY_BACKEND "cpu" CACHE STRING "Default inference backend: cpu, cuda or vulkan")
set_property(CACHE AZOOKEY_BACKEND PROPERTY STRINGS cpu cuda vulkan)

if(NOT AZOOKEY_BACKEND MATCHES "^(cpu|cuda|vulkan)$")
  message(FATAL_ERROR "AZOOKEY_BACKEND must be 'cpu', 'cuda' or 'vulkan'")
endif()

function(azookey_add_llama_cpp)
  # Keep the CPU backend available for explicit CPU requests and GPU failures.
  set(GGML_CPU ON CACHE BOOL "" FORCE)
  if(AZOOKEY_BACKEND STREQUAL "vulkan")
    set(GGML_VULKAN ON CACHE BOOL "" FORCE)
  else()
    set(GGML_VULKAN OFF CACHE BOOL "" FORCE)
  endif()
  # llama.cpp and ggml do not link azookey_project_options. Scope the MSVC
  # hardening flags to their subdirectory so every third-party object that is
  # linked into the host receives CFG. Spectre instrumentation is MSVC-only.
  if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
    string(APPEND CMAKE_C_FLAGS " /guard:cf /Qspectre")
    string(APPEND CMAKE_CXX_FLAGS " /guard:cf /Qspectre")
  elseif(AZOOKEY_CLANG_CL)
    # The root project enables C as well, so C's flags are initialized here.
    # Should C ever be enabled later instead, do not shadow
    # CMAKE_C_FLAGS_INIT (including toolchain diagnostics) with a normal
    # CMAKE_C_FLAGS variable before C's flags have been initialized.
    if(CMAKE_C_COMPILER_LOADED OR DEFINED CMAKE_C_FLAGS)
      string(APPEND CMAKE_C_FLAGS " /guard:cf")
    else()
      string(APPEND CMAKE_C_FLAGS_INIT " /guard:cf")
    endif()
    string(APPEND CMAKE_CXX_FLAGS " /guard:cf")
  endif()

  if(AZOOKEY_LLAMA_CPP_SOURCE_DIR)
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
    set(LLAMA_BUILD_COMMON OFF CACHE BOOL "" FORCE)
    set(LLAMA_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(LLAMA_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
    set(LLAMA_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(LLAMA_BUILD_SERVER OFF CACHE BOOL "" FORCE)
    set(LLAMA_CURL OFF CACHE BOOL "" FORCE)
    set(GGML_RPC OFF CACHE BOOL "" FORCE)
    set(GGML_NATIVE OFF CACHE BOOL "" FORCE)
    set(GGML_CUDA OFF CACHE BOOL "" FORCE)
    add_subdirectory("${AZOOKEY_LLAMA_CPP_SOURCE_DIR}"
                     "${CMAKE_BINARY_DIR}/_deps/llama.cpp-build"
                     EXCLUDE_FROM_ALL)
  elseif(AZOOKEY_FETCH_LLAMA_CPP)
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
    set(LLAMA_BUILD_COMMON OFF CACHE BOOL "" FORCE)
    set(LLAMA_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(LLAMA_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
    set(LLAMA_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(LLAMA_BUILD_SERVER OFF CACHE BOOL "" FORCE)
    set(LLAMA_CURL OFF CACHE BOOL "" FORCE)
    set(GGML_RPC OFF CACHE BOOL "" FORCE)
    set(GGML_NATIVE OFF CACHE BOOL "" FORCE)
    set(GGML_CUDA OFF CACHE BOOL "" FORCE)
    include(FetchContent)
    FetchContent_Declare(
      llama_cpp
      GIT_REPOSITORY https://github.com/ggml-org/llama.cpp.git
      GIT_TAG        ${AZOOKEY_LLAMA_CPP_GIT_TAG}
      GIT_PROGRESS   TRUE
    )
    FetchContent_MakeAvailable(llama_cpp)
  endif()
endfunction()

# ARM64（Windows on Arm）ターゲットの ggml フラグ。正典は
# docs/copilot-pc-backend-spec.md §8.2。
#
# GGML_NATIVE=ON はビルドホストの CPU を検出して -march=native 相当を当てるため、
# x64 ホストから ARM64 をクロスビルドすると x64 の機能を誤検出する。クロス／ネイティブの
# 双方で OFF に固定し、ARM の機能は明示フラグで与える。
#
# ベースライン ISA は ARMv8.2-A + dotprod とする。dotprod は Snapdragon X /
# Neoverse N1(Ampere Altra) / Cobalt(N2) いずれも備える。i8mm は ARMv8.2〜v8.5 で
# 任意であり、焼き込むと非搭載機で illegal instruction になるため入れない。
#
# CMAKE_SYSTEM_PROCESSOR は cmake/toolchains/win-arm64-clang.cmake が ARM64 に固定する。
# toolchain file なしではホスト値（Windows では AMD64）に追従し、この分岐が無音で
# スキップされる。判定結果は configure ログから確認できるよう STATUS に出す。
if(CMAKE_SYSTEM_PROCESSOR MATCHES "ARM64|aarch64")
  set(GGML_NATIVE OFF CACHE BOOL "" FORCE)
  set(GGML_CPU_ARM_ARCH "armv8.2-a+dotprod" CACHE STRING "")
  message(STATUS "azooKey ARM64 target: CMAKE_SYSTEM_PROCESSOR=${CMAKE_SYSTEM_PROCESSOR}")
  message(STATUS "azooKey ARM64 target: GGML_NATIVE=${GGML_NATIVE}")
  message(STATUS "azooKey ARM64 target: GGML_CPU_ARM_ARCH=${GGML_CPU_ARM_ARCH}")
else()
  message(STATUS
    "azooKey non-ARM64 target: CMAKE_SYSTEM_PROCESSOR=${CMAKE_SYSTEM_PROCESSOR}; "
    "ARM baseline ISA flags are not applied")
endif()

set(AZOOKEY_WITH_LLAMA_CPP OFF)
azookey_add_llama_cpp()

if(TARGET llama)
  set(AZOOKEY_WITH_LLAMA_CPP ON)
else()
  if(AZOOKEY_BACKEND STREQUAL "vulkan")
    message(FATAL_ERROR "Vulkan requires AZOOKEY_LLAMA_CPP_SOURCE_DIR or AZOOKEY_FETCH_LLAMA_CPP=ON")
  endif()
  message(STATUS
    "llama.cpp target not available; Zenzai loader uses no-egress mock runtime. "
    "Set AZOOKEY_LLAMA_CPP_SOURCE_DIR or AZOOKEY_FETCH_LLAMA_CPP=ON for real loads.")
endif()

if(WIN32)
  set(WIL_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(WIL_BUILD_PACKAGING OFF CACHE BOOL "" FORCE)
  if(EXISTS "${AZOOKEY_WIL_SOURCE_DIR}/CMakeLists.txt")
    add_subdirectory("${AZOOKEY_WIL_SOURCE_DIR}"
                     "${CMAKE_BINARY_DIR}/_deps/wil-build"
                     EXCLUDE_FROM_ALL)
  elseif(AZOOKEY_FETCH_WIL)
    include(FetchContent)
    FetchContent_Declare(
      wil
      GIT_REPOSITORY https://github.com/microsoft/wil.git
      GIT_TAG        ${AZOOKEY_WIL_GIT_TAG}
      GIT_PROGRESS   TRUE
    )
    FetchContent_MakeAvailable(wil)
  else()
    message(FATAL_ERROR
      "WIL source not found at '${AZOOKEY_WIL_SOURCE_DIR}'. "
      "Run 'git submodule update --init third_party/wil' or configure with "
      "-DAZOOKEY_FETCH_WIL=ON.")
  endif()
endif()

set(AZOOKEY_ONNXRUNTIME_DIR "")
if(AZOOKEY_FETCH_ONNXRUNTIME)
  include(cmake/OnnxRuntime.cmake)
  azookey_fetch_onnxruntime()
elseif(AZOOKEY_REQUIRE_ONNXRUNTIME)
  message(FATAL_ERROR "This preset ships ONNX Runtime; configure with AZOOKEY_FETCH_ONNXRUNTIME=ON")
else()
  message(STATUS
    "ONNX Runtime not fetched; the tiny reranker reports load_failed. "
    "Set AZOOKEY_FETCH_ONNXRUNTIME=ON for real inference on Windows.")
endif()

add_library(azookey_project_options INTERFACE)
target_compile_features(azookey_project_options INTERFACE cxx_std_20)
target_compile_options(azookey_project_options INTERFACE
  $<$<CXX_COMPILER_ID:MSVC>:/utf-8 /permissive- /EHsc /Zc:__cplusplus /sdl /guard:cf /Qspectre>
  $<$<BOOL:${AZOOKEY_CLANG_CL}>:/utf-8 /EHsc /guard:cf>
  # Line information for azookey_release_symbols. /Z7 keeps it in the object, which
  # sccache can cache; it adds a section per function, so large files need /bigobj.
  # llama.cpp and SQLite are built without it and resolve to function names only.
  $<$<AND:$<CONFIG:Release>,$<OR:$<CXX_COMPILER_ID:MSVC>,$<BOOL:${AZOOKEY_CLANG_CL}>>>:/Z7 /bigobj>
)

# Link-time mitigations are limited to the two native shipping binaries.
# /guard:cf lives in azookey_project_options so project static-library objects
# are instrumented before they are linked into these final images.
add_library(azookey_binary_hardening INTERFACE)
target_link_options(azookey_binary_hardening INTERFACE
  $<$<CXX_COMPILER_ID:MSVC>:/GUARD:CF /DYNAMICBASE /NXCOMPAT>
  $<$<AND:$<CXX_COMPILER_ID:MSVC>,$<EQUAL:${CMAKE_SIZEOF_VOID_P},8>>:/HIGHENTROPYVA /CETCOMPAT>
  # Search only the module directory, application directory, and System32.
  # The first two preserve the MSI app-local CRT contract for both the TIP DLL
  # and host executable while excluding the current directory and PATH.
  $<$<CXX_COMPILER_ID:MSVC>:/DEPENDENTLOADFLAG:0xB00>
  $<$<BOOL:${AZOOKEY_CLANG_CL}>:/GUARD:CF /DYNAMICBASE /NXCOMPAT /DEPENDENTLOADFLAG:0xB00>
  $<$<AND:$<BOOL:${AZOOKEY_CLANG_CL}>,$<EQUAL:${CMAKE_SIZEOF_VOID_P},8>>:/HIGHENTROPYVA>
)

# PDBs of the shipped Release binaries, so that a crash dump resolves (DEV-2758).
# /DEBUG turns /OPT:REF and /OPT:ICF off by default; restore them so that the shipped
# code does not change. /PDBALTPATH keeps the build directory out of the binary.
add_library(azookey_release_symbols INTERFACE)
if(MSVC)
  target_link_options(azookey_release_symbols INTERFACE
    "$<$<CONFIG:Release>:/DEBUG;/OPT:REF;/OPT:ICF;/INCREMENTAL:NO;/PDBALTPATH:%_PDB%>")
endif()

if(AZOOKEY_ENABLE_ASAN)
  if(MSVC)
    # The default MSVC Debug flags include /RTC1, which cannot be combined
    # with AddressSanitizer. Preserve the remaining Debug defaults.
    string(REPLACE "/RTC1" "" CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG}")
    target_compile_options(azookey_project_options INTERFACE
      /fsanitize=address)
    target_link_options(azookey_project_options INTERFACE
      /INCREMENTAL:NO)
  elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(azookey_project_options INTERFACE
      -fsanitize=address -fno-omit-frame-pointer)
    target_link_options(azookey_project_options INTERFACE
      -fsanitize=address)
  else()
    message(FATAL_ERROR
      "AZOOKEY_ENABLE_ASAN is unsupported with ${CMAKE_CXX_COMPILER_ID}")
  endif()
endif()

if(AZOOKEY_ENABLE_UBSAN)
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(azookey_project_options INTERFACE
      -fsanitize=undefined -fno-omit-frame-pointer)
    target_link_options(azookey_project_options INTERFACE
      -fsanitize=undefined)
  else()
    message(FATAL_ERROR
      "AZOOKEY_ENABLE_UBSAN is unsupported with ${CMAKE_CXX_COMPILER_ID}")
  endif()
endif()

if(AZOOKEY_ENABLE_TSAN)
  if(AZOOKEY_ENABLE_ASAN)
    message(FATAL_ERROR "AZOOKEY_ENABLE_TSAN cannot be combined with AZOOKEY_ENABLE_ASAN")
  endif()
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU" AND NOT WIN32)
    target_compile_options(azookey_project_options INTERFACE
      -fsanitize=thread -fno-omit-frame-pointer)
    target_link_options(azookey_project_options INTERFACE
      -fsanitize=thread)
  else()
    message(FATAL_ERROR
      "AZOOKEY_ENABLE_TSAN is unsupported with ${CMAKE_CXX_COMPILER_ID} on ${CMAKE_SYSTEM_NAME}")
  endif()
endif()

if(AZOOKEY_ENABLE_COVERAGE)
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_compile_options(azookey_project_options INTERFACE
      -fprofile-instr-generate -fcoverage-mapping)
    target_link_options(azookey_project_options INTERFACE
      -fprofile-instr-generate)
  else()
    message(FATAL_ERROR
      "AZOOKEY_ENABLE_COVERAGE requires a Clang toolchain")
  endif()
endif()

if(AZOOKEY_ENABLE_ASAN AND MSVC)
  if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "windows-asan currently supports x64 builds only")
  endif()
  get_filename_component(AZOOKEY_MSVC_COMPILER_DIR "${CMAKE_CXX_COMPILER}" DIRECTORY)
  set(AZOOKEY_MSVC_ASAN_RUNTIME
      "${AZOOKEY_MSVC_COMPILER_DIR}/clang_rt.asan_dynamic-x86_64.dll")
  if(NOT EXISTS "${AZOOKEY_MSVC_ASAN_RUNTIME}")
    message(FATAL_ERROR
      "MSVC ASan runtime not found next to the compiler: "
      "${AZOOKEY_MSVC_ASAN_RUNTIME}")
  endif()
endif()

add_library(azookey_project_warnings INTERFACE)
# clang-cl reads -Wall as /Wall, which is -Weverything; its /W4 is -Wall -Wextra.
if(MSVC)
  target_compile_options(azookey_project_warnings INTERFACE /W4)
else()
  target_compile_options(azookey_project_warnings INTERFACE -Wall -Wextra -Wpedantic)
endif()
if(AZOOKEY_ENABLE_MSVC_ANALYZE)
  if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
    message(FATAL_ERROR
      "AZOOKEY_ENABLE_MSVC_ANALYZE is unsupported with ${CMAKE_CXX_COMPILER_ID}")
  endif()
  # Headers included with <> (Windows SDK, STL, WIL) are not ours to analyze.
  target_compile_options(azookey_project_warnings INTERFACE
    /analyze /analyze:external- /external:anglebrackets /external:W0)
endif()

if(AZOOKEY_BUILD_TESTS)
  enable_testing()

  # Prefer a system-installed GoogleTest. The network download is opt-in
  # (AZOOKEY_FETCH_GOOGLETEST) so that the default `cmake -S . -B build`
  # still succeeds in no-egress environments; tests are simply skipped with
  # a warning when GoogleTest is unavailable.
  if(AZOOKEY_ENABLE_ASAN AND MSVC AND AZOOKEY_FETCH_GOOGLETEST)
    # A prebuilt GoogleTest may use non-ASan STL annotation settings. Force a
    # source build so GoogleTest and its consumers use the same MSVC flags.
    set(GTest_FOUND FALSE)
  else()
    find_package(GTest QUIET)
  endif()
  if(NOT GTest_FOUND AND AZOOKEY_FETCH_GOOGLETEST)
    set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
    set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
    include(FetchContent)
    FetchContent_Declare(
      googletest
      GIT_REPOSITORY https://github.com/google/googletest.git
      GIT_TAG        v1.18.0
    )
    FetchContent_MakeAvailable(googletest)
  endif()

  if(AZOOKEY_ENABLE_ASAN AND MSVC)
    if(TARGET gtest AND TARGET gtest_main)
      # MSVC's ASan-enabled STL changes iterator-annotation metadata. GoogleTest
      # must use the same setting as its consumers or links fail with LNK2038.
      target_compile_options(gtest PRIVATE /fsanitize=address)
      target_compile_options(gtest_main PRIVATE /fsanitize=address)
    elseif(TARGET GTest::gtest_main)
      message(FATAL_ERROR
        "windows-asan requires GoogleTest built from source with "
        "-DAZOOKEY_FETCH_GOOGLETEST=ON; a non-ASan prebuilt package is incompatible.")
    endif()
  endif()

  if(TARGET GTest::gtest_main)
    include(GoogleTest)
    set(AZOOKEY_GTEST_DISCOVERY_TIMEOUT 60 CACHE STRING
        "Seconds to wait while CMake enumerates GoogleTest cases")
    set(AZOOKEY_GTEST_TEST_TIMEOUT 60 CACHE STRING
        "Seconds to allow each discovered GoogleTest case to run")
    set(AZOOKEY_CTEST_PARALLEL_JOBS 4 CACHE STRING
        "Number of CTest cases to run concurrently")
    function(azookey_discover_tests target_name)
      set(one_value_args LABEL RESOURCE_LOCK TIMEOUT)
      cmake_parse_arguments(AZOOKEY_TEST "RUN_SERIAL" "${one_value_args}" "" ${ARGN})

      set(azookey_test_timeout "${AZOOKEY_GTEST_TEST_TIMEOUT}")
      if(AZOOKEY_TEST_TIMEOUT)
        set(azookey_test_timeout "${AZOOKEY_TEST_TIMEOUT}")
      endif()

      set(azookey_test_properties TIMEOUT ${azookey_test_timeout})
      if(AZOOKEY_TEST_RUN_SERIAL)
        list(APPEND azookey_test_properties RUN_SERIAL TRUE)
      endif()
      if(AZOOKEY_TEST_LABEL)
        list(APPEND azookey_test_properties LABELS ${AZOOKEY_TEST_LABEL})
      endif()
      if(AZOOKEY_TEST_RESOURCE_LOCK)
        list(APPEND azookey_test_properties RESOURCE_LOCK ${AZOOKEY_TEST_RESOURCE_LOCK})
      endif()

      if(AZOOKEY_ENABLE_ASAN AND MSVC)
        # Ninja's GoogleTest discovery runs the executable immediately after
        # linking. Place the runtime during configure so parallel POST_BUILD
        # discovery steps cannot race while copying the same DLL.
        file(COPY_FILE
          "${AZOOKEY_MSVC_ASAN_RUNTIME}"
          "${CMAKE_CURRENT_BINARY_DIR}/clang_rt.asan_dynamic-x86_64.dll"
          ONLY_IF_DIFFERENT)
      endif()

      gtest_discover_tests(${target_name}
        DISCOVERY_TIMEOUT ${AZOOKEY_GTEST_DISCOVERY_TIMEOUT}
        PROPERTIES ${azookey_test_properties}
      )
      set_property(GLOBAL APPEND PROPERTY AZOOKEY_TEST_TARGETS ${target_name})
    endfunction()
  else()
    message(WARNING
      "GoogleTest not found; unit tests are disabled. Install GoogleTest or "
      "re-run CMake with -DAZOOKEY_FETCH_GOOGLETEST=ON to download it.")
    set(AZOOKEY_BUILD_TESTS OFF)
  endif()
endif()

if(AZOOKEY_BUILD_FUZZERS)
  # Compile the parser under test into the fuzzer itself (SOURCES), so that only its
  # code carries libFuzzer's coverage instrumentation. LIBRARIES supply the rest.
  function(azookey_add_fuzzer target_name)
    cmake_parse_arguments(AZOOKEY_FUZZER "" "" "SOURCES;LIBRARIES" ${ARGN})
    add_executable(${target_name} ${AZOOKEY_FUZZER_SOURCES})
    target_link_libraries(${target_name}
      PRIVATE ${AZOOKEY_FUZZER_LIBRARIES} azookey_project_options azookey_project_warnings)
    target_compile_options(${target_name} PRIVATE -fsanitize=fuzzer)
    target_link_options(${target_name} PRIVATE -fsanitize=fuzzer)
  endfunction()
endif()

add_subdirectory(core)
add_subdirectory(correction)
add_subdirectory(ipc)
add_subdirectory(learning)
add_subdirectory(reranker)
add_subdirectory(inference-host)
if(AZOOKEY_BUILD_RERANKER_DUMPER)
  add_subdirectory(reranker/training/dumper)
endif()
if(AZOOKEY_BUILD_DICT_TOOLS OR AZOOKEY_BUILD_TESTS)
  add_subdirectory(dictbuild)
endif()

if(WIN32)
  add_subdirectory(diagnostics)
  add_subdirectory(compat-test)
  add_subdirectory(settings-app)
endif()

if(WIN32 AND AZOOKEY_BUILD_TSF_TIP)
  add_subdirectory(tsf-tip)
endif()

if(AZOOKEY_BUILD_BENCH)
  add_subdirectory(bench)
endif()

if(AZOOKEY_BUILD_TESTS)
  add_subdirectory(core/tests)
  add_subdirectory(correction/tests)
  add_subdirectory(ipc/tests)
  add_subdirectory(learning/tests)
  add_subdirectory(reranker/tests)
  add_subdirectory(inference-host/tests)
  add_subdirectory(cmake/test-log-environment)
endif()

if(AZOOKEY_BUILD_TESTS)
  get_property(AZOOKEY_CHECK_DEPENDS GLOBAL PROPERTY AZOOKEY_TEST_TARGETS)
  if(AZOOKEY_CHECK_DEPENDS)
    add_custom_target(azookey_check
      COMMAND ${CMAKE_CTEST_COMMAND}
              --test-dir "${CMAKE_BINARY_DIR}"
              --parallel "${AZOOKEY_CTEST_PARALLEL_JOBS}"
              --output-on-failure
              --no-tests=error
      USES_TERMINAL
      COMMENT "Build the host and test executables, then run CTest")
    add_dependencies(azookey_check ${AZOOKEY_CHECK_DEPENDS} azookey_inference_host)
  endif()
endif()

# Tests must not write into the real user logs, so ctest drops the log variables
# it inherited. This walks every directory, so tests added later are covered too,
# and so is a ctest started in a subdirectory of the build tree. Keep it after
# the last add_subdirectory().
function(azookey_clear_test_log_environment directory)
  set_property(DIRECTORY "${directory}" APPEND PROPERTY TEST_INCLUDE_FILES
    "${PROJECT_SOURCE_DIR}/cmake/test-log-environment/ClearTestLogEnvironment.cmake")
  get_property(children DIRECTORY "${directory}" PROPERTY SUBDIRECTORIES)
  foreach(child IN LISTS children)
    azookey_clear_test_log_environment("${child}")
  endforeach()
endfunction()
azookey_clear_test_log_environment("${PROJECT_SOURCE_DIR}")
