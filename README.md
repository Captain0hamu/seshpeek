# seshpeek 検証・配布ツール

0.6.x アプリケーションの検証ツールです。runtime のソース・リリース情報は保持しません。
この root に対する `cmake -S .` ではなく、外部 source を指定します。[MIT + NO CLAUDE License (MITNC-1.0)](LICENSE)。

## 日常の編集・テスト（dirty working tree 可）

アプリ checkout で `./dev test --nix` を実行すれば、pin 済みの検証ツール取得と
依存環境の準備を含めて実行できます。SHA の手入力や第2 checkout の手動作成は不要です。
`--nix` を省略すると host の依存を使います。`--sanitize` は別 build directory、
`--test REGEX` は既存 CTest registry の選択です。

検証ツールを編集している場合は、アプリ側から指定します。

```sh
/path/to/application/dev test --nix --verification "$PWD"
/path/to/application/dev test --verification "$PWD" --test tui
```

`tools/develop.sh` は CMake configure / build / CTest と installer 生成だけを行い、
両 working tree の未 commit 編集を許可します。指定 checkout を fetch / checkout せず、
アプリの `build-dev/{host,nix}/{normal,sanitize}` を使用します。
`./dev demo -- --binary PATH --run` は合成データの TUI を起動します。
通常の functional / runtime tests は application repo の `tests/` に置き（C17 / C++17）、
application 側 `tests/register_tests.cmake` で登録します。検証側の `tests/` は
release / installer / smoke / 検証ツールの tests とし、`cmake/register_tests.cmake` で登録します。
検証側 `cmake/register_tests.cmake` は共通 helper を定義した後、application 側の
`tests/register_tests.cmake` を include します（古い source に無い場合は検証側 test のみ登録）。
bootstrap / local runner の合成 guard は `python3 tests/test_develop.py` で実行できます
（アプリ root は `SESHPEEK_SOURCE_DIR` で指定）。ネットワーク・実 browser は不要です。

これは **working tree に対するローカル test** で、release provenance を生成しません。
CI / release には以下の strict な `verify-source.py` を引き続き使います。

## CI / release: 2 roots と exact SHA

アプリケーションと検証ツールを、それぞれ指定済みの **40 桁 commit SHA** で別々に checkout してください。
両方とも未追跡ファイルを含め clean である必要があります。以下のパス・SHA は実際の固定入力に置換します。

```sh
export SESHPEEK_SOURCE_DIR=/absolute/path/to/application
export VERIFICATION_DIR=/absolute/path/to/verification
export SOURCE_SHA=APPLICATION_COMMIT_SHA40
export VERIFICATION_SHA=VERIFICATION_COMMIT_SHA40
export BUILD_DIR=/absolute/path/outside-both-checkouts/tests
```

`source/verification.json` があれば検証 SHA の一致も確認します。ビルド・証跡は両 root の外に置きます。
`interface.json` が分離インターフェースを定義し、CMake には `BSESS_VERIFICATION_DIR` で検証 root を渡します。

## tests / native

Nix（flakes 有効）を使う例です。`#tests` は検証依存を提供する開発環境です。

```sh
nix develop "$VERIFICATION_DIR#tests" -c python3 "$VERIFICATION_DIR/tools/verify-source.py" \
  --source "$SESHPEEK_SOURCE_DIR" --source-sha "$SOURCE_SHA" \
  --verification-sha "$VERIFICATION_SHA" --build "$BUILD_DIR" --mode tests
```

`tests` は installer を build 内に生成し、外部 source のビルドと CTest を実行します。
`--sanitize` で ASan/UBSan、`--mode native` でテストなしのビルド、`--mode check` で入力検査のみ。
異なる mode / SHA / sanitizer 設定には別の build directory を使います。
結果と両 commit は `BUILD_DIR/verification-evidence.json` に記録されます。

実 keyring / NSS の smoke は合成一時 profile だけを使い、隔離 D-Bus session 内で
gnome-keyring と NSS tools を起動します。`#browsers` 環境で実行します。

```sh
nix develop "$VERIFICATION_DIR#browsers" --no-write-lock-file -c \
  python3 "$VERIFICATION_DIR/tests/smoke_passwords.py" /absolute/path/to/seshpeek
nix develop "$VERIFICATION_DIR#browsers" --no-write-lock-file -c \
  python3 "$VERIFICATION_DIR/tests/smoke_chrome_relaunch.py" /absolute/path/to/seshpeek
```

### smoke / manual tool matrix

| tool | role | how to run |
|---|---|---|
| `tests/smoke_live.py` | real Firefox/Chrome live smoke | manual (or inside `tools/test-distros.sh` / `tools/test-debian.sh`); `--browser firefox\|chrome` in `#browsers` |
| `tests/smoke_chrome_offline.py` | real Chrome + gnome-keyring offline smoke | manual (also called by `tools/test-debian.sh`); binary path in `#browsers` |
| `tests/smoke_passwords.py` | real gnome-keyring + NSS password smoke | manual; binary path in `#browsers` |
| `tests/smoke_chrome_relaunch.py` | real Google Chrome relaunch smoke | manual; binary path in `#browsers` |
| `tests/smoke_install.py` | temporary-prefix installer lifecycle | manual; assets dir + `--upgrade-binary` + `--upgrade-version` |
| `tests/benchmark.py` | synthetic fresh-process benchmark | manual; binary path, optional `--rows` / `--rounds` / `--python-reference` |
| `tools/probe-darwin-chrome.sh` | read-only macOS SDK/Chrome probe | manual on native macOS; new evidence directory (non-Darwin exits 4) |
| `tools/test-debian.sh` | disposable Debian Firefox/Chrome/keyring gate | manual; Docker + pinned downloads, `SESHPEEK_SOURCE_DIR` or `--source` |

CI runs CTest (including host-tool guards: `verify-source-guards` / `darwin-probe-guards`
and release/installer/audit/develop guards) plus `tools/test-distros.sh` portability.
The table above is opt-in/manual unless invoked by those scripts.

## portable / export

```sh
PACKAGE=$(sh "$VERIFICATION_DIR/tools/build-portable.sh" --source "$SESHPEEK_SOURCE_DIR")
nix develop "$VERIFICATION_DIR#tests" -c python3 "$VERIFICATION_DIR/tools/export-portable.py" \
  "$PACKAGE" /absolute/path/outside-both-checkouts/materials --archive
```

portable は clean な両 checkout の commit を固定して Nix ビルドします。
export は実際の derivation 入力から `source/application` と `source/verification` を収録し、
`build/provenance.json`、`SHA256SUMS`、2 roots の再ビルド手順 `build/rebuild.sh` を出力します。
通常の source 側 runtime ビルドにはこの checkout や Python は不要です。
配布材料では共通 lock と異なる nixpkgs override を拒否します。
コピーした2 roots の再ビルドは可能ですが、Git revision がないため再 export は拒否します。

## workflow

`.github/workflows/verify-source.yml` は reusable workflow です。呼出側では workflow 自体も検証 commit に固定し、
`source_repository`、`source_sha`、`verification_sha` に repository と同じ exact SHA ペアを渡します。
CI は `source/` と `verification/` に分離して checkout し、テスト・配布証跡に両 SHA を記録します。
リリース準備は `prepare_release: true`、公開処理は別の `publish-assets.yml` が担当します。
branch tip をジョブごとに解決し直さず、既存 tag / release は変更しません。
