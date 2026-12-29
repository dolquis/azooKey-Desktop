add_library(azookey_core STATIC
  src/AppProfileResolver.cpp
  src/AzikTable.cpp
  src/BodyLogGate.cpp
  src/BracketPairing.cpp
  src/BracketSettings.cpp
  src/BracketTable.cpp
  src/CalculatorRewriter.cpp
  src/Candidate.cpp
  src/CharacterFormCycle.cpp
  src/CommandLine.cpp
  src/CrashRetention.cpp
  src/CrashReporting.cpp
  src/CustomRomajiLoader.cpp
  src/DateTimeRewriter.cpp
  src/DoubleArrayTrie.cpp
  src/EtwLogger.cpp
  src/GgufHeader.cpp
  src/HomophoneNotes.cpp
  src/InputState.cpp
  src/KanaInput.cpp
  src/KatakanaRewriter.cpp
  src/Lattice.cpp
  src/LatticeConnection.cpp
  src/LatticeDictionary.cpp
  src/LatticeSearch.cpp
  src/LiveConversionChunker.cpp
  src/MixedRomajiSplitter.cpp
  src/NumberRewriter.cpp
  src/OnnxGenAiModel.cpp
  src/PlatformPaths.cpp
  src/PunctuationRules.cpp
  src/QwertyAdjacency.cpp
  src/Redaction.cpp
  src/RewriterIndex.cpp
  src/RewriterNormalization.cpp
  src/RuntimeLogger.cpp
  src/RomajiKanaConverter.cpp
  src/SimpleConverter.cpp
  src/SymbolChainTable.cpp
  src/SymbolRewriter.cpp
  src/ThreadStackGuarantee.cpp
  src/UserActionMap.cpp
  src/Utf8.cpp
)

# Keep the crash filter out of binaries that only use the thread stack helper
# through azookey_ipc (notably the TIP DLL), including with unity builds.
set_source_files_properties(src/CrashReporting.cpp src/ThreadStackGuarantee.cpp
  PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON)

target_include_directories(azookey_core
  PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(azookey_core
  PUBLIC azookey_project_options azookey_json
  PRIVATE azookey_project_warnings
)
if(WIN32)
  # Unity batches can include Win32 headers before sources using std::max.
  target_compile_definitions(azookey_core PRIVATE NOMINMAX)
  target_link_libraries(azookey_core PRIVATE ole32 shell32 icu advapi32 psapi)
else()
  find_package(ICU REQUIRED COMPONENTS uc)
  target_link_libraries(azookey_core PRIVATE ICU::uc)
endif()

# The fuzzer feeds its input through memfd_create, which only Linux has.
if(AZOOKEY_BUILD_FUZZERS AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
  azookey_add_fuzzer(azdic_fuzzer
    SOURCES
      fuzz/azdic_fuzzer.cpp
      src/DoubleArrayTrie.cpp
      src/LatticeConnection.cpp
      src/LatticeDictionary.cpp
    LIBRARIES azookey_core
  )
  # AddressSanitizer does not see reads past the end of a mapped file within its last page.
  target_compile_definitions(azdic_fuzzer PRIVATE AZOOKEY_DICTIONARY_NO_MMAP)
endif()
