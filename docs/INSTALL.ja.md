# Install / update / rollback / uninstall

[0.6.6 を公開済み](https://github.com/Captain0hamu/seshpeek/releases/tag/v0.6.6)。配布 binary / installer の対象は Linux x86_64。
リリース定義は [release.json](../release.json) を正とする。公開当時の検証記録は [VALIDATION](VALIDATION.ja.md) を参照し、
この文書では公開 release assets、検証済み local assets、source/CMake install、Nix を区別する。
開発 working tree の変更は公開済み release の検証・provenance に含まれない。
旧名互換は `MIGRATION.ja.md`（local-only）を参照する。`DISTRIBUTION.ja.md` も local-only。

## 要件と assets

- Linux x86_64のみ。Kernel >=5.3は pidfd API の前提条件で、5.3で動作試験をした証拠ではない。
  今回の kernel 実測は6.18系。新しい kernel でも seccomp / sandbox policy が API を拒否し得る。
- Bootstrap は POSIX sh、Linux/GNU 系の core tools（`stat -c` / `mv -T` 等）、`flock`、`timeout`、
  `sha256sum` または `shasum` を使う。`timeout` は TUI capability probe に使うため設定に関係なく必須。
  GNU grep の byte-offset 出力（`grep -a -F -x -b`）も起動時に検査される。
  Network mode では HTTPS download 用に curl も必要。
  `--path auto` の startup file 編集には `cp --attributes-only --preserve=mode,ownership,xattr`、
  `dd iflag=skip_bytes,count_bytes status=none`、`grep -a -F -x -b` 等も必要
  （`--path print` / `--path none` は startup file を編集しない）。
  BusyBox の同名 command があるだけでは、この bootstrap の要件を満たすとは限らない。
- Installed CLI は native executable。Nix / Python / compiler は CLI の runtime 要件ではない。
  Browser / geckodriver / OS key service の要件は `DISTRIBUTION.ja.md`（local-only）。
- 署名・notarization は提供していない。`SHA256SUMS` は同じ配布元の unsigned checksum で、
  破損検出であり署名者の真正性を保証しない。署名済みとは表示しない。

0.6.6 の asset names（通常の release asset 10件、`SHA256SUMS` は自身を除く9 entries）:

```text
seshpeek-0.6.6-linux-x86_64
seshpeek-0.6.6-linux-x86_64.LICENSE
seshpeek-0.6.6-linux-x86_64.THIRD_PARTY_NOTICES
seshpeek-0.6.6-linux-x86_64-materials.tar.gz
seshpeek-0.6.6-source.tar.gz
PROVENANCE.txt
SHA256SUMS
install.sh
release.json
README.txt
```

Binary だけでなく対応する source / notices / relink materials の取得経路も保持する。
`PROVENANCE.txt` は source と verification/tooling の40桁 commit を記録し、
`seshpeek-<version>-source.tar.gz` は application source archive、
`...-materials.tar.gz` の `build/provenance.json` は split-source の store path / commit / tree hash を記録する。
これらは provenance 情報であり、暗号学的な署名・attestation ではない。
同じ配布元の unsigned checksum は破損検出であり、署名者の真正性を保証しない。署名済みとは表示しない。

## 1. 配布 binary をユーザー領域へ導入

既定 prefix は `$HOME/.local`。実行ファイルは `$HOME/.local/bin/seshpeek` と旧名 `bsess`。
TUI 対応 binary が bounded capability probe を通った場合だけ `seshui` alias も追加される。
Nix、compiler、管理者権限は通常利用に不要。

<a name="公開030の-network-install"></a>
### 公開0.6.6の network install

[Release](https://github.com/Captain0hamu/seshpeek/releases/tag/v0.6.6) の固定 version の `install.sh` を
file として保存する。Main や別 version の script を混用しない。
0.3.0 tag の installer は PATH 自動設定以前の別 script であり、0.6.6 の手順には使わない。
Download と実行を分離し、`curl | sh` は使わない。

```bash
curl -fL -o seshpeek-install-0.6.6.sh \
  https://github.com/Captain0hamu/seshpeek/releases/download/v0.6.6/install.sh
less seshpeek-install-0.6.6.sh
sh seshpeek-install-0.6.6.sh --version 0.6.6 --prefix "$HOME/.local" \
  --path auto --shell bash --dry-run
sh seshpeek-install-0.6.6.sh --version 0.6.6 --prefix "$HOME/.local" \
  --path auto --shell bash
export PATH="$HOME/.local/bin:$PATH"
seshpeek --version
seshpeek --help
```

`--path auto` は既定。startup file を変更したくない場合は `--path none`、手動設定用 command の表示だけなら
`--path print` を使う。`--dry-run` は prefix も startup file も作成しない。
同じ配布元の unsigned checksum は署名や配布元の真正性保証ではない。
公開 binary の SHA-256 と公開当時の検証記録は [VALIDATION](VALIDATION.ja.md) を参照する。
同じ配布 assets を手元に保存した場合は次の手順も使える。

### 手元の検証済み assets から導入

Script を読んでから、absolute な asset directory と user prefix を明示する。
既存の未知の files / symlinks を上書きしない。`--dry-run` は prefix を作成しない。

```bash
less /absolute/path/to/release-assets/install.sh
sh /absolute/path/to/release-assets/install.sh \
  --artifact-dir /absolute/path/to/release-assets --prefix "$HOME/.local" --path none --dry-run
sh /absolute/path/to/release-assets/install.sh \
  --artifact-dir /absolute/path/to/release-assets --prefix "$HOME/.local" --path none
export PATH="$HOME/.local/bin:$PATH"
seshpeek --version
seshpeek --help
```

現行0.6.6 installer は `--path auto` のときだけ shell startup / PATH を自動編集する。
sudo、browser 設定変更、既存 profile の移動、daemon 常駐は行わない。
Network mode も固定 version と HTTPS / checksum を使う。install は `SHA256SUMS` と binary / LICENSE /
THIRD_PARTY_NOTICES を検証してから generation を原子に切り替える。
source / materials / `PROVENANCE.txt` は install 時に取得・検証しないため、配布物全体を監査する場合は
下記「provenance と完全性確認」を使う。
配布 installer は binary と owned aliases / notices / lifecycle metadata を導入し、
shell completion files や `share/seshpeek` の data は導入しない（これらは source/CMake install と Nix 経路で導入する）。

## PATH を通す

### 現在の shell

Bash / Zsh:

```bash
export PATH="$HOME/.local/bin:$PATH"
seshpeek --help
```

Fish:

```fish
set -gx PATH $HOME/.local/bin $PATH
seshpeek --help
```

### 次回以降も有効にする — 手動

Source/CMake install や installer の `--path none` / `--path print` では必要に応じて行う。
既存の PATH 設定を確認し、同じ行を繰り返し追加しない。

- Bash: `~/.bashrc` に `export PATH="$HOME/.local/bin:$PATH"` を一度追加し、新しい shell を開く。
  Login shell から `.bashrc` を読まない構成では、実際に使う `.bash_profile` / `.profile` 側へ設定する。
- Zsh: `${ZDOTDIR:-$HOME}/.zshrc` に同じ `export` 行を一度追加し、新しい shell を開く。
- Fish: `fish_add_path "$HOME/.local/bin"` を実行する。Fish 自身の user PATH 設定として永続化される。

手動設定は installer の所有物ではないため、uninstall で自動削除されない。
Source install は installer を呼ばず、PATH 自動設定も使わない。

<a name="開発版-main-installer-所有の-path-設定"></a>
### Installer 所有の PATH 設定

公開0.6.6と main の installer は `--path auto|print|none` と `--shell bash|zsh|fish` を使える。
0.3.0 tag の script には PATH 自動設定がない。固定 version の script と main の script は同一とは限らないため、
`install.sh --help` で flags を確認し、内容を読んだ上で version の一致する assets を指定する。

```bash
less /absolute/path/to/verified-assets/install.sh
sh /absolute/path/to/verified-assets/install.sh \
  --artifact-dir /absolute/path/to/verified-assets \
  --prefix "$HOME/.local" --path auto --shell bash --dry-run
sh /absolute/path/to/verified-assets/install.sh \
  --artifact-dir /absolute/path/to/verified-assets \
  --prefix "$HOME/.local" --path auto --shell bash
```

| Option | 動作 |
|---|---|
| `--path auto` | 既定。対応 shell の startup file に所有 block を冪等に追加する |
| `--path print` | Startup file を変更せず、手動設定用 command を表示する |
| `--path none` | PATH 設定を行わない |
| `--shell bash\|zsh\|fish` | 任意。省略時は `$SHELL` の basename で判定する |
| `--dry-run` | Startup file を含め、変更しない |

Shell 未設定 / 未対応なら自動編集せず案内する。明示指定が必要なら `--shell` を使う。
自動設定先は次のとおり。

- Bash: `~/.bashrc` と login profile 一つ。既存の `.bash_profile` → `.bash_login` → `.profile` の順で選び、
  どれもなければ `.profile` を使う。
- Zsh: `${ZDOTDIR:-$HOME}/.zshrc` と `.zprofile`。
- Fish: `${XDG_CONFIG_HOME:-$HOME/.config}/fish/config.fish`。

設定後は新しい terminal を開くか、installer が表示した現在の shell 向け command を実行してから
`seshpeek --help` を使う。**子 process の installer は、親 shell の環境を変更できない。**

Home Manager / Nix 等で startup file を管理している場合、symlink を上書きしない。
`--path print` または `--path none` を選び、表示された PATH 相当を自身の宣言的な設定へ組み込む。
Symlink、他者所有、hardlink、不正な権限、変更された所有 block 等は自動編集を拒否する。
拒否を避けるために既存設定を削除したり、symlink を通常 file に置き換えたりしない。
Prefix / assets 自体の安全な path 検査は `print` / `none` でも維持される。

PATH 自動設定は `PREFIX/share/.seshpeek-path-<shell>/` に利用する snippet と所有記録を残す。
Rollback は startup file を変更しない。Uninstall の既定 `auto` は検証できた自身の block / snippet のみ除去し、
周囲のユーザー設定と小さな所有記録を残す。編集済み / unsafe な設定は診断して保持する。
`--uninstall --path print` / `none` は PATH cleanup も行わない。
現在開いている shell の PATH は uninstall 後も自動変更されない。
公開0.6.6 を含む installer の PATH / lifecycle 検証記録は [VALIDATION](VALIDATION.ja.md) を参照する。

## 2. 通常の Linux source install

[Debian / Ubuntu・Fedora・Alpine の build 手順](../BUILDING.md) を参照する。
`cmake --build build` の後、`cmake --install build --prefix "$HOME/.local"` は
`seshpeek`、旧名 `bsess`、TUI 名 `seshui` の各 symlink、`share/seshpeek` の data、
Bash / Zsh / Fish の3 entrypoint 分9個の completion files を導入する
（completion は `-DBSESS_INSTALL_COMPLETIONS=OFF` で無効化可能。cross build の generator 要件は BUILDING を参照）。
CMake install は shell 設定を変更せず、installer の version / rollback / ownership 管理や
release の notices / materials / provenance 導入も行わない。同じ prefix で混在させない。
その後は上記の PATH 設定で `seshpeek` を直接実行する。
macOS は [Homebrew + 実験的 Firefox / Chrome offline source build](../BUILDING.md) を使う。
Native CI の synthetic gate は Firefox offline 範囲で記録があるが、Chrome offline は source 実装のみで
native build / 実 Chrome / 実 Keychain は未検証。Mac 配布 binary / installer、signing / notarization は未提供。

## 3. Nix — Linux の任意経路

Checkout から `nix run . -- --help` で一時実行、`nix profile install .` でユーザー profile へ導入できる。
PATH は Nix 自身の導入設定を使い、この installer の PATH block は使わない。
NixOS system 設定を変更する必要はない。開発環境は `nix develop`。
Flake 出力は Linux x86_64 / aarch64。Native ARM の検証は別 gate であり、公開 release / `release.json` の
配布 target は `linux-x86_64` のみ。Nix package は CMake install rules を使い、installer の lifecycle 管理は持たない。
macOS にこの Nix 手順は案内せず、上記 Homebrew 経路を使う。

## Lifecycle と中断時

```bash
# 別の固定 version の検証済み assets が用意できた場合のみ:
sh /absolute/path/to/new-assets/install.sh --prefix "$HOME/.local" \
  --update --version X.Y.Z --artifact-dir /absolute/path/to/new-assets
sh /absolute/path/to/release-assets/install.sh --prefix "$HOME/.local" --rollback
sh /absolute/path/to/release-assets/install.sh --prefix "$HOME/.local" --uninstall
```

`X.Y.Z` は実際に用意した固定 version に置き換える。Test-only version を公開版として案内しない。
Install は既存所有 installation があると `--update` を要求し、update は existing installation と新しい version が必要。
すでに current/previous に保持された version は再導入せず、同じ current version への `--update` は
PATH 設定の確認だけを行う。Network update は固定 version の URL から取得し、asset 指定時は `--artifact-dir` を使う。
Rollback は local の検証済み current / previous を切り替えるだけで、download も startup file 変更も行わない。
したがって rollback 先は直前の previous のみで、それより古い世代は保持されていても rollback target にはならない。

TUI alias `seshui` は installer が verified binary に bounded capability probe（`__complete tui`）を行い、
合格した generation だけに作成する。TUI 対応のない旧 generation への downgrade / rollback では所有 alias を除去し、
復帰時は capability を再確認して再作成する。旧名 `bsess` は常に同じ binary への symlink。
`--dry-run` は journal / retirement の復旧要否だけを検査して固定 URL などを表示し、prefix や startup file を変更しない。

Concurrent operation は `flock` で拒否する。Install / update / rollback は検証付き journal と atomic pointers を使い、
SIGTERM / SIGKILL 中断後の次回実行で復旧する。壊れた journal / ownership / checksum は推測して上書きせず error。
Verified older generations と小さな history journals は uninstall まで保持するため、disk 上に previous 一世代だけとは限らない。
Uninstall は検証した owned files のみを対象とし、prefix 内の無関係な files を残す。
検証できない abandoned material は診断を出して保持する。残存物を解決するために prefix 全体を削除しない。

Uninstall は canonical root を atomic に退役先へ移し、checksum 付き receipt で中断後の cleanup を再開する。
Canonical root の作成・退役・復旧・EXIT cleanup は同じ stable prefix lock で直列化し、
旧 process が再作成後の新 root を片付けないようにする。
`PREFIX/share/.seshpeek-installer.lock` は uninstall 時も unlink せず、reinstall 後も同じ inode を使う。
`PREFIX/share/.seshpeek-retired.XXXXXXXX/` 内にはサイズ制限付きの小さな receipt を意図的に残す。
したがって「uninstall は PREFIX/share を空にする」「lock を毎回削除する」という契約ではない。
未検証 draft は保持し、receipt の検証ができなければ推測して削除しない。

## provenance と完全性確認

配布元の `SHA256SUMS` は0.6.6では自身を除く9 entries を持ち、binary を含む全 asset の破損検出に使う。
Installer 自身も network / `--artifact-dir` mode で `SHA256SUMS` と binary / LICENSE / THIRD_PARTY_NOTICES を検証するが、
source / materials / `PROVENANCE.txt` は install 時に取得・検証しない。配布物全体を保存して監査する場合は、
全 asset を同じ directory に置いて次を実行する。

```bash
cd /absolute/path/to/release-assets
sha256sum -c SHA256SUMS
cat PROVENANCE.txt
```

`PROVENANCE.txt` は source と verification/tooling の40桁 commit を記録する。
`...-source.tar.gz` は application source の Git archive、`...-materials.tar.gz` は application / verification の
split source snapshot、`inventory.json`、notices、build recipe、`build/provenance.json`、relink objects / inputs /
tool を収録し、展開後は同梱の materials `SHA256SUMS` を検証できる。
`release.json` は名前・version・entrypoint・配布 target の固定 metadata。
これらは来歴情報であり、署名・notarization・remote attestation ではない。
同じ配布元の `SHA256SUMS` は署名や配布元の真正性保証ではない。

## 開発者向け明示 smoke

通常の functional / runtime tests は application repo の `tests/` に置く。共通テスト harness、
release / installer / smoke / 検証ツールの tests と配布用 `tools/` は `verification.json` で固定した
外部 verification checkout に置く（テスト手順と編集先は [CONTRIBUTING](../CONTRIBUTING.md) を参照）。
開発 main の installer は verification checkout の `install.sh.in` から
`tools/build-release.py --source-dir /absolute/path/to/application --generate --output-file /absolute/path/outside/install.sh`
で生成する。application repo やその source tree 内に `install.sh` を置かない。

`smoke_install.py` は private temporary prefix だけを使用し、通常のユーザー install を変更しない。
別途 build した test-only upgrade binary が必要。公開 asset を生成・公開する harness ではない。

```bash
python3 /absolute/path/to/verification/tests/smoke_install.py \
  /absolute/path/to/release-assets \
  --source-dir /absolute/path/to/application-checkout \
  --upgrade-binary /absolute/path/to/test-only-upgrade/seshpeek --upgrade-version 0.5.7
```

`--upgrade-version` は適用先 version と異なる test-only の固定 version に置き換える（上の 0.5.7 は未公開の例）。
Install / aliases / help、native CLI synthetic suite、test-only update、rollback、再度 CLI suite、
uninstall / reinstall / uninstall と foreign files 保持、stable lock の device / inode 不変を確認する。
友人端末でもまず synthetic data を使い、browser data を共有しない。
