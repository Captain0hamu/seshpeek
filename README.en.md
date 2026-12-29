# seshpeek

![seshpeek](assets/brand/logo.svg)

[日本語](README.md) · [Build](BUILDING.md) · [Architecture](ARCHITECTURE.md) · [Contributing](CONTRIBUTING.md)

A C17 CLI for extracting and exporting browser sessions, cookies, and credentials for other tools.

## Features

- **TUI `seshui`** — pick browser → profile → tab → candidates / cookies. Values are hidden by default.
- **Browser data** — tabs / URLs, session restore, web storage, saved password candidates, and cookies.
- **Cookie output** — Netscape / curl / HAR / Burp JSON / env / Playwright `storageState`, static `audit`, and `--verify` / `--diff`.
- **Developer environments** — scan known files such as `~/.aws/credentials`, `.env`, and shell history by token pattern.
- **Agent integration** — local stdio MCP server `seshpeek mcp` (`cookies_for` / `tabs`).

## TUI

![seshui demo](assets/demo/tui.gif)

`l` / `Right` / `Enter` expand the selected cookie, `j` / `k` move, `y` copies its curl command, and `?` shows controls.

## Install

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

See [docs/INSTALL.ja.md](docs/INSTALL.ja.md) (Japanese) and [BUILDING.md](BUILDING.md) for details.

## Examples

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

## Documentation

- [Install (Japanese)](docs/INSTALL.ja.md)
- [Validation record (Japanese)](docs/VALIDATION.ja.md)
- [Development docs index (Japanese)](docs/README.ja.md)
- [Build](BUILDING.md) · [Architecture](ARCHITECTURE.md) · [Contributing](CONTRIBUTING.md)
- `seshpeek --help`

## License

[MIT + NO CLAUDE License (MITNC-1.0)](LICENSE)
