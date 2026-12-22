# Pinned prebuilt ONNX Runtime from the official GitHub release
# (docs/neural-reranker-spec.md section 7.3). scripts/complete-release-sbom.py reads the version
# and the hashes below, so keep one literal set() per value.
set(AZOOKEY_ONNXRUNTIME_VERSION "1.32.0")
set(AZOOKEY_ONNXRUNTIME_X64_ZIP_SHA256
    "aaa1d04fcf86bd31e84b90bc0cbde80e632bd0720dcc5d8ba05c4fe45c09d127")
set(AZOOKEY_ONNXRUNTIME_X64_DLL_SHA256
    "348c3d29d6995eee37e3451825eaddb7ea7400be3afda6ca2286b12bc775f042")
set(AZOOKEY_ONNXRUNTIME_ARM64_ZIP_SHA256
    "5eacf4eb3bee0cc99e280ddef563c90c561de61b1e08809fe648922326e3ce50")
set(AZOOKEY_ONNXRUNTIME_ARM64_DLL_SHA256
    "d9db6113549a3bd1eae55dbcb96bd95ee1f35c2823f39a42972664abab6517d2")
set(AZOOKEY_ONNXRUNTIME_NOTICES_SHA256
    "bf8073fd6a112ac2a656bb60799652127e881689e51d37ad20df446cd5188b2d")

# Sets AZOOKEY_ONNXRUNTIME_DIR in the caller to the extracted package.
function(azookey_fetch_onnxruntime)
  if(NOT WIN32)
    message(FATAL_ERROR "AZOOKEY_FETCH_ONNXRUNTIME supports Windows builds only")
  endif()
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "ARM64|aarch64")
    set(arch arm64)
  else()
    set(arch x64)
  endif()
  string(TOUPPER "${arch}" arch_key)
  set(name "onnxruntime-win-${arch}-${AZOOKEY_ONNXRUNTIME_VERSION}")
  set(root "${CMAKE_BINARY_DIR}/_deps")
  set(directory "${root}/${name}")

  # Every configure checks the files that ship, so a damaged tree is fetched again.
  set(shipped
    "lib/onnxruntime.dll=${AZOOKEY_ONNXRUNTIME_${arch_key}_DLL_SHA256}"
    "ThirdPartyNotices.txt=${AZOOKEY_ONNXRUNTIME_NOTICES_SHA256}")
  function(azookey_check_onnxruntime result)
    set(${result} TRUE PARENT_SCOPE)
    foreach(entry IN LISTS shipped)
      string(REPLACE "=" ";" entry "${entry}")
      list(GET entry 0 file)
      list(GET entry 1 expected)
      set(actual "")
      if(EXISTS "${directory}/${file}")
        file(SHA256 "${directory}/${file}" actual)
      endif()
      if(NOT actual STREQUAL expected)
        set(${result} FALSE PARENT_SCOPE)
      endif()
    endforeach()
    if(NOT EXISTS "${directory}/include/onnxruntime_c_api.h")
      set(${result} FALSE PARENT_SCOPE)
    endif()
  endfunction()

  azookey_check_onnxruntime(ready)
  if(NOT ready)
    set(archive "${root}/${name}.zip")
    message(STATUS "Downloading ONNX Runtime ${AZOOKEY_ONNXRUNTIME_VERSION} (${arch})")
    file(REMOVE_RECURSE "${directory}")
    file(DOWNLOAD
      "https://github.com/microsoft/onnxruntime/releases/download/v${AZOOKEY_ONNXRUNTIME_VERSION}/${name}.zip"
      "${archive}"
      EXPECTED_HASH "SHA256=${AZOOKEY_ONNXRUNTIME_${arch_key}_ZIP_SHA256}")
    # The debug symbols in the package would add several hundred megabytes.
    file(ARCHIVE_EXTRACT INPUT "${archive}" DESTINATION "${root}"
      PATTERNS "${name}/include/*" "${name}/lib/onnxruntime.dll" "${name}/LICENSE"
               "${name}/ThirdPartyNotices.txt")
    file(REMOVE "${archive}")
    azookey_check_onnxruntime(ready)
    if(NOT ready)
      message(FATAL_ERROR "ONNX Runtime package does not contain the pinned files: ${directory}")
    endif()
  endif()
  set(AZOOKEY_ONNXRUNTIME_DIR "${directory}" PARENT_SCOPE)
endfunction()
