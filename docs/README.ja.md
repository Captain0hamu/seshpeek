# 開発資料の入口

更新: 2026-12-20。正式名 `seshpeek` / legacy `bsess`。名前・version の正は [release.json](../release.json)。

GitHub で追跡する文書は [README.ja.md](README.ja.md)（この index）、[VALIDATION.ja.md](VALIDATION.ja.md)、
[INSTALL.ja.md](INSTALL.ja.md)、[DARWIN_EXPERIMENTAL.ja.md](DARWIN_EXPERIMENTAL.ja.md)、
[CHROME_OFFLINE.ja.md](CHROME_OFFLINE.ja.md)。それ以外の `docs/*.md` と `AGENTS.md` は
ローカル限定（未追跡）で、この文書ではコード表記にしている。

## 製品定義

`seshpeek` は、ローカルのブラウザや開発環境に保存されたセッション／資格情報を、
Netscape cookies.txt、curl、HAR、Burp JSON、env など他ツールへ渡せる形で抽出・エクスポートする native C17 CLI。
ブラウザ保存データの閲覧ツールではない。`fetch` は抽出であり、認証リクエストやサーバ検証ではない。

## Active goal

`GOAL.ja.md`（local-only）が現在の active goal。
product 再定義、優先度 P0〜P3、milestone 0.6〜1.0、macOS Google Chrome offline 対応の境界を定める。
旧 `GOAL_*.ja.md` は破棄し、この文書へ統合した。

現状の要約:

- P0 / milestone 0.6: RFC 6265 適用判定、export formatter（netscape / curl / har / burp-json / env）、
  `--include-expired`、同一 scope 重複の最新優先と stderr 警告、read-only private snapshot を source に実装。
  Linux の synthetic smoke のみ実施。実ブラウザ・macOS 実機の検証は別途。
- macOS Google Chrome offline: profile discovery、Darwin v10 復号定数、read-only Keychain adapter を source に実装。
  この Linux 環境では native build / 実 Chrome / Keychain を検証していない。
- Darwin の managed live は未対応（`BS_UNSUPPORTED`）。
- P1〜P3（ライブ取得、自前 WebSocket、storage/session restore、保存パスワード、非ブラウザ artifact、
  `--verify`、`--diff`、スコアリング）は source 実装済み。Linux synthetic tests と Firefox 161 /
  Google Chrome 158 の隔離 temp profile 実ブラウザ smoke、実 Secret Service / NSS SDR 復号を実施済み。
  macOS 実機 / Keychain / 実 KWallet daemon 等の未検証範囲は [VALIDATION.ja.md](VALIDATION.ja.md) を正とする。

## 読む順

1. Repo root の `AGENTS.md`（local-only）
2. 現行構成と維持する契約: `DESIGN.ja.md`（local-only）
3. Active goal: `GOAL.ja.md`（local-only）
4. CLI reference: `CLI.ja.md`（local-only）
5. 段階・優先度・完了 gate: `ROADMAP.ja.md`（local-only）
6. [実測済みの検証記録](VALIDATION.ja.md)
7. 正式名への移行と互換方針: `MIGRATION.ja.md`（local-only）

## 資料の役割

| 資料 | 内容 / 状態 |
|---|---|
| [VALIDATION](VALIDATION.ja.md) | Build / tests / browser の実測。未検証は未検証と記録 |
| [CHROME_OFFLINE](CHROME_OFFLINE.ja.md) | Chrome offline の ciphertext / provider 根拠 |
| [DARWIN_EXPERIMENTAL](DARWIN_EXPERIMENTAL.ja.md) | Darwin adapter の実装境界と未検証事項 |
| [INSTALL](INSTALL.ja.md) | Installer / update / rollback / uninstall |
| [BUILDING.md](../BUILDING.md) | Native / cross build、依存 API（root の tracked doc） |
| `GOAL.ja.md`（local-only） | **現在の active goal**: 製品定義、P0〜P3、0.6〜1.0、macOS Chrome 境界 |
| `DESIGN.ja.md`（local-only） | 現行 architecture と変えてはいけない契約 |
| `CLI.ja.md`（local-only） | コマンド、出力形式、旧操作の reference |
| `UX.ja.md`（local-only） | 人間向け CLI / TTY 表示の受入条件 |
| `ROADMAP.ja.md`（local-only） | 優先度と milestone 0.6〜1.0 の順序 |
| `CAPABILITIES.ja.md`（local-only） | 現行 backend の対応表と未対応範囲 |
| `BUILDING.ja.md`（local-only） | Native / cross build、依存 API の詳細 |
| `PORTABILITY.ja.md`（local-only） | OS / ABI / 依存の現状 |
| `DISTRIBUTION.ja.md`（local-only） | 配布 build / provenance 方針 |
| `MIGRATION.ja.md`（local-only） | 正式名・旧名互換・環境変数・runtime |
| `THIRD_PARTY.ja.md`（local-only） | 本体 MITNC-1.0 と依存 notices / source / relink 方針 |
| `BENCHMARK.ja.md`（local-only） | 合成 fixture による性能計測手順 |

## 状態の読み方

「実装済み」は source の状態であり、検証完了を意味しない。
「Build 成功」「合成 tests 成功」「実 browser 成功」「対象 OS 実機成功」は別に記録する。
別 OS / 別 CPU / 別 browser build の成功を、現在の一台での実測から推測しない。
