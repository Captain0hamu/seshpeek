# seshpeek

![seshpeek](assets/brand/logo.svg)

[日本語](README.md) · [Build](BUILDING.md) · [Architecture](ARCHITECTURE.md) · [Contributing](CONTRIBUTING.md)

**Extract persisted browser sessions and credentials into other tools without leaving your terminal.**

`seshpeek` is a native C17 CLI for extracting and exporting browser sessions, cookies, and credentials stored on disk or in local developer environments.
Its built-in TUI, `seshui`, takes you from browser → profile → tab → session candidates or cookies.

## What it reads

- **Browser session state:** persisted tabs / URLs, Firefox session restore, and Chrome SNSS session files.
- **Cookies:** RFC 6265 applicability, scope-preserving cookie records, and Netscape / curl / HAR / Burp JSON / env export.
- **Web storage:** localStorage / IndexedDB / extension storage from Chrome LevelDB or Firefox SQLite offline, and from a selected tab of a managed live instance.
- **Saved passwords:** Chrome `Login Data` / Firefox `logins.json` candidates. Decryption is attempted only when the OS key store / NSS is available, and values remain candidates.
- **Developer artifact candidates:** known local files such as `~/.aws/credentials`, `.env`, and shell history scanned with token patterns.
- **Diff and verification:** `--verify` differential GET responses, `--diff` baseline comparison, and `--relaunch` headless extraction from a temporary profile copy.

Cookies, saved passwords, and artifacts are always candidates, not proof of server acceptance.
`--verify` sends differential GETs to the target URL only when explicitly requested and records response differences; it does not prove authentication or session lifetime.

## See the TUI

![Real seshui interaction with synthetic data only](assets/demo/tui.gif)

Values are hidden by default in the TUI. Press `?` for controls.

After cloning, try it without a real profile (Nix):

```bash
./dev test --nix --test integration
./dev demo --nix -- --binary build-dev/nix/normal/seshpeek --run
```

## Use cases

- **Find tabs:** list persisted Firefox tabs or pipe their URLs into another tool.
- **Restore sessions:** list persisted Firefox and Chrome session entries with `sessions`.
- **Understand scope:** inspect cookies without losing domain, path, container, or partition distinctions.
- **Inspect candidates:** see session / CSRF candidates and the naming rules behind them.
- **Inspect web storage:** use `storage` for localStorage / IndexedDB / extension storage.
- **Inspect saved passwords:** use `passwords` for Chrome / Firefox candidates and their decryption status.
- **Scan developer environments:** use `artifacts` for known credential files, `.env`, and token patterns with scores.
- **Export to other tools:** emit only the cookies applicable to the target URL as Netscape cookies.txt, curl, HAR, Burp JSON, or env.
- **Compare and verify:** use `--diff old.ndjson` for added/removed/rotated records and `--verify` for differential GET responses.
- **Automate:** choose readable terminal output, JSON, or NDJSON.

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

## Install

### Linux x86_64

```bash
curl -fLo seshpeek-install.sh https://github.com/Captain0hamu/seshpeek/releases/latest/download/install.sh
sh seshpeek-install.sh --prefix "$HOME/.local" --path auto --shell bash
export PATH="$HOME/.local/bin:$PATH"
seshui
```

Requires Linux 5.3+, curl, GNU-compatible tools, flock, and timeout.

### Nix — Linux x86_64 / aarch64

```bash
nix profile install github:Captain0hamu/seshpeek
seshui
```

One-off use:

```bash
nix run github:Captain0hamu/seshpeek -- --help
nix run github:Captain0hamu/seshpeek#seshui
```

Linux builds support Firefox and conditional Chrome inspection. Experimental macOS support covers Firefox offline and Google Chrome offline (source implementation; native Chrome/Keychain verification pending); managed live is unsupported on macOS.
New P1–P3 / 1.0 features are implemented in source with Linux synthetic tests and synthetic-loopback smokes against Firefox 162 and Google Chrome 159 using dedicated temporary profiles; see [docs/VALIDATION.ja.md](docs/VALIDATION.ja.md) for the validation record, which remains the source of truth.
macOS native Chrome/Keychain validation, real Google Chrome on aarch64, and real-site credential validation remain unverified; Windows is unsupported. Chrome offline support depends on key storage and encryption format.
See [Build](BUILDING.md) for dependencies and source builds, and `seshpeek --help` for commands.
The development branch and latest published release may differ: check [Releases](https://github.com/Captain0hamu/seshpeek/releases).

Uninstall an installer-managed installation:

```bash
sh seshpeek-install.sh --prefix "$HOME/.local" --uninstall
```

[MIT License](LICENSE)
