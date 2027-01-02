# ビルドと対応環境

[日本語 README](README.md) · [English README](README.en.md)

通常の C17 build に C++17 compiler・Python・検証 checkout・ブラウザーの同梱は不要です。

## Linux の依存

Debian / Ubuntu:

```bash
sudo apt-get update
sudo apt-get install git build-essential cmake ninja-build pkg-config \
  libsqlite3-dev liblz4-dev libjansson-dev libcurl4-openssl-dev \
  libssl-dev libglib2.0-dev
```

Fedora:

```bash
sudo dnf install git gcc cmake ninja-build pkgconf-pkg-config sqlite-devel \
  lz4-devel jansson-devel libcurl-devel openssl-devel glib2-devel
```

Alpine（community 有効）:

```bash
sudo apk add git build-base cmake ninja-build pkgconf sqlite-dev lz4-dev \
  jansson-dev curl-dev openssl-dev glib-dev
```

## Linux build

```bash
git clone https://github.com/Captain0hamu/seshpeek.git && cd seshpeek
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
cmake --install build --prefix "$HOME/.local"
export PATH="$HOME/.local/bin:$PATH"
```

`cmake --install` は `seshpeek`、旧名 `bsess`、TUI 名 `seshui` の symlink、`share/seshpeek` の data、
Bash / Zsh / Fish の3 entrypoint 分9個の shell completion を導入します。source install は shell startup を変更せず、
installer の所有記録 / update / rollback 管理も使いません。同じ prefix で配布 installer と混在させないでください。
completion は `-DBSESS_INSTALL_COMPLETIONS=OFF` で無効化できます。cross build では
`CMAKE_CROSSCOMPILING_EMULATOR`、同じ version の `BSESS_COMPLETION_EXECUTABLE`、または明示 OFF が必要です。

`BUILD_TESTING` は既定で OFF。HTTP 用 libcurl は必要ですが、WebSocket API は要求しません
（現行 source は built-in RFC6455 transport を使用）。Ubuntu 24.04 標準 curl でもこの build 要件は満たせますが、
runtime の managed browser 検証は別 gate です。

## 配布・install・provenance

- 配布 target は `release.json` の `linux-x86_64` のみ。公開0.6.6 は10 assets / `SHA256SUMS` 9 entries /
  `PROVENANCE.txt` 付きで、`PROVENANCE.txt` は source と verification/tooling の40桁 commit を記録します。
  `SHA256SUMS` は未署名の破損検出で、署名・notarization・attestation ではありません。
- release assets は binary、LICENSE、THIRD_PARTY_NOTICES、materials、source archive、`PROVENANCE.txt`、
  `SHA256SUMS`、`install.sh`、`release.json`、README.txt。materials は split source、notices、build recipe、
  `build/provenance.json`、relink objects / inputs / tool を収録します。
- `install.sh` は固定 version の asset を HTTPS または `--artifact-dir` で検証し、`--update` / `--rollback` /
  `--uninstall` と `--path auto|print|none`（既定 `auto`）を扱います。TUI alias `seshui` は capability probe を
  通った generation にだけ導入されます。Bootstrap は POSIX sh、Linux/GNU core tools、`flock`、`timeout`、
  GNU grep の byte-offset 出力、`sha256sum` / `shasum`、network mode では curl が必要で、
  `--path auto` はさらに `cp --attributes-only` / `dd iflag=...` を使います。
  中断復旧・保持契約の詳細は `install.sh --help` と [docs/INSTALL.ja.md](docs/INSTALL.ja.md) を参照してください。
- 通常の functional / runtime tests は application repo の `tests/` に置きます。
  共通テスト harness、release / installer / smoke / 検証ツールの tests、配布用 `tools/` と installer template は
  `verification.json` で固定した外部 verification checkout に置きます
  （テスト手順と編集先は [CONTRIBUTING](CONTRIBUTING.md)）。
- macOS は配布 binary / installer / signing / notarization を未提供です。

## macOS（実験的・Firefox / Chrome offline source）

Command Line Tools と Homebrew が必要です。

```bash
brew install git cmake ninja pkgconf sqlite lz4 jansson curl openssl@3
git clone https://github.com/Captain0hamu/seshpeek.git && cd seshpeek
export PKG_CONFIG_PATH="$(brew --prefix sqlite)/lib/pkgconfig:$(brew --prefix curl)/lib/pkgconfig:$(brew --prefix openssl@3)/lib/pkgconfig:$(brew --prefix)/lib/pkgconfig"
```

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DBSESS_EXPERIMENTAL_DARWIN=ON
cmake --build build
cmake --install build --prefix "$HOME/.local"
export PATH="$HOME/.local/bin:$PATH"
```

`BSESS_EXPERIMENTAL_DARWIN=ON` は実験的な offline 経路です。Darwin の managed live は未対応です。
Firefox `passwords`（NSS SDR）は、Homebrew `nss`（keg-only の arm64 / x86_64 path）と
`/Applications/Firefox.app/Contents/MacOS/libnss3.dylib` を自動検出します。
`Firefox.app` 同梱の `libnss3.dylib` では同階層の `@rpath/libmozglue.dylib` も先に読み込みます。
別の場所の library を使う場合だけ
`SESHPEEK_NSS_LIBRARY="/path/to/libnss3.dylib"` を指定してください。
境界は [docs/DARWIN_EXPERIMENTAL.ja.md](docs/DARWIN_EXPERIMENTAL.ja.md)、
Chrome offline の方式は [docs/CHROME_OFFLINE.ja.md](docs/CHROME_OFFLINE.ja.md) を参照してください。
上記 `cmake --install` の aliases / completions / data は macOS でも同じ規則で導入されます。

## Nix

```bash
nix build
nix build .#portable
```

通常 package は native ELF、`portable` は材料を含まない static runtime です。
Nix package は CMake install rules を使い、installer の lifecycle / PATH block は使いません。
テストは [CONTRIBUTING](CONTRIBUTING.md)、配布 build / export と installer 生成は
`verification.json` で固定した外部 verification checkout の `tools/` を使います
（手順の詳細は [docs/INSTALL.ja.md](docs/INSTALL.ja.md) を参照してください）。

## 対応範囲

| 環境 | 範囲 |
|---|---|
| Linux x86_64 | Firefox offline / managed BiDi、Chrome managed CDP / 条件付き offline |
| Linux aarch64 | native build・合成 tests、Firefox。実 Google Chrome は未検証 |
| macOS arm64 / x86_64 | arm64 実機（macOS 27.2.1）で native build・CTest 18/18・`seshui` TUI・合成 Firefox offline（`cookies` / `storage` / `passwords` の NSS SDR 復号）を確認済み。`passwords` は Homebrew `nss` と `Firefox.app` 同梱 `libnss3.dylib` の自動検出・`libmozglue.dylib` preload に対応し、`SESHPEEK_NSS_LIBRARY` による明示指定も可能。実 Chrome 159.0.8154.113 は read-only Keychain 取得まで確認済みだが `v11` 暗号のため `cookies` / `passwords` 復号は未対応・未達成（x86_64 は CI のみ） |
| Windows | 未対応 |

Chrome offline Cookie は鍵・暗号形式・OS key service に条件があります。
合成 tests の成功は、特定サイトでの認証成功や全 browser version の互換性を意味しません。
