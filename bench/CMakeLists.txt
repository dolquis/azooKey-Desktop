set(AZOOKEY_BENCH_GIT_COMMIT "" CACHE STRING
    "Git commit recorded in benchmark JSON; defaults to HEAD at build time")
set(AZOOKEY_BENCH_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(AZOOKEY_BENCH_COMMIT_HEADER "${AZOOKEY_BENCH_GENERATED_DIR}/BenchmarkCommit.h")
include("${CMAKE_CURRENT_SOURCE_DIR}/BenchmarkCommit.cmake")
azookey_add_benchmark_commit_header()

add_library(azookey_benchmark_result BenchmarkCommandLine.cpp BenchmarkResult.cpp)
target_include_directories(azookey_benchmark_result PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(azookey_benchmark_result
  PUBLIC azookey_core azookey_ipc
  PRIVATE azookey_project_options azookey_project_warnings
)
if(WIN32)
  target_link_libraries(azookey_benchmark_result PRIVATE shell32)
endif()

add_library(azookey_conversion_quality STATIC
  ConversionQuality.cpp PersonalEval.cpp TypoLearnedSnapshot.cpp)
target_include_directories(azookey_conversion_quality PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(azookey_conversion_quality
  PUBLIC azookey_core azookey_learning
  PRIVATE azookey_ipc azookey_project_options azookey_project_warnings
)
if(WIN32)
  target_link_libraries(azookey_conversion_quality PRIVATE bcrypt psapi)
endif()

add_executable(azookey_bench live_bench.cpp IpcBenchmark.cpp TemporaryLearningFile.cpp)
add_dependencies(azookey_bench azookey_benchmark_commit_header)
target_include_directories(azookey_bench PRIVATE "${AZOOKEY_BENCH_GENERATED_DIR}")
target_link_libraries(azookey_bench
  PRIVATE azookey_benchmark_result azookey_conversion_quality azookey_host
          azookey_project_options azookey_project_warnings
)
target_compile_definitions(azookey_bench PRIVATE
  AZOOKEY_BENCH_CONFIG="$<IF:$<BOOL:$<CONFIG>>,$<CONFIG>,unknown>"
)
if(AZOOKEY_ONNXRUNTIME_DIR)
  # --tiny-reranker on: the reranker loads onnxruntime.dll from the executable's directory.
  set_property(TARGET azookey_bench APPEND PROPERTY LINK_DEPENDS
    "${AZOOKEY_ONNXRUNTIME_DIR}/lib/onnxruntime.dll")
  add_custom_command(TARGET azookey_bench POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      "${AZOOKEY_ONNXRUNTIME_DIR}/lib/onnxruntime.dll"
      "$<TARGET_FILE_DIR:azookey_bench>/onnxruntime.dll"
  )
endif()

add_executable(azookey_trace_viewer azookey_trace_viewer.cpp)
target_link_libraries(azookey_trace_viewer
  PRIVATE azookey_benchmark_result azookey_project_options azookey_project_warnings
)

add_executable(azookey_rich_features_bench rich_features_bench.cpp)
add_dependencies(azookey_rich_features_bench azookey_benchmark_commit_header)
target_include_directories(azookey_rich_features_bench PRIVATE "${AZOOKEY_BENCH_GENERATED_DIR}")
target_link_libraries(azookey_rich_features_bench
  PRIVATE azookey_benchmark_result azookey_host
          azookey_project_options azookey_project_warnings
)
target_compile_definitions(azookey_rich_features_bench PRIVATE
  AZOOKEY_BENCH_CONFIG="$<IF:$<BOOL:$<CONFIG>>,$<CONFIG>,unknown>"
)

add_executable(azookey_zenzai_bench zenzai_bench.cpp)
add_executable(azookey_nll_bench nll_bench.cpp)
target_link_libraries(azookey_nll_bench
  PRIVATE azookey_benchmark_result azookey_host azookey_project_options azookey_project_warnings
)
add_executable(azookey_reverse_lookup_bench reverse_lookup_bench.cpp)
target_link_libraries(azookey_reverse_lookup_bench
  PRIVATE azookey_benchmark_result azookey_host azookey_project_options azookey_project_warnings
)
# DEV-1734: the reading of an ambiguous "nn" + vowel chosen with a real dictionary.
add_executable(azookey_ambiguous_reading_bench ambiguous_reading_bench.cpp)
target_link_libraries(azookey_ambiguous_reading_bench
  PRIVATE azookey_benchmark_result azookey_host azookey_project_options azookey_project_warnings
)
# DEV-2098: lattice building and N-best search (lattice-conversion-spec section 9).
add_executable(azookey_lattice_bench lattice_bench.cpp MappedMemory.cpp)
target_include_directories(azookey_lattice_bench PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/../inference-host/include"
)
target_link_libraries(azookey_lattice_bench
  PRIVATE azookey_benchmark_result azookey_core azookey_project_options azookey_project_warnings
)
target_compile_definitions(azookey_lattice_bench PRIVATE
  AZOOKEY_LATTICE_BENCH_EVAL="${CMAKE_CURRENT_SOURCE_DIR}/data/kana_kanji_eval.jsonl")
if(WIN32)
  target_link_libraries(azookey_lattice_bench PRIVATE psapi)
endif()
# DEV-2598: the static layers alone, against the budget of azdic-physical-layer-spec section 15.9.
add_executable(azookey_dictionary_bench dictionary_bench.cpp MappedMemory.cpp)
target_link_libraries(azookey_dictionary_bench
  PRIVATE azookey_benchmark_result azookey_core azookey_project_options azookey_project_warnings
)
target_compile_definitions(azookey_dictionary_bench PRIVATE
  AZOOKEY_DICTIONARY_BENCH_EVAL="${CMAKE_CURRENT_SOURCE_DIR}/data/kana_kanji_eval.jsonl")
if(WIN32)
  target_link_libraries(azookey_dictionary_bench PRIVATE psapi)
endif()
# DEV-2429: what keeping the typo store's caches costs a query and a commit at its retention limits. Run by hand, not a CTest.
# DEV-2631: the steps of a save, and a query that meets one.
add_executable(azookey_typo_store_bench typo_store_bench.cpp)
target_link_libraries(azookey_typo_store_bench
  PRIVATE azookey_benchmark_result azookey_host azookey_sqlite3
          azookey_project_options azookey_project_warnings
)
target_compile_definitions(azookey_typo_store_bench PRIVATE
  AZOOKEY_BENCH_CONFIG="$<IF:$<BOOL:$<CONFIG>>,$<CONFIG>,unknown>"
)
# M63-B section 15.2: the mixed lattice quality gate (no model).
add_executable(azookey_mixed_english_eval mixed_english_eval.cpp)
target_link_libraries(azookey_mixed_english_eval
  PRIVATE azookey_host azookey_ipc azookey_project_options azookey_project_warnings
)
add_dependencies(azookey_zenzai_bench azookey_benchmark_commit_header)
target_include_directories(azookey_zenzai_bench PRIVATE "${AZOOKEY_BENCH_GENERATED_DIR}")
target_link_libraries(azookey_zenzai_bench
  PRIVATE azookey_benchmark_result azookey_host azookey_project_options azookey_project_warnings
)
target_compile_definitions(azookey_zenzai_bench PRIVATE
  AZOOKEY_BENCH_CONFIG="$<IF:$<BOOL:$<CONFIG>>,$<CONFIG>,unknown>"
)

set(AZOOKEY_ZENZAI_TEST_MODEL "" CACHE FILEPATH
    "Path to a real Zenzai GGUF used by the llama.cpp CTest smoke")

if(AZOOKEY_BUILD_TESTS)
  add_test(NAME azookey_nll_comparison_self_test COMMAND azookey_nll_bench --self-test)
  set_tests_properties(azookey_nll_comparison_self_test PROPERTIES TIMEOUT 10)
  find_package(Python3 3.10 REQUIRED COMPONENTS Interpreter)
  set(NLL_FIXTURE_DIR "${CMAKE_CURRENT_BINARY_DIR}/nll-fixture")
  add_test(NAME azookey_nll_fixture_smoke
    COMMAND "${CMAKE_COMMAND}" "-DPYTHON=${Python3_EXECUTABLE}"
            "-DSOURCE_DIR=${CMAKE_SOURCE_DIR}" "-DOUTPUT_DIR=${NLL_FIXTURE_DIR}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/BuildNllFixture.cmake")
  set_tests_properties(azookey_nll_fixture_smoke PROPERTIES
    FIXTURES_SETUP nll_fixture TIMEOUT 30)

  add_executable(temporary_learning_file_tests
    temporary_learning_file_test.cpp TemporaryLearningFile.cpp)
  target_link_libraries(temporary_learning_file_tests PRIVATE GTest::gtest_main
    azookey_project_options azookey_project_warnings)
  azookey_discover_tests(temporary_learning_file_tests)

  add_executable(benchmark_result_tests benchmark_result_test.cpp)
  target_link_libraries(benchmark_result_tests
    PRIVATE azookey_benchmark_result GTest::gtest_main
            azookey_project_options azookey_project_warnings
  )
  azookey_discover_tests(benchmark_result_tests)

  add_executable(conversion_quality_tests conversion_quality_test.cpp)
  target_link_libraries(conversion_quality_tests
    PRIVATE azookey_conversion_quality azookey_ipc GTest::gtest_main
            azookey_project_options azookey_project_warnings
  )
  azookey_discover_tests(conversion_quality_tests)

  # DEV-2233: the learned typo store of conversion-quality-benchmark-spec section 7.
  add_executable(typo_learned_snapshot_tests typo_learned_snapshot_test.cpp)
  target_link_libraries(typo_learned_snapshot_tests
    PRIVATE azookey_conversion_quality azookey_learning GTest::gtest_main
            azookey_project_options azookey_project_warnings
  )
  azookey_discover_tests(typo_learned_snapshot_tests)

  # M74 personal regression bench (conversion-quality-benchmark-spec section 15.9).
  add_executable(personal_eval_tests personal_eval_test.cpp)
  target_link_libraries(personal_eval_tests
    PRIVATE azookey_conversion_quality azookey_learning azookey_ipc GTest::gtest_main
            azookey_project_options azookey_project_warnings
  )
  azookey_discover_tests(personal_eval_tests)

  set_property(GLOBAL APPEND PROPERTY AZOOKEY_TEST_TARGETS
    azookey_bench
    azookey_trace_viewer
    azookey_rich_features_bench
    azookey_zenzai_bench
    azookey_nll_bench
    azookey_reverse_lookup_bench
    azookey_mixed_english_eval
    azookey_lattice_bench
    azookey_dictionary_bench
  )
  # The dictbuild fixture is generated at build time, so the smoke needs no
  # CTest fixture.
  add_dependencies(azookey_reverse_lookup_bench dictionary_fixtures)
  add_test(NAME azookey_reverse_lookup_bench_smoke
           COMMAND azookey_reverse_lookup_bench
                   --dict "${CMAKE_BINARY_DIR}/dictbuild/fixtures/valid.azdic"
                   --cold-runs 2 --warm-iterations 10)
  set_tests_properties(azookey_reverse_lookup_bench_smoke PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "reverse_convert_warm n=10 p50_ms=")
  # No time gate: coverage and sanitizer builds are many times slower (budgets in spec section 9).
  add_dependencies(azookey_lattice_bench dictionary_fixtures)
  add_test(NAME azookey_lattice_bench_smoke
           COMMAND azookey_lattice_bench
                   --dict-dir "${CMAKE_BINARY_DIR}/dictbuild/fixtures/lattice"
                   --windows 4 --iterations 1 --stage1-only)
  set_tests_properties(azookey_lattice_bench_smoke PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "lattice_build_search length=32 n=[1-9][0-9]* a=[1-9][0-9]* count=4 p50_ms=.* complete=4")
  # No time gate either (budgets in azdic-physical-layer-spec section 15.9).
  add_dependencies(azookey_dictionary_bench dictionary_fixtures)
  add_test(NAME azookey_dictionary_bench_smoke
           COMMAND azookey_dictionary_bench
                   --dict-dir "${CMAKE_BINARY_DIR}/dictbuild/fixtures/lattice"
                   --iterations 1 --load-runs 2)
  set_tests_properties(azookey_dictionary_bench_smoke PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION
      "memory after=read_entries layer=sudachi_lexicon section=TRIE mapped_mb=")
  add_test(NAME azookey_bench_smoke COMMAND azookey_bench --max-p95-ms 50)
  set_tests_properties(azookey_bench_smoke PROPERTIES TIMEOUT 10)
  add_test(NAME azookey_trace_viewer_smoke
           COMMAND "${CMAKE_COMMAND}"
                   "-DVIEWER_EXE=$<TARGET_FILE:azookey_trace_viewer>"
                   "-DTRACE_PATH=${CMAKE_CURRENT_BINARY_DIR}/trace-viewer-smoke.jsonl"
                   -P "${CMAKE_CURRENT_SOURCE_DIR}/AssertTraceViewerOutput.cmake")
  set_tests_properties(azookey_trace_viewer_smoke PROPERTIES TIMEOUT 10)
  add_test(NAME azookey_bench_trace_smoke
           COMMAND "${CMAKE_COMMAND}"
                   "-DBENCH_EXE=$<TARGET_FILE:azookey_bench>"
                   "-DVIEWER_EXE=$<TARGET_FILE:azookey_trace_viewer>"
                   "-DTRACE_PATH=${CMAKE_CURRENT_BINARY_DIR}/bench-trace-smoke.jsonl"
                   -P "${CMAKE_CURRENT_SOURCE_DIR}/AssertBenchTraceOutput.cmake")
  set_tests_properties(azookey_bench_trace_smoke PROPERTIES TIMEOUT 30)
  add_test(NAME azookey_rich_features_bench_smoke
           COMMAND azookey_rich_features_bench --json)
  set_tests_properties(azookey_rich_features_bench_smoke PROPERTIES
    PASS_REGULAR_EXPRESSION
      "\"bench\":\"azookey_rich_features_bench\".*\"schemaVersion\":1.*\"passed\":true"
    TIMEOUT 10
  )
  add_test(NAME azookey_bench_json_smoke
           COMMAND azookey_bench --json --max-p95-ms 50)
  set_tests_properties(azookey_bench_json_smoke PROPERTIES
    PASS_REGULAR_EXPRESSION
      "\"bench\":\"azookey_bench\".*\"schemaVersion\":1.*\"passed\":true"
    FAIL_REGULAR_EXPRESSION "p50_ms="
    TIMEOUT 10
  )
  add_test(NAME azookey_bench_ipc_smoke COMMAND azookey_bench --ipc --json)
  set_tests_properties(azookey_bench_ipc_smoke PROPERTIES
    PASS_REGULAR_EXPRESSION "\"ipcPhases\":.*\"samples\":200.*\"serializeMs\":"
    TIMEOUT 30
  )
  if(WIN32)
    # DEV-1962: keys are sorted, so hostComputeMs and receiveMs precede samples and sendMs follows it.
    set_tests_properties(azookey_bench_ipc_smoke PROPERTIES
      PASS_REGULAR_EXPRESSION
        "\"hostComputeMs\":\\{.*\"receiveMs\":\\{.*\"samples\":200.*\"sendMs\":\\{.*\"serializeMs\":"
    )
  endif()
  if(WIN32)
    add_test(NAME azookey_conversion_quality_smoke
             COMMAND "${CMAKE_COMMAND}"
                     "-DBENCH_EXE=$<TARGET_FILE:azookey_bench>"
                     "-DEVAL_DATA=${CMAKE_CURRENT_SOURCE_DIR}/data/conversion_quality_smoke.jsonl"
                     "-DOUTPUT_PATH=${CMAKE_CURRENT_BINARY_DIR}/conversion-quality-smoke.json"
                     "-DPER_CASE_PATH=${CMAKE_CURRENT_BINARY_DIR}/conversion-quality-smoke.jsonl"
                     "-DBASELINE_PATH=${CMAKE_CURRENT_BINARY_DIR}/conversion-quality-baseline.json"
                     "-DINCOMPATIBLE_BASELINE_PATH=${CMAKE_CURRENT_BINARY_DIR}/conversion-quality-incompatible-baseline.json"
                     -P "${CMAKE_CURRENT_SOURCE_DIR}/AssertConversionQualityOutput.cmake")
    set_tests_properties(azookey_conversion_quality_smoke PROPERTIES TIMEOUT 10)
    add_test(NAME azookey_conversion_quality_decode_stats
             COMMAND "${CMAKE_COMMAND}"
                     "-DBENCH_EXE=$<TARGET_FILE:azookey_bench>"
                     "-DEVAL_DATA=${CMAKE_CURRENT_SOURCE_DIR}/data/conversion_quality_smoke.jsonl"
                     "-DOUTPUT_PATH=${CMAKE_CURRENT_BINARY_DIR}/conversion-quality-decode-stats.json"
                     "-DDECODE_STATS_PATH=${CMAKE_CURRENT_BINARY_DIR}/conversion-quality-decode-stats.jsonl"
                     -P "${CMAKE_CURRENT_SOURCE_DIR}/AssertDecodeStatsOutput.cmake")
    set_tests_properties(azookey_conversion_quality_decode_stats PROPERTIES TIMEOUT 10)
    # DEV-2155: --tiny-reranker, with the model the repository ships.
    add_test(NAME azookey_conversion_quality_tiny_reranker
             COMMAND "${CMAKE_COMMAND}"
                     "-DBENCH_EXE=$<TARGET_FILE:azookey_bench>"
                     "-DEVAL_DATA=${CMAKE_CURRENT_SOURCE_DIR}/data/conversion_quality_smoke.jsonl"
                     "-DMODEL=${PROJECT_SOURCE_DIR}/models/tiny_reranker.onnx"
                     "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/conversion-quality-tiny-reranker"
                     "-DWITH_ONNXRUNTIME=$<BOOL:${AZOOKEY_ONNXRUNTIME_DIR}>"
                     -P "${CMAKE_CURRENT_SOURCE_DIR}/AssertTinyRerankerOutput.cmake")
    set_tests_properties(azookey_conversion_quality_tiny_reranker PROPERTIES TIMEOUT 60)
    # DEV-2637: summary.fallback_rate, with the mock runtime that answers every request with the
    # fallback. A llama.cpp build cannot load the header-only model.
    if(NOT AZOOKEY_WITH_LLAMA_CPP)
      add_test(NAME azookey_conversion_quality_fallback_rate
               COMMAND "${CMAKE_COMMAND}"
                       "-DBENCH_EXE=$<TARGET_FILE:azookey_bench>"
                       "-DEVAL_DATA=${CMAKE_CURRENT_SOURCE_DIR}/data/conversion_quality_smoke.jsonl"
                       "-DPYTHON=${Python3_EXECUTABLE}"
                       "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/conversion-quality-fallback-rate"
                       -P "${CMAKE_CURRENT_SOURCE_DIR}/AssertFallbackRateOutput.cmake")
      set_tests_properties(azookey_conversion_quality_fallback_rate PROPERTIES TIMEOUT 30)
    endif()
    # DEV-2233: a learned typo snapshot of other evaluation data, or a missing one, exits 2.
    add_test(NAME azookey_conversion_quality_typo_snapshot_rejected
             COMMAND "${CMAKE_COMMAND}"
                     "-DBENCH_EXE=$<TARGET_FILE:azookey_bench>"
                     "-DEVAL_DATA=${CMAKE_CURRENT_SOURCE_DIR}/data/conversion_quality_smoke.jsonl"
                     "-DSNAPSHOT=${CMAKE_CURRENT_SOURCE_DIR}/data/typo_learned_snapshot.jsonl"
                     "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/typo-snapshot-rejected"
                     -P "${CMAKE_CURRENT_SOURCE_DIR}/AssertTypoSnapshotRejected.cmake")
    set_tests_properties(azookey_conversion_quality_typo_snapshot_rejected PROPERTIES TIMEOUT 10)
    # --dict-dir reads the dictbuild fixture; --lattice on and off run on the same dictionaries.
    add_dependencies(azookey_bench dictionary_fixtures)
    add_test(NAME azookey_conversion_quality_dict_dir
             COMMAND "${CMAKE_COMMAND}"
                     "-DBENCH_EXE=$<TARGET_FILE:azookey_bench>"
                     "-DFIXTURE_DIR=${CMAKE_BINARY_DIR}/dictbuild/fixtures"
                     "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/conversion-quality-dict-dir"
                     -P "${CMAKE_CURRENT_SOURCE_DIR}/AssertDictionaryBundleConfig.cmake")
    set_tests_properties(azookey_conversion_quality_dict_dir PROPERTIES TIMEOUT 30)
    # M74: the personal bench on a synthetic plaintext store in a temporary directory only.
    add_test(NAME azookey_personal_eval_smoke
             COMMAND "${CMAKE_COMMAND}"
                     "-DBENCH_EXE=$<TARGET_FILE:azookey_bench>"
                     "-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/personal-eval-smoke"
                     "-DWITH_LLAMA=${AZOOKEY_WITH_LLAMA_CPP}"
                     -P "${CMAKE_CURRENT_SOURCE_DIR}/AssertPersonalEvalOutput.cmake")
    set_tests_properties(azookey_personal_eval_smoke PROPERTIES TIMEOUT 120)
  endif()
  # The bundled dictionary is read in place by path, never copied into bench/data.
  add_test(NAME azookey_mixed_english_quality_gate
           COMMAND azookey_mixed_english_eval
                   --data "${CMAKE_CURRENT_SOURCE_DIR}/data/mixed_english_eval.jsonl"
                   --dictionary "${PROJECT_SOURCE_DIR}/data/english-words.tsv"
                   --min-precision 0.95)
  set_tests_properties(azookey_mixed_english_quality_gate PROPERTIES
    PASS_REGULAR_EXPRESSION "\"passed\":true"
    # About 1.5 s in Debug (most of it reading the dictionary); coverage runs
    # can be 60 times slower. Nothing here depends on time.
    TIMEOUT 300
  )
  add_test(NAME azookey_zenzai_bench_missing_model_output
           COMMAND "${CMAKE_COMMAND}"
                   "-DBENCH_EXE=$<TARGET_FILE:azookey_zenzai_bench>"
                   "-DOUTPUT_PATH=${CMAKE_CURRENT_BINARY_DIR}/missing-model-result.json"
                   -P "${CMAKE_CURRENT_SOURCE_DIR}/AssertMissingModelOutput.cmake")
  set_tests_properties(azookey_zenzai_bench_missing_model_output PROPERTIES
    TIMEOUT 10
    ENVIRONMENT "AZOOKEY_ZENZAI_MODEL="
  )
  if(AZOOKEY_WITH_LLAMA_CPP AND AZOOKEY_ZENZAI_TEST_MODEL)
    add_test(NAME azookey_nll_real_model_context
             COMMAND azookey_nll_bench --model "${AZOOKEY_ZENZAI_TEST_MODEL}"
                     --iterations 1 --context "原稿の誤字を" --expect-top "校正"
                     --query-dictionary "${NLL_FIXTURE_DIR}/fixture.azdic")
    add_test(NAME azookey_nll_real_model_no_context
             COMMAND azookey_nll_bench --model "${AZOOKEY_ZENZAI_TEST_MODEL}"
                     --iterations 1 --expect-top "構成"
                     --query-dictionary "${NLL_FIXTURE_DIR}/fixture.azdic")
    set_tests_properties(azookey_nll_real_model_context azookey_nll_real_model_no_context
      PROPERTIES LABELS "zenzai-real-model" RUN_SERIAL TRUE TIMEOUT 120
                 FIXTURES_REQUIRED nll_fixture)
    add_test(NAME azookey_zenzai_real_model_nihongo_smoke
             COMMAND azookey_zenzai_bench
                     --model "${AZOOKEY_ZENZAI_TEST_MODEL}"
                     --input "にほんご"
                     --expected-prompt-token-ids "172,120,202,444,677,259,796,172,120,203"
                     --iterations 1 --warmup 0 --require-model --require-zenzai)
    set_tests_properties(azookey_zenzai_real_model_nihongo_smoke PROPERTIES
      LABELS "zenzai-real-model"
      PASS_REGULAR_EXPRESSION "zenzai_candidates=[1-9][0-9]* top_surface=日本語 "
      FAIL_REGULAR_EXPRESSION "utf8-prefix-trimmed"
      RUN_SERIAL TRUE
      TIMEOUT 120
    )
    add_test(NAME azookey_zenzai_real_model_sentence_smoke
             COMMAND azookey_zenzai_bench
                     --model "${AZOOKEY_ZENZAI_TEST_MODEL}"
                     --input "わたしはがくせいです"
                     --expected-prompt-token-ids "172,120,202,628,327,330,623,643,299,492,280,406,271,172,120,203"
                     --iterations 1 --warmup 0 --require-model --require-zenzai)
    set_tests_properties(azookey_zenzai_real_model_sentence_smoke PROPERTIES
      LABELS "zenzai-real-model"
      PASS_REGULAR_EXPRESSION "zenzai_candidates=[1-9][0-9]* top_surface=私は学生です "
      FAIL_REGULAR_EXPRESSION "utf8-prefix-trimmed"
      RUN_SERIAL TRUE
      TIMEOUT 120
    )
    add_test(NAME azookey_zenzai_real_model_reading_tail_smoke
             COMMAND azookey_zenzai_bench
                     --model "${AZOOKEY_ZENZAI_TEST_MODEL}"
                     --input "けいやくこうしんのじょうけんをきょうぎする"
                     --iterations 1 --warmup 0 --require-model --require-zenzai)
    set_tests_properties(azookey_zenzai_real_model_reading_tail_smoke PROPERTIES
      LABELS "zenzai-real-model"
      PASS_REGULAR_EXPRESSION "zenzai_candidates=[1-9][0-9]* top_surface=契約更新の条件を協議する "
      FAIL_REGULAR_EXPRESSION "utf8-prefix-trimmed"
      RUN_SERIAL TRUE
      TIMEOUT 120
    )
    add_test(NAME azookey_zenzai_real_model_json_smoke
             COMMAND azookey_zenzai_bench
                     --model "${AZOOKEY_ZENZAI_TEST_MODEL}"
                     --input "にほんご"
                     --iterations 1 --warmup 0 --require-model --require-zenzai --json)
    set_tests_properties(azookey_zenzai_real_model_json_smoke PROPERTIES
      LABELS "zenzai-real-model"
      PASS_REGULAR_EXPRESSION
        "\"bench\":\"azookey_zenzai_bench\".*\"schemaVersion\":1.*\"passed\":true"
      FAIL_REGULAR_EXPRESSION "status=ok"
      RUN_SERIAL TRUE
      TIMEOUT 120
    )
  elseif(NOT AZOOKEY_WITH_LLAMA_CPP)
    add_test(NAME azookey_zenzai_bench_smoke
             COMMAND azookey_zenzai_bench --mock-zenzai --iterations 20 --warmup 2)
    set_tests_properties(azookey_zenzai_bench_smoke PROPERTIES
      TIMEOUT 10
      ENVIRONMENT "AZOOKEY_ZENZAI_MODEL=azookey_zenzai_bench_missing_env_model.gguf"
    )
    add_test(NAME azookey_zenzai_bench_json_smoke
             COMMAND azookey_zenzai_bench --mock-zenzai --iterations 20 --warmup 2 --json)
    set_tests_properties(azookey_zenzai_bench_json_smoke PROPERTIES
      PASS_REGULAR_EXPRESSION
        "\"bench\":\"azookey_zenzai_bench\".*\"schemaVersion\":1.*\"passed\":true"
      FAIL_REGULAR_EXPRESSION "status=ok"
      TIMEOUT 10
      ENVIRONMENT "AZOOKEY_ZENZAI_MODEL=azookey_zenzai_bench_missing_env_model.gguf"
    )
    add_test(NAME azookey_zenzai_bench_rejects_degraded_mock
             COMMAND azookey_zenzai_bench --mock-zenzai --input ascii
                     --iterations 1 --warmup 0 --require-zenzai)
    set_tests_properties(azookey_zenzai_bench_rejects_degraded_mock PROPERTIES
      TIMEOUT 10
      WILL_FAIL TRUE
      ENVIRONMENT "AZOOKEY_ZENZAI_MODEL=azookey_zenzai_bench_missing_env_model.gguf"
    )
  endif()
endif()
