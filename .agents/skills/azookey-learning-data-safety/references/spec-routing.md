# 学習データ変更のルーティング

## 仕様、実装、テスト

| 変更領域 | 最初に読む仕様 | 主な実装 | 優先テスト |
|---|---|---|---|
| 学習データの保存、読込、破損復旧 | `docs/learning-data-management-spec.md`, `docs/user-learning-enhancement-spec.md` | `learning/src/LearningStore.cpp` | `learning_tests`, `store_load_retry_tests` |
| atomic write と file lock | `docs/learning-data-management-spec.md` §13・§14 | `learning/src/AtomicFile.h`, `learning/include/azookey/learning/FileLock.h` | `atomic_file_tests` |
| 暗号化の読み書き（DPAPI） | `docs/learning-data-management-spec.md` §5.2・§14、`docs/sideload-packaging-spec.md` §9 | `learning/src/DpapiCrypto.cpp` | `dpapi_crypto_tests` |
| ユーザー辞書、import/export、CLI | `docs/learning-data-management-spec.md` §13・§14 | `learning/src/UserDictionary.cpp`, `learning/src/UserDictionaryTextImport.cpp`, `inference-host/src/UserDictCli.cpp` | `user_dictionary_tests`, `user_dictionary_text_import_tests`, `host_userdict_cli_tests` |
| ユーザー辞書の品詞と活用の展開（`user_dict.json` version 2、品詞 ID、展開形） | `docs/user-dictionary-pos-spec.md` §2〜§4 | `learning/src/UserDictionaryPos.cpp`、`learning/src/UserDictionary.cpp` | `user_dictionary_tests`（`UserDictionaryPosTest`） |
| reranker と候補順位への学習反映 | `docs/user-learning-enhancement-spec.md` | `learning/src/Reranker.cpp` | `reranker_tests` |
| secure input、ログ、外部送信 | `docs/privacy-and-secure-input-spec.md` | `inference-host/src/InferenceEngine.cpp`, `inference-host/src/Dispatcher.cpp` | `host_engine_tests`, `host_dispatcher_tests` |
| 自動単語学習と辞書レイヤ | `docs/auto-word-registration-spec.md` | `learning/src/DictionaryStore.cpp`（静的・可変レイヤの優先度と無効化）、`inference-host/src/DictionaryCandidateProvider.cpp`、`learning/src/AutoWordStore.cpp`、`inference-host/src/NewWordsCli.cpp` | `dictionary_tests`、`host_engine_tests`、`auto_word_store_tests`、`host_dispatcher_tests`、`host_newwords_cli_tests` |
| typo correction と学習の相互作用（補正エンジンが返す読みの仮説を含む） | `docs/typo-correction-learning-spec.md` | `learning/src/DictionaryStore.cpp` の該当レイヤ、`inference-host/src/InferenceEngine.cpp`、`correction/src/TypoCorrectionEngine.cpp` | `dictionary_tests`、`host_engine_tests`、`correction_tests` |
| typo の v2 ストア（SQLite の保存、v1 からの移行、破損時の復旧、学習の削除） | `docs/typo-correction-learning-spec.md` §12.8・§12.9、`docs/learning-data-management-spec.md` §5・§6 | `learning/src/TypoLearningStore.cpp`、`learning/src/TypoPattern.cpp` | `typo_learning_store_tests`、`typo_correction_store_tests` |
| bench 用一時学習ファイル | `docs/conversion-quality-benchmark-spec.md` §3 | `bench/TemporaryLearningFile.cpp` | `temporary_learning_file_tests` |

## 検証コマンドの選び方

- 学習ライブラリ: `learning_tests`, `user_dictionary_tests`, `user_dictionary_text_import_tests`, `reranker_tests`, `atomic_file_tests`, `typo_learning_store_tests`, `dpapi_crypto_tests`
- Host 経由の辞書操作: `host_userdict_cli_tests`
- secure input や request lifecycle: `host_engine_tests`, `host_dispatcher_tests`
- 辞書レイヤと自動単語: `dictionary_tests`
- 影響が横断的な場合: `cmake --build --preset windows-debug --target azookey_check`

上の target 名は入口であり網羅ではない。CTest 一覧の正典は `docs/test-inventory.md` で、target の追加・削除はそちらと `scripts/check_test_inventory.py` が追う。

Windows の実ビルドと CTest はリポジトリ指定の Windows Headless CMake Build 手順で実行する。対象 target が最新か確認せず、古い実行ファイルへ `ctest` だけを実行しない。

## レビュー観点

- 保存先がユーザー単位であり、repo 配下やパッケージ資産へ入らないか。
- 共有ファイルの直接 writer を増やしていないか（`user_dict.json` は Host と `userdict` CLI、`settings.json` は設定アプリ・Host・TIP の対象 1 キーのみ、いずれも同じロックの下）。
- temp file、rename/replace、flush、lock の順序が失敗時にも一貫するか。
- 破損、旧形式、部分書込みでデータを黙って失わないか。
- import/export が入力検証、重複、サイズ上限、文字コード、途中失敗を扱うか。
- secure input の情報が学習、候補履歴、テレメトリ、ログへ残らないか。
- migration が再実行可能で、旧版からのロールフォワードと失敗時回復を説明できるか。

## 実装後に失効する spec 記述の削除

`typo_corrections.tsv` / `auto_words.tsv` のようにファイル配置や実装状況が
`docs/learning-data-management-spec.md`、`docs/auto-word-registration-spec.md`、
`docs/typo-correction-learning-spec.md` の複数箇所に書かれている領域は、実装や
配置を変えたら全箇所を同時に直す（`data\` 配下か root 直下かのような食い違いは
過去に実際に発生した）。「現状は未実装」「暫定的に」の類も実装 PR で削除する
（詳細は `azookey-doc-governance` スキル）。
