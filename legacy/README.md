# Legacy macOS Implementation (Unmaintained)

このディレクトリには、派生元の [azooKey/azooKey-Desktop](https://github.com/azooKey/azooKey-Desktop)（**macOS 版 azooKey**）から引き継いだソース・ビルド資産を、参照用に残しています。

本リポジトリは Windows 版を独立して開発する非公式の派生プロジェクトで、2026 年 5 月に macOS 向けのコードをここへ移しました。**本リポジトリでは保守しません**。バグ修正・機能追加・依存パッケージの更新は行いません。macOS 版の開発は本家で続いているので、利用や報告は本家のリポジトリを参照してください。

## 含まれるもの

- `azooKeyMac/` — IMK ベースの macOS 入力メソッド実装（Swift）
- `azooKeyMacTests/`, `azooKeyMacUITests/` — Swift テスト
- `azooKeyMac.xcodeproj/` — Xcode プロジェクト
- `Core/` — Swift Package（`AzooKeyKanaKanjiConverter` ベース）
- `install.sh`, `pkgbuild.sh` — 開発/配布用ビルドスクリプト
- `exportOptions.plist`, `distribution.xml`, `pkg.plist` — 配布パッケージ設定
- `.swiftlint.yml` — SwiftLint 設定
- [`segment-edit-upstream.md`](./segment-edit-upstream.md) — 文節エディットの上流計画（macOS 向け、Windows MVP 対象外の参考資料）

HuggingFace の LFS submodule (`azooKeyMac/Resources/base_n5_lm`, `azooKeyMac/Resources/zenz-v3.2-small-gguf`) もこの配下に残されています。

## 旧ビルド手順（参考）

最終的に動作していた手順の概要です。Xcode の最新版や macOS 26 系での動作は保証されません。

```bash
git submodule update --init
git -C legacy/azooKeyMac/Resources/gguf lfs pull
git -C legacy/azooKeyMac/Resources/base_n5_lm lfs pull

cd legacy
./install.sh
```

`azooKeyMac.xcodeproj` を Xcode で開き、Signing & Capabilities で Team を Personal Team に変更したうえで、リポジトリ内のバンドル ID (`dev.ensan.inputmethod.azooKeyMac` など) を自身の Apple ID 由来のプレフィックスへ置換してください。

## 関連プロジェクト

- [azooKey on macOS（本リポジトリの派生元）](https://github.com/azooKey/azooKey-Desktop)
- [fcitx5-hazkey](https://github.com/7ka-Hiira/fcitx5-hazkey)
- [azoo-key-skkserv](https://github.com/gitusp/azoo-key-skkserv)

最新の Windows 版については、リポジトリルートの [`README.md`](../README.md) を参照してください。
