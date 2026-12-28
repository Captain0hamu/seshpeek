# seshpeek

![seshpeek](assets/brand/logo.svg)

[日本語](README.md) · [Build](BUILDING.md) · [Architecture](ARCHITECTURE.md) · [Contributing](CONTRIBUTING.md)

🔎 **Extract persisted browser sessions and credentials into other tools without leaving your terminal.**

`seshpeek` is a native C17 CLI for extracting and exporting browser sessions, cookies, and credentials stored on disk or in local developer environments.

🖥️ Its built-in TUI, `seshui`, takes you from browser → profile → tab → session candidates or cookies.

## ✨ What it reads

- 🗂️ **Browser session state:** persisted tabs / URLs, Firefox session restore, and Chrome SNSS session files.
- 🍪 **Cookies:** RFC 6265 applicability, scope-preserving cookie records, Netscape / curl / HAR / Burp JSON / env / Playwright storageState export, and static hygiene `audit`.
- 💾 **Web storage:** localStorage / IndexedDB / extension storage from Chrome LevelDB or Firefox SQLite offline, and from a selected tab of a managed live instance.
- 🔑 **Saved passwords:** Chrome `Login Data` / Firefox `logins.json` candidates. Decryption is attempted only when the OS key store / NSS is available, and values remain candidates.
- 🧰 **Developer artifact candidates:** known local files such as `~/.aws/credentials`, `.env`, and shell history scanned with token patterns.
- 🧠 **Agent integration:** local stdio MCP server `seshpeek mcp` (`cookies_for` / `tabs`, redacted by default).
- 🔍 **Diff and verification:** `--verify` differential GET responses, `--diff` baseline comparison, and `--relaunch` headless extraction from a temporary profile copy.

> ⚠️ Cookies, saved passwords, and artifacts are always candidates, not proof of server acceptance.
> `--verify` sends differential GETs to the target URL only when explicitly requested and records response differences; it does not prove authentication or session lifetime.

> 📜 License: [MIT + NO CLAUDE License (MITNC-1.0)](LICENSE). MIT-style permission plus an additional exclusion reserving rights against Anthropic and its affiliates (including training/evaluation use). See [LICENSE](LICENSE) for the full terms.

## 🖥️ TUI

![Real seshui interaction with synthetic data only](assets/demo/tui.gif)

Values are hidden by default in the TUI. Press `?` for controls.
Cookie results start collapsed per cookie; `l` / `Right` / `Enter` expands or folds only the
selected cookie's `{ ... }` contents, and `j` / `k` moves between cookies (moving away folds the
open cookie). Press `y` to copy a curl command for the selected cookie via OSC 52 while keeping
the current redaction state.
A step indicator (Browser → Profile → Tabs → Item → Result) and a semantic color palette
(ref / title / URL / value / warning) keep the screen readable; the selected row is highlighted.
`--color never`, `NO_COLOR`, and `TERM=dumb` are respected.

After cloning, try it without a real profile (Nix):

```bash
./dev test --nix --test integration
./dev demo --nix -- --binary build-dev/nix/normal/seshpeek --run
```

## 🚀 Use cases

- 📑 **Find tabs:** list persisted Firefox tabs or pipe their URLs into another tool.
- ♻️ **Restore sessions:** list persisted Firefox and Chrome session entries with `sessions`.
- 🎯 **Understand scope:** inspect cookies without losing domain, path, container, or partition distinctions.
- 🧩 **Inspect candidates:** see session / CSRF candidates and the naming rules behind them.
- 💾 **Inspect web storage:** use `storage` for localStorage / IndexedDB / extension storage.
- 🩺 **Audit cookie hygiene:** use `audit` for static SameSite/Secure mismatches, broad domains, long-lived expiry, and split-cookie gaps.
- 🔑 **Inspect saved passwords:** use `passwords` for Chrome / Firefox candidates and their decryption status.
- 🧰 **Scan developer environments:** use `artifacts` for known credential files, `.env`, and token patterns with scores.
- 🔄 **Export to other tools:** emit only the cookies applicable to the target URL as Netscape cookies.txt, curl, HAR, Burp JSON, or env.
- 📊 **Compare and verify:** use `--diff old.ndjson` for added/removed/rotated records and `--verify` for differential GET responses.
- 🤖 **Automate:** choose readable terminal output, JSON, or NDJSON.

### 💻 Examples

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

## 📦 Install

### 🐧 Linux x86_64

```bash
curl -fLo seshpeek-install.sh https://github.com/Captain0hamu/seshpeek/releases/latest/download/install.sh
sh seshpeek-install.sh --prefix "$HOME/.local" --path auto --shell bash
export PATH="$HOME/.local/bin:$PATH"
seshui
```

Requires Linux 5.3+, curl, GNU-compatible tools, flock, and timeout.

### ❄️ Nix — Linux x86_64 / aarch64

```bash
nix profile install github:Captain0hamu/seshpeek
seshui
```

One-off use:

```bash
nix run github:Captain0hamu/seshpeek -- --help
nix run github:Captain0hamu/seshpeek#seshui
```

See [Build](BUILDING.md) for dependencies, source builds, macOS, and platform coverage, [docs/INSTALL.ja.md](docs/INSTALL.ja.md) for installer details (Japanese), and `seshpeek --help` for commands.

## ✅ Validation status

- 🐧 **Linux x86_64:** beyond synthetic tests, managed live, offline storage, and `cookies --relaunch` were verified with real Firefox 161 / Google Chrome 158 using isolated temporary profiles.
- 🔐 **Saved passwords:** Chrome `Login Data` v11 decryption via real gnome-keyring (Secret Service) and Firefox `encryptedUsername` / `encryptedPassword` decryption via real NSS SDR were verified in isolation.
- 🌐 **Differential verification:** `--verify` differential GETs against a public HTTPS endpoint with a synthetic cookie were verified (not proof of authentication).
- 🍎 **macOS arm64:** a contributor reported native build, CTest 18/18, `seshui` TUI, and synthetic Firefox offline (`cookies` / `storage` / `passwords` NSS SDR) verification on real macOS 27.2.1. Isolated real Google Chrome 159 read-only Keychain access passed, but `cookies` / `passwords` decryption failed because Chrome stored `v11` ciphertext (unsupported). macOS x86_64 is CI-only; managed live is unsupported.
- ⏳ **Unverified:** real KWallet5/6 daemon path, authentication with real credentials, and Windows. macOS Chrome `v11` decryption and x86_64 hardware are also unverified.

See [docs/VALIDATION.ja.md](docs/VALIDATION.ja.md) for the validation record and the exact boundary between verified and unverified behavior, and [docs/README.ja.md](docs/README.ja.md) for the development docs index (Japanese).
The development branch and latest published release may differ: check [Releases](https://github.com/Captain0hamu/seshpeek/releases).

## 🗑️ Uninstall

```bash
sh seshpeek-install.sh --prefix "$HOME/.local" --uninstall
```

[MIT + NO CLAUDE License (MITNC-1.0)](LICENSE)
