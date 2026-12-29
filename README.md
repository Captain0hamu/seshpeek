# seshpeek

![seshpeek](assets/brand/logo.svg)

[English](README.en.md) · [Build](BUILDING.md) · [Architecture](ARCHITECTURE.md) · [Contributing](CONTRIBUTING.md)

ブラウザーや開発環境に保存されたセッション・Cookie・資格情報を、他ツールへ渡せる形で抽出・エクスポートする C17 CLI。

## 機能

- **TUI `seshui`** — ブラウザー → profile → タブ → 候補 / Cookie を選択。値は既定で非表示。
- **ブラウザーデータ** — タブ / URL、session restore、Web storage、保存パスワード候補、Cookie。
- **Cookie 出力** — Netscape / curl / HAR / Burp JSON / env / Playwright `storageState`、静的検査 `audit`、`--verify` / `--diff`。
- **開発環境** — `~/.aws/credentials`、`.env`、shell history などの候補を token pattern で走査。
- **エージェント連携** — ローカル stdio MCP サーバ `seshpeek mcp`（`cookies_for` / `tabs`）。

## TUI

![seshui demo](assets/demo/tui.gif)

`l` / `Right` / `Enter` で選択中の Cookie を展開、`j` / `k` で移動、`y` で curl コマンドをコピー、`?` で操作一覧を表示。

## インストール

### Linux x86_64

```bash
curl -fLo seshpeek-install.sh https://github.com/Captain0hamu/seshpeek/releases/latest/download/install.sh
sh seshpeek-install.sh --prefix "$HOME/.local" --path auto --shell bash
export PATH="$HOME/.local/bin:$PATH"
seshui
```

### Nix

```bash
nix profile install github:Captain0hamu/seshpeek
seshui
```

詳しい手順・build・対応環境は [docs/INSTALL.ja.md](docs/INSTALL.ja.md) / [BUILDING.md](BUILDING.md) を参照。

## 使用例

```bash
seshpeek tabs urls
seshpeek cookies https://example.test/ --name sessionid
seshpeek cookies https://example.test/app --format playwright > storage-state.json
seshpeek audit https://example.test/
seshpeek storage https://example.test/
seshpeek passwords https://example.test/
seshpeek artifacts --min-score 50
seshpeek session https://example.test/ --json --redact
seshpeek mcp
```

![CLI demo](assets/demo/cli.gif)

## ドキュメント

- [インストール](docs/INSTALL.ja.md)
- [検証記録](docs/VALIDATION.ja.md)
- [開発資料](docs/README.ja.md)
- [Build](BUILDING.md) · [Architecture](ARCHITECTURE.md) · [Contributing](CONTRIBUTING.md)
- `seshpeek --help`

## ライセンス

[MIT + NO CLAUDE License (MITNC-1.0)](LICENSE)
