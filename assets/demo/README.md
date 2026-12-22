# 合成データによる実 TUI デモ

![合成 Firefox のタブを選択し、伏せ字の session 候補を表示、戻る・ヘルプを操作する実 TUI 録画](tui.gif)

`tui.gif` は実際の `seshpeek tui` に PTY 経由でキーを送り、その ANSI 出力を
pyte で解釈して Pillow で描画したもの。UI のモックや架空の抽出結果ではない。
公開用 artifact のみを置き、生成器・tests は verification checkout に分離している。

## 実測した対象

- 2026-12-22、Linux/NixOS x86_64、native C17 Release build（`seshpeek 0.6.2`）。
- Source: main `e7ab885` ベースの作業 tree（semantic TUI palette / step indicator と QA 修正差分を含む）。
  録画 build の binary hash は `tui.json` に記録。配布 binary との byte 同一性は主張しない。
- Generator/tests: verification commit `7473b0a` の `tools/demo.py` / `tests/test_demo.py`。
- nixpkgs: `e713fda5ec9fad59317d86214b1ee646a11896ea`（source の flake.lock）。
  Python 3.14.10 / pyte 0.8.2 / Pillow 13.0.0 / DejaVu Sans Mono 2.37。
- 106 列 × 32 行、1096 × 708 pixels、11 frames、15.2 秒でループ。
  フォントファイル、binary、GIF、生成器、承認済み合成 payload、各 screen と
  PTY bytes の SHA-256 は [`tui.json`](tui.json) に記録。
- `j` → `k` → Enter → `j` → Enter → `j` × 26 → `h` → `h` → `?` → `?` → `q`。
  最終 `q` は録画後の終了確認。各 frame は固定 sleep ではなく画面の完了条件で取得し、
  再生時の滞在時間は JSON に固定している。
- 画面上部に工程（Browser → Profile → Tabs → Item → Result）を表示し、
  ref / title / URL / value / warning を意味別の色で区別する。選択行は背景色で強調する。
  warning は黄、error は赤で、status はメッセージ種別に応じて色分けする。

タブ・Cookie は一時領域に新規作成した SQLite / mozLZ4 fixture のみ。
URL は `studio.test` / `docs.test` / `shop.test`、値は `DUMMY-*` / `TEST-*`。
HOME / XDG / TMPDIR は使い捨て領域、desktop environment は引き継がず、
`--profile` と `--redact` を常に指定する。実 profile の指定オプションはない。
HTTP、browser 起動、実 profile の検査、認証成功の検証は行っていない。
これは OS の強制隔離機構を提供するものではなく、合成データ専用の offline 操作である。
デモ実行時も `b` による profile 探索先は使い捨て HOME/XDG に限定される。

初期 CLI の合成 tab 一致、PTY 内に全 dummy 値がないこと、伏せ字の `sessionid`、
正常終了と terminal attributes の復元を生成時に確認する。
verification の `test_demo.py` は実 PTY/GIF、interactive の `q` / SIGTERM 終了を含む
11 tests が成功した。raw PTY bytes や一時 profile は公開・保存しない。

## 再生成

Source checkout の root で実行する。Nix が必要。検証 tools / 描画依存 / font は自動取得する。
既存の browser profile は一切不要。

```sh
./dev test --nix --test integration
./dev demo --nix -- --binary build-dev/nix/normal/seshpeek --output assets/demo/tui.gif
```

Pillow / pyte は開発用だけで、native binary の runtime 依存ではない。
別の binary/UI ではキーの完了条件や scroll 量の更新が必要になる場合がある。
画面には実測 timing / process usage が含まれるため、同じ fixture / 操作を再現しても
GIF や PTY hash が毎回一致するという意味での bit-for-bit 再現性は主張しない。

## 手元で操作する

```sh
./dev demo --nix -- --binary build-dev/nix/normal/seshpeek --run
```

interactive generator 自体は Python 標準 library のみ。終了・捕捉可能な signal で自分の子 process を回収し、
一時 fixture を削除する。録画には `--output /absolute/path/to/tui.gif` を使う。
`--run` と `--output` は同時指定できない。

## CLI 録画

![合成 Firefox の tabs・urls・伏せ字 session 候補を実 CLI で表示](cli.gif)

```sh
./dev demo --nix -- --cli --binary build-dev/nix/normal/seshpeek --output assets/demo/cli.gif
```

`--cli` は `--output` 専用。省略時は従来の TUI、`--run` との併用は不可。
新規作成した使い捨て HOME の `.mozilla/firefox/profiles.ini` に合成 profile の
絶対パスだけを登録し、`seshpeek tabs`、`seshpeek urls`、
`seshpeek session https://studio.test/projects --redact` を実行する。
各 process の実 PTY bytes を描画し、コマンド表示とページ送りだけを脚本化している。
HTTP・実 browser・実 profile・認証検証は使わない。全 command の正常終了、既知の
tab / URL 一致、candidate の role / provenance / 伏せ字、dummy 値の不在を検査する。

Linux/NixOS x86_64 の通常 CMake Release build（`seshpeek 0.6.2`）で収録。
106 列 × 32 行、1096 × 708 pixels、4 frames、13.2 秒。
[`cli.json`](cli.json) に録画時の source commit / dirty 差分 hash、実 binary / generator /
font / 合成 payload / command 出力 / screen / GIF の hash、依存 version と表示時間を記録する。
配布 binary との byte 同一性や timing を含む bit-for-bit 再現性は主張しない。
profile は終了時に削除し、raw PTY log は保存しない。`test_demo.py` 11 tests が成功。
