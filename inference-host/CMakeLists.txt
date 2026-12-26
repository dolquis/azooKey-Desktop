add_library(azookey_host_paths STATIC
  src/UserDataPaths.cpp
)
target_include_directories(azookey_host_paths PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(azookey_host_paths
  PUBLIC azookey_core azookey_project_options
  PRIVATE azookey_project_warnings
)

add_library(azookey_host STATIC
  src/AiBackend.cpp
  src/AiHttp.cpp
  src/AnomalyDetector.cpp
  src/BackendSelector.cpp
  src/BackupArchive.cpp
  src/CandidateTags.cpp
  src/CliHostConnect.cpp
  src/DictionaryCandidateProvider.cpp
  src/EnglishCandidates.cpp
  src/EnglishDictionaryFiles.cpp
  src/EnglishDictionaryStore.cpp
  src/Dispatcher.cpp
  src/HealthStateMachine.cpp
  src/HomophoneNotesData.cpp
  src/HostArgs.cpp
  src/HostStartup.cpp
  src/HttpDownloader.cpp
  src/TrendingWordFetcher.cpp
  src/UpdateChecker.cpp
  src/UpdateFetchService.cpp
  src/UpdateToast.cpp
  src/InferenceEngine.cpp
  src/InferenceEngineLearningData.cpp
  src/InferenceEngineExposure.cpp
  src/InferenceEngineUserDictImport.cpp
  src/LearningDataManager.cpp
  src/LookupCli.cpp
  src/ModelBenchmark.cpp
  src/ModelBenchmarkWorker.cpp
  src/ModelScanner.cpp
  src/MmapModelLoader.cpp
  src/ModelsCli.cpp
  src/NewWordsCli.cpp
  src/CatalogFetchService.cpp
  src/CatalogModelMatcher.cpp
  src/ModelCatalog.cpp
  src/ModelFetch.cpp
  src/NeologdPack.cpp
  src/PunctuationInserter.cpp
  src/NllScorer.cpp
  src/PowerLanePolicy.cpp
  src/PowerStatusWatcher.cpp
  src/RequestScheduler.cpp
  src/RewriterData.cpp
  src/SettingsStore.cpp
  src/StoreOnlyZip.cpp
  src/TypoCorrectionPolicy.cpp
  src/UserDictCli.cpp
  src/UserLearningScorer.cpp
  src/ZenzaiModelConverter.cpp
)

# The CLI sources define the same anonymous-namespace helpers.
set_source_files_properties(src/UserDictCli.cpp src/NewWordsCli.cpp
  PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON)
# ZenzaiModelConverter.cpp and InferenceEngine.cpp both define AppendDebugTag.
set_source_files_properties(src/ZenzaiModelConverter.cpp
  PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON)
# HttpDownloader.cpp and ModelCatalog.cpp both define IsValidSha256 and LowerAscii.
set_source_files_properties(src/HttpDownloader.cpp
  PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON)
# EnglishDictionaryFiles.cpp includes <Windows.h> and defines GetU32/PutU32.
set_source_files_properties(src/EnglishDictionaryFiles.cpp
  PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON)
# BackendSelector.cpp includes <initguid.h>, which must not reach other sources.
set_source_files_properties(src/BackendSelector.cpp
  PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON)
# UpdateToast.cpp includes <Windows.h> and the Windows Runtime headers.
set_source_files_properties(src/UpdateToast.cpp
  PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON)

set(AZOOKEY_NEOLOGD_PIN "${PROJECT_SOURCE_DIR}/dictbuild/packs/neologd_lexicon.manifest.json")
set(AZOOKEY_NEOLOGD_PIN_CPP "${CMAKE_CURRENT_BINARY_DIR}/generated/NeologdPackPin.cpp")
add_custom_command(OUTPUT "${AZOOKEY_NEOLOGD_PIN_CPP}"
  COMMAND ${CMAKE_COMMAND} -DINPUT=${AZOOKEY_NEOLOGD_PIN} -DOUTPUT=${AZOOKEY_NEOLOGD_PIN_CPP}
    -P "${CMAKE_CURRENT_SOURCE_DIR}/EmbedNeologdPin.cmake"
  DEPENDS "${AZOOKEY_NEOLOGD_PIN}" "${CMAKE_CURRENT_SOURCE_DIR}/EmbedNeologdPin.cmake"
  VERBATIM)
target_sources(azookey_host PRIVATE "${AZOOKEY_NEOLOGD_PIN_CPP}")

set(AZOOKEY_DEFAULT_MODEL_CATALOG "${PROJECT_SOURCE_DIR}/settings/default-model-catalog.json")
set(AZOOKEY_DEFAULT_MODEL_CATALOG_CPP "${CMAKE_CURRENT_BINARY_DIR}/generated/DefaultModelCatalog.cpp")
add_custom_command(OUTPUT "${AZOOKEY_DEFAULT_MODEL_CATALOG_CPP}"
  COMMAND ${CMAKE_COMMAND} -DINPUT=${AZOOKEY_DEFAULT_MODEL_CATALOG}
    -DOUTPUT=${AZOOKEY_DEFAULT_MODEL_CATALOG_CPP}
    -P "${CMAKE_CURRENT_SOURCE_DIR}/EmbedDefaultModelCatalog.cmake"
  DEPENDS "${AZOOKEY_DEFAULT_MODEL_CATALOG}"
    "${CMAKE_CURRENT_SOURCE_DIR}/EmbedDefaultModelCatalog.cmake"
  VERBATIM)
target_sources(azookey_host PRIVATE "${AZOOKEY_DEFAULT_MODEL_CATALOG_CPP}")

target_include_directories(azookey_host PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(azookey_host
  PUBLIC
    azookey_core
    azookey_correction
    azookey_host_paths
    azookey_learning
    azookey_ipc
    azookey_project_options
    azookey_reranker
  PRIVATE azookey_project_warnings
)
target_compile_definitions(azookey_host PUBLIC AZOOKEY_BACKEND_DEFAULT="${AZOOKEY_BACKEND}")
if(AZOOKEY_WITH_LLAMA_CPP)
  target_link_libraries(azookey_host PRIVATE llama)
  target_compile_definitions(azookey_host PUBLIC AZOOKEY_WITH_LLAMA_CPP=1)
else()
  target_compile_definitions(azookey_host PUBLIC AZOOKEY_WITH_LLAMA_CPP=0)
endif()

if(WIN32)
  target_link_libraries(azookey_host PUBLIC ole32 psapi PRIVATE bcrypt winhttp crypt32 user32 runtimeobject)
endif()

add_executable(azookey_inference_host src/main.cpp)
set_property(TARGET azookey_inference_host APPEND PROPERTY LINK_DEPENDS
  "${PROJECT_SOURCE_DIR}/data/symbol.tsv" "${PROJECT_SOURCE_DIR}/data/emoji.tsv"
  "${PROJECT_SOURCE_DIR}/data/homophone-notes.tsv")
add_custom_command(TARGET azookey_inference_host POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:azookey_inference_host>/data"
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
    "${PROJECT_SOURCE_DIR}/data/symbol.tsv" "${PROJECT_SOURCE_DIR}/data/emoji.tsv"
    "${PROJECT_SOURCE_DIR}/data/homophone-notes.tsv"
    "$<TARGET_FILE_DIR:azookey_inference_host>/data"
)
if(AZOOKEY_ONNXRUNTIME_DIR)
  # The reranker loads onnxruntime.dll from the executable's directory, and pkg/msi takes both
  # files from there.
  set_property(TARGET azookey_inference_host APPEND PROPERTY LINK_DEPENDS
    "${AZOOKEY_ONNXRUNTIME_DIR}/lib/onnxruntime.dll"
    "${AZOOKEY_ONNXRUNTIME_DIR}/ThirdPartyNotices.txt")
  add_custom_command(TARGET azookey_inference_host POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      "${AZOOKEY_ONNXRUNTIME_DIR}/lib/onnxruntime.dll"
      "$<TARGET_FILE_DIR:azookey_inference_host>/onnxruntime.dll"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      "${AZOOKEY_ONNXRUNTIME_DIR}/ThirdPartyNotices.txt"
      "$<TARGET_FILE_DIR:azookey_inference_host>/onnxruntime-ThirdPartyNotices.txt"
  )
endif()
target_link_libraries(azookey_inference_host
  PRIVATE
    azookey_host
    azookey_binary_hardening
    azookey_release_symbols
    azookey_project_options
    azookey_project_warnings
)
# The same cache entry as settings-app/CMakeLists.txt and the MSI ProductVersion. The Host
# reports it to the M32 update check (docs/sideload-packaging-spec.md section 6).
set(AZOOKEY_PRODUCT_VERSION "0.0.0" CACHE STRING "Product version (MAJOR.MINOR.PATCH)")
target_compile_definitions(azookey_inference_host
  PRIVATE AZOOKEY_PRODUCT_VERSION_STRING="${AZOOKEY_PRODUCT_VERSION}")

if(AZOOKEY_ENABLE_ASAN AND MSVC AND AZOOKEY_BUILD_TESTS)
  # host_cli_unicode_argv launches this executable from its own directory, so it
  # needs the ASan runtime beside it just like azookey_discover_tests places one
  # beside each test executable.
  file(COPY_FILE
    "${AZOOKEY_MSVC_ASAN_RUNTIME}"
    "${CMAKE_CURRENT_BINARY_DIR}/clang_rt.asan_dynamic-x86_64.dll"
    ONLY_IF_DIFFERENT)
endif()

# --- MSIX package identity（Option A / M28・DEV-101）--------------------------
# pkg/msix/azookey_inference_host.exe.manifest の <msix> 要素を実行体へ埋め込む。
# 埋め込みが無いと Add-AppxPackage -ExternalLocation で identity package を
# 登録しても host に package identity が付かない（Package.Current が null。
# docs/sideload-packaging-spec.md §1.1.2）。identity package を登録していない
# 環境では本要素は無視されるだけなので、通常の開発ビルドにも影響しない。
# manifest の 3 属性と pkg/msix/AppxManifest.xml の整合は
# scripts/tests/msix-identity-consistency.Tests.ps1 が CI で検証する。
if(WIN32 AND MSVC AND AZOOKEY_EMBED_MSIX_IDENTITY)
  set(AZOOKEY_MSIX_APP_MANIFEST
      "${PROJECT_SOURCE_DIR}/pkg/msix/azookey_inference_host.exe.manifest")
  if(EXISTS "${AZOOKEY_MSIX_APP_MANIFEST}")
    # .manifest 拡張子のソースは CMake が manifest として分類し、MSVC では
    # `cmake -E vs_link_exe --manifests ...` 経由で mt.exe へ渡してリンカ生成
    # manifest（UAC フラグメント等）とマージ・埋め込みする。リンク辺の依存にも
    # 入るため、manifest だけを編集しても再リンクされる。
    # リンカへ /MANIFEST:EMBED を直接渡してはいけない: リンカ自身が埋め込んで
    # しまい、CMake が続けて呼ぶ mt.exe の入力が 0 になって
    # 「mt : command line error c10100a7」でビルドが落ちる。
    target_sources(azookey_inference_host PRIVATE "${AZOOKEY_MSIX_APP_MANIFEST}")
  else()
    message(WARNING
      "MSIX identity manifest not found: ${AZOOKEY_MSIX_APP_MANIFEST}. "
      "azookey_inference_host.exe will be built without package identity metadata.")
  endif()
endif()

if(AZOOKEY_BUILD_FUZZERS)
  azookey_add_fuzzer(store_only_zip_fuzzer
    SOURCES fuzz/store_only_zip_fuzzer.cpp src/StoreOnlyZip.cpp
    LIBRARIES azookey_host
  )
endif()
