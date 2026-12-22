---
kind: spec
milestones: [M16, M26, M34, M53, M68]
canonical_for: ["ネイティブ UI"]
---

# Native UI 仕様（Phase 6-C）

本書は候補/予測ウィンドウ等のネイティブ UI をモダン化する仕様を定める。
`plans/windows-port-roadmap.md` の Phase 6 の M26 が本書を参照する。

## 0. 節とマイルストーンの対応

本書の節と、その範囲を定める `plans/windows-port-roadmap.md` のマイルストーンの対応を次に示す。

| 節 | マイルストーン |
|---|---|
| §1〜§3、§4.1、§5〜§8 | M26 |
| §4.2 | M26（対象は M15 の予測。候補窓の予測モード） |
| §4.3 | M26（対象は M18-3 のデバッグウィンドウ） |
| §4.4 | M16 |
| §4.5 | M34 |
| §4.6 | M53 |
| §4.1・§5.2 の候補のページ | M68 |

## 1. Dark/Light テーマ自動追従

### 1.1 検出

テーマの判定は `tsf-tip/include/azookey/tsf/ThemeColors.h` の `ThemeMode`（`Light` / `Dark` /
`HighContrast`）で表す。
`CurrentThemeMode()` は次の順で決める。

1. `SystemParametersInfoW(SPI_GETHIGHCONTRAST)` で `HCF_HIGHCONTRASTON` が立っていれば `HighContrast`
2. HKCU `Software\Microsoft\Windows\CurrentVersion\Themes\Personalize` の
   `AppsUseLightTheme` が 0 なら `Dark`
3. 値が 1、または読めなければ `Light`

判定規則そのものは `ThemeModeFrom(high_contrast, apps_use_light_theme)` に分け、
レジストリと SPI を読まずにテストする。
C++/WinRT の `UISettings` は TIP DLL に WinRT 依存を持ち込むため使わない。

### 1.2 変化の購読

候補ウィンドウ（予測モードを含む。§4.1）は owner を持たない top-level の `WS_POPUP` なので、
`WM_SETTINGCHANGE` の broadcast を直接受け取る。
次のいずれかでテーマを読み直し、再描画する。

- `WM_SETTINGCHANGE` で wParam が 0 かつ lParam が `"ImmersiveColorSet"`
- `WM_SETTINGCHANGE` で wParam が `SPI_SETHIGHCONTRAST`
- `WM_SYSCOLORCHANGE`、`WM_THEMECHANGED`

`WM_SETTINGCHANGE` の判定は `IsThemeSettingChange(wParam, lParam)` が持つ。
TIP は他プロセスに読み込まれ、broadcast の lParam を検証できないため、lParam は wParam が 0 のときだけ
文字列として読み、`"ImmersiveColorSet"` の長さを超えて読まない。

テーマを読み直すときは、色テーブルを差し替え、`DwmSetWindowAttribute` の
`DWMWA_USE_IMMERSIVE_DARK_MODE`（属性値 20）で枠の明暗も合わせる。
属性値 20 が失敗したときは、Windows 10 1809〜1909 の値 19 を試す。
どちらも持たない OS では呼び出しが失敗するだけで、表示には影響しない。

### 1.3 色テーブル

`ThemeColors` は候補ウィンドウ（両モード）、詳細ポップアップ、デバッグウィンドウが描く要素ごとの色を持つ。

| フィールド | 用途 | `kLightTheme` | `kDarkTheme` | ハイコントラスト |
|---|---|---|---|---|
| `background` | 背景 | RGB(255,255,255) | RGB(32,32,32) | `COLOR_WINDOW` |
| `text` | 候補 | RGB(0,0,0) | RGB(255,255,255) | `COLOR_WINDOWTEXT` |
| `sub_text` | 説明、無効なボタン、予測モードのキーの手掛かり | RGB(96,96,96) | RGB(160,160,160) | `COLOR_GRAYTEXT` |
| `selection` | 選択行の背景 | RGB(0,120,215) | RGB(76,194,255) | `COLOR_HIGHLIGHT` |
| `selection_text` | 選択行の文字 | RGB(255,255,255) | RGB(0,0,0) | `COLOR_HIGHLIGHTTEXT` |
| `border` | 候補ウィンドウと詳細ポップアップの枠 | RGB(160,160,160) | RGB(80,80,80) | `COLOR_WINDOWTEXT` |
| `panel_background` / `panel_text` | 案内行 | RGB(243,243,243) / 黒 | RGB(45,45,45) / 白 | `COLOR_BTNFACE` / `COLOR_BTNTEXT` |
| `info_background` / `info_text` | secure toast、劣化の詳細 | RGB(255,255,225) / 黒 | RGB(56,56,40) / 白 | `COLOR_INFOBK` / `COLOR_INFOTEXT` |
| `banner_background` | 劣化バナー（文字は `info_text`） | RGB(255,249,225) | RGB(67,53,25) | `COLOR_INFOBK` |

`ResolveThemeColors(mode)` は Light / Dark では固定表を返し、ハイコントラストでは
`GetSysColor` から組み立てる（§5.1）。
選択色に Windows のアクセント色は使わない（`UISettings` を使わないため）。

## 2. 背景と DirectComposition

### 2.1 背景効果

候補ウィンドウ（両モード）と詳細ポップアップの背景は、テーマ色の不透明な塗りとする。
2 つとも DirectComposition で描くが、Mica / Acrylic などのシステム背景効果は使わない。
surface は `SurfaceAlpha::Opaque`（`DXGI_ALPHA_MODE_IGNORE`）で作り、文字は ClearType で描く。

採らない理由は次のとおり。

- Mica（`DWMSBT_MAINWINDOW`）はアクティブなウィンドウ向けで、非アクティブなウィンドウでは
  単色になる。候補系のウィンドウは `WS_EX_NOACTIVATE` で常に非アクティブなので、効果が出ない。
- popup に Acrylic を付ける公開 API は、`DWMWA_SYSTEMBACKDROP_TYPE` の `DWMSBT_TRANSIENTWINDOW`、
  `DwmExtendFrameIntoClientArea` の全面拡張、透明なクリアの組だけである
  （DirectComposition 単体には公開の backdrop brush がない）。
  caption を持たない `WS_POPUP` と `WS_EX_NOREDIRECTIONBITMAP` の組で backdrop が描かれるかは、
  実機でしか確かめられない。
- 透明効果が無効のときとバッテリー節約機能が有効のとき、DWM は独自の fallback 色で塗る。
  この色は §1.3 のテーマ色と一致しないため、検出して不透明へ戻す経路が別に要る。
  build 22621 未満とハイコントラスト（§5.1）でも不透明の経路を保つことになり、
  Acrylic を足しても不透明の描画は省けない。
- 半透明の背景では、下のウィンドウによって文字のコントラストが変わる。
  surface が premultiplied alpha になるため、文字は ClearType ではなく grayscale で描かれる。
- `DwmEnableBlurBehindWindow` は Windows 8 以降では効果がなく、Acrylic の代わりにならない。

デバッグウィンドウ（§4.3）だけは、開発者向けの半透明表示のため `SurfaceAlpha::Premultiplied` で描く。

### 2.2 RenderingEngine

`tsf-tip/src/RenderingEngine.cpp` の `RenderingEngine` が、1 つの popup HWND に対する
D3D11 + Direct2D + DirectComposition + DirectWrite の組を持つ。
ウィンドウは `WS_EX_NOREDIRECTIONBITMAP` で作る。

| メソッド | 役割 |
|---|---|
| `Initialize(hwnd, alpha)` | D3D11 device（hardware、失敗時は WARP）、D2D factory / device、`IDCompositionDesktopDevice`、topmost の composition target、root visual、DWrite factory を作る。`alpha` は surface の合成方法（`SurfaceAlpha::Opaque` は `DXGI_ALPHA_MODE_IGNORE`、`SurfaceAlpha::Premultiplied` は `DXGI_ALPHA_MODE_PREMULTIPLIED`）。§2.1 |
| `ResizeSurface(width, height)` | 物理 px の `IDCompositionSurface` を `Initialize` の `alpha` で作り直して visual に付ける（同じ大きさなら何もしない） |
| `BeginDraw()` | surface 全体の描画を始め、96 DPI・surface 原点基準の `ID2D1DeviceContext` を返す |
| `EndDraw()` | 描画を終えて composition を commit する |
| `failure_stage()` / `failure_hr()` | 直近の失敗段階と HRESULT（描画内容は含まない） |

描画中に `DXGI_ERROR_DEVICE_REMOVED`、`DXGI_ERROR_DEVICE_RESET`、`D2DERR_RECREATE_TARGET` を受けたら
デバイスの組を捨て、次の表示で `Initialize` からやり直す。

`DCompositionCreateDevice2` は `IDCompositionDevice2` を直接返さないため、
`IDCompositionDesktopDevice` で作ってから `IDCompositionDevice2` を QI する。
visual tree は root visual に surface を 1 枚載せるだけとし、背景用の visual は持たない（§2.1）。

`CreateMessageTextFormat(factory, dpi, format)` は、システムのメッセージフォント
（`SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS)` の `lfMessageFont`）の family・太さ・em サイズで
96 DPI の device context 用 text format を作る。読めないときは 9 pt の Yu Gothic UI とする。
`lfHeight` が負なら em サイズとしてそのまま使い、正（セルの高さ）なら
フォントの `designUnitsPerEm / (ascent + descent)` を掛けて em サイズにする。
候補ウィンドウ（両モード）、詳細ポップアップ、デバッグウィンドウはこれを使う。

## 3. DirectWrite 描画

### 3.1 ファクトリと TextFormat

DirectWrite の factory は `DWRITE_FACTORY_TYPE_SHARED` で作る。text format は §2.2 の
`CreateMessageTextFormat` で、システムのメッセージフォントから作る。フォントの family と大きさを
窓ごとに固定しないので、利用者が選んだシステムのフォントと文字サイズに、候補ウィンドウの両モードがそろって従う。

### 3.2 TextLayout

1 行に描く文字列（候補、予測、案内行、secure toast）は折り返さず、はみ出す分は末尾を省略記号にする
（`DWRITE_TRIMMING_GRANULARITY_CHARACTER` と `CreateEllipsisTrimmingSign`）。
劣化バナーと詳細ポップアップの本文は折り返す。
文字はすべて同じ太さで描く。候補番号は候補の本体と同じ色、予測モードのキーの手掛かりは `sub_text` で描く（§4.1・§4.2）。

### 3.3 描画

```cpp
ComPtr<ID2D1RenderTarget> rt;       // DComp surface から取得
ComPtr<ID2D1SolidColorBrush> brush;
// COLORREF は 0x00BBGGRR なので、D2D1::ColorF(UINT32) へ直接渡さず変換する
rt->CreateSolidColorBrush(ToColorF(theme_.text), &brush);

rt->BeginDraw();
rt->Clear(ToColorF(theme_.background));  // 不透明（§2.1）
rt->DrawTextLayout({ pad_x, pad_y }, layout.Get(), brush.Get());
rt->EndDraw();
```

### 3.4 絵文字（カラーフォント）

文字は `DrawTextLayout` / `DrawText` に `D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT` を付けて描く。
本文のフォントに無い絵文字は DirectWrite のフォントフォールバックが Segoe UI Emoji を選び、
COLR のカラーグリフとしてフルカラーで描かれる。
劣化バナーの本文では、本文のフォントに字形がある文字でも、FE0F が付いた範囲は Segoe UI Emoji で描く。
描画経路は文字列によらず共通とし、DWrite-GDI interop のビットマップ経由の描画は使わない。

```cpp
context->DrawTextLayout(origin, layout.Get(), brush.Get(),
                        D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT |
                            D2D1_DRAW_TEXT_OPTIONS_CLIP);
```

## 4. 適用範囲

タスクバーの入力インジケーターに出す入力モードのアイコンは本書 §1 の判定を使わず、
`docs/tsf-deep-integration-spec.md` §4.5 の規則（`SystemUsesLightTheme`）に従う。

### 4.1 CandidateWindow.cpp

候補ウィンドウは 1 つの HWND で、予測モードと候補モードを持つ（`docs/legacy-parity-spec.md` §3.1）。
窓は一度に一方のモードだけを描き、2 つのモードの行を混ぜない。

| | 予測モード（§4.2） | 候補モード |
|---|---|---|
| 出す時機 | 読み入力中、ライブ変換のプレビュー中 | 候補選択中（`Selecting`） |
| 行 | 予測。最大 5 件 | 候補。9 件ずつのページのうち、いまのページの候補 |
| 行頭 | キーの手掛かり（1 件目 Tab、2 件目 Shift+Tab、3 件目以降は空） | ページ内の番号（`1.`〜`9.`） |
| 選択の強調 | 付けない | 選択中の行に付ける |
| 行の下の要素 | 置かない | 案内行、secure toast、劣化バナー |
| 左クリック | 押した行の予測を受理する | 押した行の候補を選んで確定する |
| 支援技術 | 渡さない（§5.2） | TSF の UIElement で渡す（§5.2） |

Space などで候補を求めた時点で予測モードを消し、応答を待つ間は窓を出さない。応答が届いたら候補モードで出す。
窓は表示中のモードを窓プロパティ `azooKey.CandidateWindowMode` で外へ示す（候補モードが 1、予測モードが 2、非表示の間は無し）。
compat-test は窓クラスが同じ 2 つのモードをこれで区別する。
次の規則は、断りのない限り両モードに共通する。

`RenderingEngine`（`SurfaceAlpha::Opaque`）で描き、色は §1.3 の `ThemeColors` を使う。
候補ウィンドウと詳細ポップアップは `WS_POPUP` と `WS_EX_NOREDIRECTIONBITMAP` で作り、
それぞれが `RenderingEngine` を 1 組持つ。詳細ポップアップの組は表示のたびに作り、閉じると捨てる。
枠は `WS_BORDER` ではなく、クライアント領域の内側 1 px に `ThemeColors::border` で描く。
DPI は `docs/copilot-pc-backend-spec.md` §7 の規則（`tsf-tip/include/azookey/tsf/DpiScaling.h`）に従う。

- 文字はメッセージフォントの text format（§2.2 の `CreateMessageTextFormat`）で描き、絵文字は §3.4 で描く。
  行は 1 行で、はみ出す分は末尾を省略記号にする。劣化バナーと詳細の本文は折り返す。
- 窓の幅は DirectWrite で測る。行の高さ、余白、列の構成、配色、クリック領域は
  DPI から決まる値であり、文字の測り方によらない。
  窓の幅だけは、GDI の `GetTextExtentPoint32W` と DirectWrite の測り方の差で数 px 変わりうる。
- `Show` は位置と大きさを決め、その大きさで描いて commit してから `SetWindowPos` で表示する。
  選択の移動、テーマの変更、再試行中の表示はその場で描き直す。
  DirectComposition は最後のフレームを保つので、`WM_PAINT` は描かずに検証だけする。
  表示中にデバイスを失っても、次に描くとき（選択の移動、テーマの変更、`Show`）まで作り直さない。
- `WM_DPICHANGED` の推奨矩形は使わず、表示中なら最後のアンカーで `Show` をやり直す。
  `Show` 自身の `SetWindowPos` が発生させた通知は無視する。
  作業領域や解像度が変わったとき（`WM_SETTINGCHANGE` の `SPI_SETWORKAREA`、`WM_DISPLAYCHANGE`）も、表示中なら最後のアンカーで `Show` をやり直す。
  このとき開いている詳細ポップアップは閉じる。
- 描画に失敗したら窓を表示しない。表示中なら隠す。
  中身の無い窓や前のフレームのままの窓が、クリックで候補を確定させないためである。
  失敗した状態のあいだ、`WM_LBUTTONDOWN` は何もしない。
  候補モードでは、キー操作による候補の選択と確定は、窓の表示に依存せず従来どおり動く。
  予測モードのキーの扱いは表示に依存する（§4.2）。
- 失敗の後は、次の `Show` や状態の変化（選択の移動、テーマの変更など）で描き直しを試み、成功したら表示する。
  劣化バナー、secure indicator、secure toast の表示・非表示・再開も再試行の対象とする。
  `RenderingEngine` の初期化が 3 回続けて失敗したら、次の `Create` まで初期化を試みない。
  `Hide` は失敗した状態を解く。
- 失敗段階と HRESULT は `failure_stage()` / `failure_hr()` で読める。描画内容は含まない。
  `CandidateUiCoordinator` は描画結果の通知を受け、失敗を RuntimeLogger へ記録する
  （イベントと重複抑止は `docs/observability-spec.md` §7.2）。
  成功して表示に戻ったら、保留中の secure toast と劣化バナーを表示する。
  デバイスを失った（§2.2）ときは組を作り直して 1 回だけ描き直す。
- 詳細ポップアップは、描画に失敗したら閉じ、`ShowDetails` / `RenderDetails` は `false` を返す。
  この失敗は候補窓の失敗段階と HRESULT を上書きしない。

候補モードの行と、その下の要素は次の規則で置く。

- 候補は先頭から 9 件ずつのページに分け、窓は選択中の候補を含むページ（いまのページ）の候補だけを描く（M68）。
  行頭の番号はページ内の順番（`1.`〜`9.`）とし、10 件目以降にも全件の通し番号を振らない。ページの区切り、
  数字キーと PageUp / PageDown によるページの扱いは `docs/legacy-parity-spec.md` §1.4「候補のページ」が定める。
  ページは選択から決まり、窓は別にページを持たない。行のクリックは、押した行の候補（全件での index）を選ぶ。
- 注釈の欄（`docs/candidate-rewriter-spec.md` §10.1）は、窓の最大幅から表層形の欄と間隔を除いた幅に収め、超える注釈は
  末尾を省略記号にする。同音異義語の注記（`docs/homophone-notes-spec.md`）もこの欄に描く。
- 候補の行数は 1 ページ分（9 行と件数の小さい方）を上限とし、最後のページの行が少ないときも窓を縮めない。
  空いた行は描かず、クリック領域にもしない。窓の幅は全件の候補で測る。ページを替えても窓の位置と大きさは変わらない。
- 窓は予測モード（§4.2）と同じ anchor の矩形を受ける。矩形は composition 全体の text extent で、アプリが返さないときは
  anchor 点から上へ 16 論理 px のキャレット矩形で代える（`docs/legacy-parity-spec.md` §3.2・§9.1・§9.2）。
  窓の高さは、作業領域のうち矩形の下辺から下の空きと、矩形の上辺から上の空きの広い方に収める。窓はその側に置かれ、
  上へ置くときは窓の下端を矩形の上辺にそろえる。text extent を得たときは、composition の行が高いとき（大きなフォント、
  アプリのズーム）や折り返して複数行になったときも、composition に重ならない（DEV-2104）。キャレット矩形で代えるときは、
  キャレットの行が 16 論理 px を超えると、その分だけ重なりうる（予測モードと同じ）。
  候補の行を 1 行まで減らしても、行の下の要素とともに広い方へ収まらないときは、作業領域の内側へ寄せて重なる。
  1 ページの行が収まらないときは、いまのページのうち選択中の候補を含む連続した行だけを描く。
  選択が描いている範囲の外へ動いたら、その候補が範囲の端に来るだけ範囲をずらす（巡回やページの切り替えで
  ページの先頭や末尾へ移ったときは、その端の範囲を描く）。番号はページ内の番号のままとし、描いている範囲で振り直さない。
  番号キーの意味（`docs/legacy-parity-spec.md` §1.4）と、TSF の UIElement に渡す候補の全件・ページ
  （§5.2）は描く範囲によらない。
- 全件を描ききれないとき（2 ページ以上あるときと、1 ページの行が収まらないとき）は、候補の行の下に
  「選択中の候補の全件での番号/件数」（例 `12/20`）の行を 1 行置き、`sub_text` で描く。
- 行の下の要素は、上から、位置の行、案内行、secure toast、劣化バナーの順に置く。この順は表示の有無で入れ替えない。
- 劣化バナーは窓の幅で本文を折り返し、本文を測った行数（3 行まで）と、ボタンの 1 行の高さにする。
  バナーのために窓の幅は広げない。ただし、窓の幅が `[詳細]` と `[再試行]` を並べる幅（96 DPI で 240 px）に
  満たないときだけ、その幅まで広げる。
- `[詳細]` と `[再試行]` は、枠を持つボタンの形で描き、ポインターが乗っている間は手の形のカーソルにする。
  キーボードでは操作しない（候補選択中のキーの意味を変えないため）。
- 詳細ポップアップの幅は候補ウィンドウの幅とし、96 DPI で 320 px 以上 480 px 以下に収める。高さは本文を測って決め、
  作業領域に収める。本文は、利用者が行う操作を先に書き、ファイルのパス、設定のキー、コマンドは最後にまとめる。

左クリックは、両モードとも、ボタンを押したとき（`WM_LBUTTONDOWN`）に働く。
押してから離すまでマウスを捕捉し（`SetCapture`）、離す操作をアプリへ渡さない。押した結果で窓が隠れても捕捉は解かず、
離したときに、窓の外で離しても解く。詳細ポップアップは押すと閉じ、離す操作は候補ウィンドウが受ける。

クリック領域は `CandidateWindow::HitTest` が決める。
行（予測モードの行を含む）、位置の行、🔒 列、案内行と secure toast 行、劣化バナーと `[詳細]` / `[再試行]` の範囲は描画から独立しており、
キャレット追従の配置計算（`ComputePlacement`、`docs/legacy-parity-spec.md` §9.2）とともに描画方式の影響を受けない。

### 4.2 予測モード（M15）

予測は候補ウィンドウ（§4.1）の予測モードで描く。描き方は候補モードと同じ規則に従う。

- フォント、行の高さ、左右の余白、枠、影（`CS_DROPSHADOW`）、カラーの絵文字（§3.4）、末尾の省略記号（§3.2）は
  候補モードと同じにする。窓の上下に行と別の余白は置かない
- 行は最大 5 件で、スクロールしない。各行の頭に手掛かりの列を置き、1 件目に `Tab`、2 件目に `⇧Tab` を
  `sub_text` で描く。3 件目以降は列を空けたまま描き、行の頭をそろえる
- 番号、選択の強調、案内行、secure toast、劣化バナー、🔒 は描かない
- 左クリックはボタンを押したとき（`WM_LBUTTONDOWN`）に、その行の予測を受理する。候補モードと同じ時機で、離すまでマウスを捕捉する（§4.1）
- 窓の幅は行を測って決め、候補モードと同じ最大幅に収める
- 配置は `docs/legacy-parity-spec.md` §3.2 に従う（composition 全体の text extent の左下。候補モードも同じ矩形で置く。§4.1）
- フェードイン（§6.1）、DPI の変化（`WM_DPICHANGED` の推奨矩形を使わず、最後の anchor で測り直す）、
  テーマの変更、描画の失敗（窓を出さず、失敗の間はクリックを受けない）は §4.1 と同じに扱う

キーの扱い（Tab・Shift+Tab・Esc）は `docs/legacy-parity-spec.md` §3.4 に従い、予測モードの行を実際に表示して
いるかどうかで決める。予測モードの描画に失敗して窓を出せない間は、予測を持たないものとして扱い、Tab・Esc は
予測モードを出していないときと同じに処理する。候補モードで窓が見えていても、予測を受理するキーとしては扱わない。

### 4.3 デバッグウィンドウ（M18-3）

`RenderingEngine`（`SurfaceAlpha::Premultiplied`）で描き、色は §1.3 の `ThemeColors` を使う。
`WS_EX_LAYERED` は使わず、`WS_EX_NOREDIRECTIONBITMAP` の surface に背景色をアルファ 220/255 で塗って半透明にする。
ハイコントラストでは不透明に塗る（§5.1）。
文字はメッセージフォントの text format（§2.2）で grayscale で描き、最新の行から収まる分だけを表示する。
`RenderingEngine` は最初の `WM_PAINT` で作り、UI スレッドだけが触る。

### 4.4 Magic Conversion プロンプト（M16）

Magic Conversion（`docs/ai-backend-spec.md` の M16）の指示を入れるプロンプト窓は、Win32 の標準コントロール
（EDIT・STATIC・BUTTON）で組んだモードレスの窓で出す（`tsf-tip/src/PromptDialog.cpp`）。TIP はアプリのプロセスで
動くので、入れ子のメッセージループを持つモーダルのダイアログは使わない。Enter と Esc は、ダイアログマネージャの
代わりに窓のコントロールで受ける。そのため窓の中の Tab ではコントロールを移らない。窓はアプリのメッセージループで
動くので、アプリがすべてのメッセージに `TranslateAccelerator` を掛ける場合は、窓の中で押したアプリのアクセラレータ
（Ctrl+V など）がアプリの本体に届きうる。この 2 点は実機で確かめる。窓はアプリの最上位の窓の中央（作業領域の内側）に
置き、その窓が自スレッドの窓なら owner にする（別スレッドの窓を owner にすると入力キューが結合する）。利用者が窓を
DPI の違うモニターへ動かしたときは、OS が示す位置へ置き直す（`docs/copilot-pc-backend-spec.md` §7.3）。窓を開くときの
配置で DPI が変わったときは、新しい DPI で中央に置き直す。
文字はメッセージフォント、寸法は窓の DPI に合わせ、色は OS の標準に任せて `ThemeColors` を使わない。挙動は
`docs/legacy-parity-spec.md` §4.3 が定める。設定アプリと統合する M30 で WinUI 3 へ移す。プロンプト窓は候補ウィンドウとは
別の窓であり、§4.1・§4.2 の規則は適用しない。

入力インジケーターの右クリックのメニュー（`docs/tsf-deep-integration-spec.md` §4.5）は Win32 のポップアップメニュー（`TrackPopupMenuEx`）で、OS 標準の見た目に任せ、`ThemeColors` は使わない。本書の適用外である。

### 4.5 設定アプリの API キー入力（M34）

設定アプリの OpenAI API キーは `PasswordBox` で伏字表示する。読み込み時は
`dpapi:` 値を現在の Windows ユーザーで復号し、復号できない値は表示せず警告する。
入力を変更して保存すると DPAPI で保護してから `settings.json` に書く。
削除ボタンは保存時に空文字を書き、その他の設定だけを保存した場合は既存の
暗号化値を保持する。旧形式の平文値は保存時に保護値へ移行する。

### 4.6 設定アプリの辞書ライセンス導線（M53）

設定アプリの「バージョン」ペインにある「ライセンス」欄は、同梱辞書のライセンスと帰属、ONNX Runtime の第三者表記を収めた文書を開く。
参照先は設定アプリ実行ファイルと同じディレクトリの `ThirdPartyNotices.txt` とし、
現在の作業ディレクトリには依存しない。文書の欠落や起動の失敗は InfoBar で知らせる。
辞書ソースの配布判定と辞書の部分の内容の正典は `docs/auto-word-registration-spec.md` §14.9 / §14.10、
配布先の正典は `docs/sideload-packaging-spec.md` §4.1 とする。

別配布の `neologd_lexicon` pack の上流ライセンスと帰属は `ThirdPartyNotices.txt` に含めず、
「辞書」ペインで pack を有効にするときに表示し、同意を得る。表示内容と同意の扱いの正典は
`docs/azdic-physical-layer-spec.md` §15.14「設定アプリでの提示と同意」とする。

## 5. アクセシビリティ

### 5.1 ハイコントラスト対応

```cpp
HIGHCONTRASTW hc{ sizeof(hc) };
SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(hc), &hc, 0);
bool high_contrast = (hc.dwFlags & HCF_HIGHCONTRASTON) != 0;
```

`high_contrast == true` のとき：
- 背景効果を使わない（不透明背景。§2.1 により常に不透明）
- システムテーマ色を `GetSysColor` で取得（§1.3 のハイコントラスト列）
- フォントはハイコントラストでも切り替えず、§2.2 の `CreateMessageTextFormat`（システムのメッセージフォント
  `lfMessageFont`）を使う。このフォントは利用者が選んだシステムのフォントと文字サイズに従うため、
  ハイコントラスト専用のフォントを別に読まない

### 5.2 支援技術への候補の提供

候補を読み上げソフトへ渡す経路は、TSF の UIElement（`ITfCandidateListUIElement`、
`docs/tsf-deep-integration-spec.md`）とする。候補ウィンドウは `WS_EX_NOACTIVATE` でフォーカスを取らず、
UI Automation の Provider を持たない。`UiaRaiseAutomationEvent` などの UIA イベントも発火しない
（このイベントは Provider を要し、Provider は TIP の DLL を読み込む全アプリのウィンドウ手続きに
`WM_GETOBJECT` の応答と COM の寿命管理を持ち込むため）。

Narrator / NVDA が候補と選択の移動を読み上げるかは実機で確認する（Human Gate）。読み上げられない場合は、
Provider を置くかどうかを改めて判断する。

予測モード（§4.2）の行は `ITfCandidateListUIElement` に含めず、支援技術へも渡さない。UIElement に含めると、
UI-less のアプリ（`docs/tsf-deep-integration-spec.md` §2）が読み入力中ずっと予測を候補一覧として描き、
予測の行が選択や番号で選べるように見えてしまうためである。UI-less の環境でも予測モードは TIP が描き
（同 §8）、候補モードはアプリが描く（`pbShow == FALSE`）。UIElement の内容と契約は予測モードの有無で変えない。
UIElement には候補の全件を渡し、ページは既定で §4.1 と同じ 9 件ずつの区切りで返す（M68。アプリが `SetPageIndex` で渡した区切りの扱いは `docs/tsf-deep-integration-spec.md` §2.3）。

## 6. アニメーション

### 6.1 候補ウィンドウのフェードイン

候補ウィンドウが非表示から表示に移るときだけ、root visual の不透明度を 0 から 1 へ 150ms で上げる。
予測モードと候補モードのどちらで現れるときも同じである。表示中の候補や予測の更新、選択の移動、
表示中のモードの切り替えでは掛け直さない（Space の後は応答を待つ間に窓を隠すので、候補モードは
非表示から現れ、フェードする）。曲線は cubic の ease-out
（`1 - (1 - t/T)^3`、T = 0.15 秒）とし、`RenderingEngine::FadeIn` が次のように設定して commit する。

```cpp
ComPtr<IDCompositionVisual3> visual;   // root visual（IDCompositionVisual2 から QueryInterface）
ComPtr<IDCompositionAnimation> opacity_anim;
device->CreateAnimation(&opacity_anim);
const double T = 0.15;
opacity_anim->AddCubic(0.0, 0.0f, static_cast<float>(3.0 / T), static_cast<float>(-3.0 / (T * T)),
                       static_cast<float>(1.0 / (T * T * T)));
opacity_anim->End(T, 1.0f);
visual->SetOpacity(opacity_anim.Get());
device->Commit();
```

アニメーションは合成エンジンが進めるので、タイマーは使わない。設定に失敗しても窓は表示する
（不透明度は直前の値、つまり前回のフェードの終値 1 か、新しい visual の既定値 1 のまま）。
アニメーションの設定後に commit だけが失敗したときは、不透明度 1 を置き直してから失敗を返す。
未 commit のアニメーションが次のフレームの commit で確定し、表示中の窓が 0 からフェードし直すのを防ぐため。

### 6.2 選択の移動

選択ハイライトは移動のアニメーションを持たず、選択が変わったら次のフレームで新しい位置に描く。
ハイライトは本文と同じ 1 枚の surface に描いているため、`SetOffsetX/Y` で動かすには
ハイライトを別の visual に分け、本文の surface を透過にする構造変更が要る。移動のアニメーションは
v1.x で扱う。

### 6.3 配慮

表示に移るたびに `SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, ...)` を読み、
「Windows のアニメーション効果」が無効ならフェードせず、不透明度 1 を即座に置く。
読めなかったときは有効として扱う。

## 7. テスト

| テスト | 場所 | 内容 |
|---|---|---|
| テーマ判定と色テーブル | `tsf-tip/tests/theme_colors_test.cpp` | Windows 限定。ハイコントラスト優先と `AppsUseLightTheme` の解釈、Light / Dark の固定表、ハイコントラストのシステム色、`ImmersiveColorSet` の判定 |
| DPI scaling | `tsf-tip/tests/theme_colors_test.cpp`、`tsf-tip/tests/candidate_window_dpi_test.cpp` | 96/144/192 DPI での換算、PMv2 の一時切替と復元、候補ウィンドウのレイアウト metrics |
| 描画 smoke | `tsf-tip/tests/theme_colors_test.cpp` | Windows 限定。`RenderingEngine` で 1 フレーム描画して commit する。`FadeIn` が不透明度のアニメーションと即時の 1 を設定して commit できること。デバッグウィンドウが layered window を使わずに描くこと |
| フェードイン | `tsf-tip/tests/candidate_window_dpi_test.cpp` | Windows 限定。`SPI_GETCLIENTAREAANIMATION` の結果を注入し、非表示から表示に移るときだけフェード（有効時）か即時の不透明度 1（無効時）を設定すること、表示中の再表示と選択の移動では設定しないこと、描画に失敗した表示では設定しないことを確かめる。150ms の見た目は実機で確認する |
| 候補ウィンドウの描画とクリック領域 | `tsf-tip/tests/candidate_window_dpi_test.cpp` | Windows 限定。96/144/192 DPI での `HitTest` の境界。描画内容を WARP のオフスクリーンへ描き、Light / Dark / ハイコントラスト × 96/144/192 DPI で各行・バナー・枠の色を確かめる。絵文字がカラーフォントで描かれること。`WM_DPICHANGED` で推奨矩形を使わずに測り直すこと。色と絵文字の確認は描画内容をオフスクリーンへ描き直したもので、DComp surface、ClearType、デバイスの作り直しは通らない。本番経路は `RenderingEngine` で 1 フレームを commit できることだけを確かめる。初期化と描画の失敗を注入し、窓が表示されずクリックで候補が選ばれないこと、状態の変化で描き直して表示すること、初期化の再試行が 3 回で止まることを確かめる。予測モード（§4.2）は、96/144/192 DPI の `HitTest` で行だけがクリック領域になること、押した行の index が予測用のコールバックだけへ渡ること、手掛かりが 1・2 件目だけに描かれ選択の強調が無いこと、描画失敗の間は窓を出さずクリックを受けないこと、下が溢れると上へ反転して下端を anchor の上辺にそろえること、`WM_DPICHANGED` で推奨矩形を使わず新しい DPI で測り直すこと、両モードが anchor の左下の同じ点でモニタを選ぶことを確かめる。候補が作業領域に収まらないときは、描く行数と描く範囲の計算（選択の移動と巡回）、描いている行から全件の index へのクリック領域の対応、窓が作業領域の高さに収まること、描く行数が anchor の矩形の下辺から下の空きと上辺から上の空きの広い方に収まり、上へ反転した窓の下端が矩形の上辺にそろって高い行や折り返した composition にも重ならないこと、位置の行が `sub_text` で描かれることを確かめる。劣化バナーは、本文を窓の幅で折り返して測った行数（3 行まで）とボタンの 1 行の高さになること、窓の幅を広げず、2 つのボタンの幅に満たない窓だけをその幅まで広げること、`[詳細]` と `[再試行]` に枠が描かれ、その範囲がクリック領域になることを確かめる。詳細ポップアップは、幅が候補窓の幅を 320〜480 px（96 DPI）に収めた値になり、高さが本文の長さで変わることを確かめる。`SPI_SETWORKAREA` と `WM_DISPLAYCHANGE` で表示中の窓だけを測り直し、開いている詳細ポップアップを閉じること、3 行を超えるバナーの本文が 4 行目を描かないことを確かめる。押したときからマウスを捕捉し、押した結果で窓を隠しても保ち、離したときに解くことを両モードと `[再試行]` で確かめる。詳細ポップアップを押して閉じたとき候補ウィンドウが捕捉すること、描画失敗の間の押下では捕捉しないことは候補モードで確かめる。離す操作がアプリへ届かないことは実機で確認する |
| 候補のページ（M68） | `tsf-tip/tests/candidate_window_dpi_test.cpp` | Windows 限定。10 件以上の候補で、いまのページの候補だけを描き、番号がページ内の `1.`〜`9.` になること、ページを替えても窓の位置・高さ・幅が変わらないこと、最後のページの空いた行を描かずクリック領域にもしないこと、押した行が全件での index を返すことを確かめる。1 ページの行が作業領域に収まらないときは、ページの中で描く範囲が選択とページの切り替えに追従し、位置の行が全件での番号を出すことを確かめる |

実描画の見た目（Dark / Light の切替、DPI 切替、ハイコントラスト、予測モードと候補モードの切り替え）は実機で確認する。
CI はスクリーンショットを撮らない。

## 8. 参照

- DirectComposition: <https://learn.microsoft.com/windows/win32/directcomp/>
- DirectWrite: <https://learn.microsoft.com/windows/win32/directwrite/>
- DWMWA_SYSTEMBACKDROP_TYPE: <https://learn.microsoft.com/windows/win32/api/dwmapi/ne-dwmapi-dwm_systembackdrop_type>
- Mica の利用ガイド: <https://learn.microsoft.com/windows/apps/design/style/mica>
- 既存実装：`tsf-tip/src/CandidateWindow.cpp`
- 予測モードの表示の時機・配置・操作：`docs/legacy-parity-spec.md` §3
