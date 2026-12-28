# seshpeek

![seshpeek](assets/brand/logo.svg)

[English](README.en.md) · [Build](BUILDING.md) · [Architecture](ARCHITECTURE.md) · [Contributing](CONTRIBUTING.md)

🔎 ブラウザーや開発環境に保存されたセッション／資格情報を、他ツールへ渡せる形で抽出・エクスポートする C17 CLI。

🖥️ 自前の TUI `seshui` では、ブラウザー → profile → タブ → session 候補 / Cookie を選んで確認できます。

## ✨ 取り扱う対象

- 🗂️ **ブラウザーのセッション状態** — 保存済みタブ / URL、Firefox の session restore、Chrome の SNSS session file。
- 🍪 **Cookie** — RFC 6265 の適用判定、scope を保持した Cookie 一覧、Netscape / curl / HAR / Burp JSON / env / Playwright storageState 出力、静的な衛生検査 `audit`。
- 💾 **Web storage** — localStorage / IndexedDB / extension storage。offline は Chrome LevelDB / Firefox SQLite、live は管理 instance の選択タブから取得。
- 🔑 **保存パスワード** — Chrome `Login Data` / Firefox `logins.json` の候補。復号は OS key store / NSS が利用できる場合のみで、値は候補扱い。
- 🧰 **開発環境の資格情報候補** — `~/.aws/credentials`、`.env`、shell history など既知のローカル artifact と token pattern の走査。
- 🧠 **エージェント連携** — ローカル stdio MCP サーバ `seshpeek mcp`（`cookies_for` / `tabs`、既定 redacted）。
- 🔍 **差分・検証** — `--verify` の差分 GET、`--diff` による baseline 比較、`--relaunch` による一時 profile copy からの headless 取得。

> ⚠️ Cookie・保存パスワード・artifact はすべて候補であり、サーバーが受理した証明ではありません。
> `--verify` は明示指定時だけ対象 URL に差分 GET を送り応答差分を記録しますが、認証成功や session の有効期間を証明しません。

> 📜 License: [MIT + NO CLAUDE License (MITNC-1.0)](LICENSE)。MIT 相当の許諾に、Anthropic とその関連主体を対象外とする追加条項（学習・評価等への利用を許諾しない権利留保）を加えたものです。全文と法的条件は [LICENSE](LICENSE) を参照してください。

## 🖥️ TUI

![合成データだけを使った seshui の実操作](assets/demo/tui.gif)

TUI は値を既定で伏せ、`?` で操作説明を表示します。
Cookie 結果は Cookie ごとに折りたたんで表示し、`l` / `Right` / `Enter` で選択中の Cookie の
`{ ... }` 内容だけを展開します。`j` / `k` で Cookie を移動し、展開中の Cookie から移動すると折りたたみます。
選択中 Cookie の curl コマンドは `y` で OSC 52 クリップボードへコピーできます（現在の redaction 状態を維持）。
画面上部に現在の工程（Browser → Profile → Tabs → Item → Result）を表示し、
ref / title / URL / value / warning を意味別の色で区別します。選択行は背景色で強調し、
`--color never`・`NO_COLOR`・`TERM=dumb` を尊重します。

Nix 向けの実 profile を使わないテスト用:

```bash
./dev test --nix --test integration
./dev demo --nix -- --binary build-dev/nix/normal/seshpeek --run
```

## 🚀 使用例

- 📑 **タブを整理する** — 保存済み Firefox タブを列挙し、URL をパイプへ渡す。
- ♻️ **session を復元する** — `sessions` で Firefox / Chrome の保存済みセッションを列挙する。
- 🎯 **scope の違いを調べる** — domain / path / container / partition を混同せず Cookie を確認する。
- 🧩 **session 候補を調べる** — framework の既定名や汎用名による候補と根拠を確認する。
- 💾 **Web storage を見る** — `storage` で localStorage / IndexedDB / extension storage を確認する。
- 🩺 **Cookie の衛生状態を確認する** — `audit` で SameSite/Secure 不整合、過大 scope、長期 expiry、分割 Cookie の欠番を静的に検査する。
- 🔑 **保存パスワードの候補を見る** — `passwords` で Chrome / Firefox の保存パスワード候補と復号状態を確認する。
- 🧰 **開発環境を走査する** — `artifacts` で既知の資格情報ファイル、`.env`、history 中の token 候補をスコア付きで確認する。
- 🔄 **他ツールへ渡す** — 対象 URL に載る Cookie だけを Netscape cookies.txt / curl / HAR / Burp JSON / env / Playwright storageState で出力する。
- 📊 **差分を確認する** — `--diff old.ndjson` で追加・削除・ローテーションを比較し、`--verify` で差分 GET の応答を確認する。
- 🤖 **スクリプト・エージェントへつなぐ** — 人向けの表示と JSON / NDJSON、または `seshpeek mcp` の stdio MCP を用途で選ぶ。

### 💻 コマンド例

```bash
seshpeek tabs urls
seshpeek tabs --details
seshpeek help tabs urls
seshpeek tabs
seshpeek urls
seshpeek sessions
seshpeek session --pick
seshpeek cookies https://example.test/ --name sessionid
seshpeek cookies https://example.test/app --format netscape > cookies.txt
seshpeek storage https://example.test/
seshpeek passwords https://example.test/
seshpeek artifacts --min-score 50
seshpeek cookies https://example.test/ --verify
seshpeek cookies https://example.test/ --diff old.ndjson
seshpeek session https://example.test/ --json --redact
```

![seshpeek CLI demo](assets/demo/cli.gif)

## 📦 インストール

### 🐧 Linux x86_64

```bash
curl -fLo seshpeek-install.sh https://github.com/Captain0hamu/seshpeek/releases/latest/download/install.sh
sh seshpeek-install.sh --prefix "$HOME/.local" --path auto --shell bash
export PATH="$HOME/.local/bin:$PATH"
seshui
```

必要なもの: Linux 5.3+、curl、GNU 系ツール、flock、timeout。

### ❄️ Nix — Linux x86_64 / aarch64

```bash
nix profile install github:Captain0hamu/seshpeek
seshui
```

一時利用:

```bash
nix run github:Captain0hamu/seshpeek -- --help
nix run github:Captain0hamu/seshpeek#seshui
```

ソース build・macOS・対応範囲は [Build](BUILDING.md)、installer の詳細は [docs/INSTALL.ja.md](docs/INSTALL.ja.md)、詳細操作は `seshpeek --help`。

## ✅ 検証状況

- 🐧 **Linux x86_64** — synthetic tests に加え、隔離した一時 profile で実 Firefox 161 / Google Chrome 158 の managed live、offline storage、`cookies --relaunch` を確認済み。
- 🔐 **保存パスワード** — 隔離した実 gnome-keyring (Secret Service) で Chrome `Login Data` v11 の復号、実 NSS SDR で Firefox `encryptedUsername` / `encryptedPassword` の復号を確認済み。
- 🌐 **差分検証** — 合成 Cookie を使った公開 HTTPS endpoint への `--verify` 差分 GET を確認済み（認証成立の証明ではない）。
- 🍎 **macOS arm64** — contributor による macOS 27.2.1 実機確認で native build・CTest 18/18・`seshui` TUI・合成 Firefox offline（`cookies` / `storage` / `passwords` NSS SDR）を確認済み。実 Google Chrome 159 の隔離一時 profile では read-only Keychain 取得までは PASS したが、`v11` 暗号のため `cookies` / `passwords` 復号は未対応です。macOS x86_64 は CI のみ、managed live は未対応です。
- ⏳ **未検証** — 実 KWallet5/6 daemon 経路、実資格情報による認証成立、Windows。macOS の Chrome `v11` 復号と x86_64 実機も未検証です。

実測と未検証範囲の詳細は [docs/VALIDATION.ja.md](docs/VALIDATION.ja.md) を正とします。開発資料の入口は [docs/README.ja.md](docs/README.ja.md) です。
公開最新版と開発 branch の機能は同一とは限りません。[Releases](https://github.com/Captain0hamu/seshpeek/releases) で版を確認してください。

## 🗑️ アンインストール

```bash
sh seshpeek-install.sh --prefix "$HOME/.local" --uninstall
```

[MIT + NO CLAUDE License (MITNC-1.0)](LICENSE)
