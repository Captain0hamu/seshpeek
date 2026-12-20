# 開発への参加

通常の runtime ビルドは C17 / CMake のみです。browser・検証 checkout は
runtime の依存ではありません。runtime tests は C17 / C++17、検証ツールと smoke は Python 3 です。テスト時だけ、次の入口が検証ツールを自動取得します。

```sh
git clone https://github.com/Captain0hamu/seshpeek.git
cd seshpeek
./dev test --nix
./dev test --nix --test tui
./dev test --nix --sanitize
```

`--nix` は任意です（flakes 有効の Nix が必要）。検証側の lock 済み `#tests` 環境を使い、
アプリ側 flake の override は不要です。省略時は host の C compiler、CMake、pkg-config、
開発 libraries、C++17 compiler、Python 3、テスト用 GI / cryptography / Bash / Zsh / Fish 等が必要です。
依存不足なら `./dev test --nix` を使用してください。

`verification.json` の **exact commit** だけを `.cache/verification` に取得します。
branch tip を追従せず、手入力の SHA や第2 checkout は通常不要です。
`build-dev/host`・`build-dev/nix` 配下を通常 / sanitizer 別に使います。
ソースやテストの未 commit 編集も対象ですが、これは **working tree に対するローカル test** です。
CI / release の clean checkout・exact SHA・provenance 検査を代替しません。

## テストを編集・追加する場合

通常の functional / runtime tests（C harness と C++17 suite）は
application repo の `tests/` に置き、`tests/register_tests.cmake` で登録します。
検証 checkout を編集しなくても、main 側の変更だけで機能テストを追加・修正できます。

```sh
# 例: tests/test_cli.cpp や tests/test_tui.cpp を編集
./dev test --nix --test 'integration|tui'
./dev test --nix --sanitize --test 'offline-extra|integration'
```

release / installer / smoke / 検証ツールの tests（`test_release.py`、`test_installer.py`、
`test_audit.py`、`test_develop.py`、`test_demo.py`、`test_real_firefox_check.py`、
`smoke_*.py` など）は検証 checkout の `tests/` に残し、検証側
`cmake/register_tests.cmake` で登録します。検証側を編集する場合は取得した checkout で
作業 branch を作れます（`.cache/` はアプリ側 Git の対象外）。

```sh
git -C .cache/verification switch -c my-verification-change
# .cache/verification/tests/ や .cache/verification/cmake/register_tests.cmake を編集
./dev test --nix --verification .cache/verification
# 別の検証 checkout も指定可能。指定先への fetch / checkout は行わない
./dev test --verification /path/to/verification --test tui
```

検証側 `cmake/register_tests.cmake` は共通 helper と検証専用 test を登録し、
application 側 `tests/register_tests.cmake` を include します。main / verification の PR と
最終 SHA ペアの固定は maintainer が統合時に扱います。自動 cache の branch や編集は
勝手に破棄しません。

合成 fixture のみ使用し、実 profile・Cookie/token・個人 URL・capture を commit しないでください。
デモは `./dev demo -- --binary /path/to/seshpeek --run` で合成データだけの TUI を起動します。

## 選択・分類の変更先

| 変更する意味 | 実装 | 主な functional tests（application `tests/`） |
|---|---|---|
| domain / path / security / expiry / context の選択 | `src/cookie.c` | Cookie core tests、`test_offline_extra.cpp` / `test_chrome_offline.cpp` / `test_live_protocol.cpp` |
| normalized JSON と borrowed view の境界 | `src/cookie_json.c` | 境界 tests、任意の追加 field / null / 順序の回帰確認 |
| session role / evidence / grouping / warnings | `src/session.c` | `test_session_model.c` / `test_session_model.cpp` |
| session の JSON 互換性・staging | `src/session_json.c` | `test_session_model.cpp`、CLI integration / UX tests |
| tab 選択 / binding 再検証 / short ref・TTL | `src/tab.c` | `test_tab_model.c`、UX / live protocol tests |
| tab / ref cache の JSON 境界 | `src/tab_json.c` | metadata 型・cache schema・順序・追加fieldの回帰確認 |

まず意味を担当する pure core の test を追加し、その後 browser adapter と CLI の回帰を確認します。
単に使わない JSON field を削除して test を通すのではなく、元 record の追加情報が出力まで残ることも確認します。
通常の入口は同じです。

```sh
./dev test --nix --test 'cookie|session|integration'
./dev test --nix --sanitize --test 'cookie|session|integration'
```

tab の変更では、最初に focused test、その後 picker / live / TUI まで確認します。
nullable な binding と、条件省略を許す query を混同しないでください。

```sh
./dev test --nix --test 'tab-model|ux|live-protocol|tui'
./dev test --nix --sanitize --test 'tab-model|ux|live-protocol|tui'
```
