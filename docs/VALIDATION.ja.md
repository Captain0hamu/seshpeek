# 検証記録

実施日: 2026-12-09。別環境・別 browser build の互換性を保証する記録ではない。
自動 tests と fixture smoke は合成データのみ。
実サイト手動確認の節に限り、ユーザーの明示許可を得て既存 Firefox profile を読み取った。
実 Cookie/profile、account identity、応答 HTML は repo・検証ログへ保存していない。

現行状態の目安（2026-12-29）: 公開 release は `v0.6.6`（main `6a5960e` / verification `7473b0a`、latest）。
`v0.6.6` は TUI の curl コピー（OSC 52）、Playwright `storageState` 出力、`audit` 静的衛生検査、
`mcp` stdio サーバを追加し、macOS CI で見つかった TUI クリップボード描画順と UX test の lifetime 不具合を修正した release。
公開文書の index は [README.ja.md](README.ja.md)。以下の各節は実施時点の記録としてそのまま保持する。

## Release 0.6.2（TUI 配色・工程表示・C++17 tests、2026-12-21）

- 固定 pair: main `613872d6c5df5673df2e4cca0b37835be234c12d`、verification
  `7473b0ad65a6c8361963fd35083b76af05a262e4`。annotated tag `v0.6.2` を push。
- 変更:
  - `src/tui_render.c`: 256-color semantic palette を追加。brand / heading / label / ref /
    URL / title / value / warning / error / dim / JSON key・punctuation・number・literal を
    情報種別ごとに固定色で表示し、選択行は背景色（`48;5;53`）で強調。`--color never`・
    `NO_COLOR`・`TERM=dumb` では SGR を出さず、色除去後の出力は従来の plain 出力と一致。
    画面上部に工程表示（`1/5 Browser` → `2/5 Profile` → `3/5 Tabs` → `4/5 Item` → `5/5 Result`、
    URL editor は `3/5 URL`）を追加。help / footer のキー説明と status を状態別に色分け。
    制御文字・Unicode の escape、viewport 上限、選択行、horizontal scroll の挙動は維持。
  - `src/main.c`: `help tui` に工程表示・semantic colors・`NO_COLOR` の説明を追加。
  - `tests/test_tui_render.c`: palette の SGR、色なし時の byte 一致、選択行、help、URL editor を検査。
  - `tests/test_tui.cpp`: 実 PTY で工程表示・palette・`--color never`・`help tui` を検査。
  - `assets/demo/tui.gif` / `cli.gif` と JSON を新 UI で再録画（合成 Firefox fixture のみ、
    `test_demo.py` 11 tests PASS）。
  - `release.json` / `include/bsess_brand.h` を `0.6.2`、README / BUILDING / INSTALL /
    DARWIN_EXPERIMENTAL / assets/demo/README を更新。
- ローカル実測（Linux/NixOS x86_64）:
  - Release 全 CTest 33/33 PASS（`--parallel 4`、75.82秒 / 75.91秒）。ASan/UBSan 全 CTest
    33/33 PASS（90.68秒）。`tui-render` / `tui-input` / `tui-job` / `tui` は Release・ASan とも PASS。
  - `DEMO_BINARY=build-dev/nix/normal/seshpeek` で `test_demo.py` 11/11 PASS。
- CI: main push `50709590985` は identity / native / portable / darwin arm64・x86_64 /
  portability 6 構成の全 10 verification jobs success。tag `v0.6.2` の workflow_dispatch
  `50710488374`（`publish=true` / `latest=true`）は verify 全 job と `publish / publish` が success。
- 公開: GitHub Release `v0.6.2`（10 assets、draft=false、prerelease=false、latest）。公開 asset を
  `gh release download` し、`SHA256SUMS` 9 entries 全件 OK、`PROVENANCE.txt` の source/verification SHA
  一致、公開 binary `--version` が `seshpeek 0.6.2`、source archive に `tests/test_cli.cpp` /
  `tests/test_tui.cpp` / `tests/harness.hpp` / `src/tui_render.c` と `release.json` 0.6.2 を確認。
  `install.sh --artifact-dir` で `/tmp/opencode/release062-install` へ install し、
  `seshpeek` / `bsess` / `seshui` の `--version` が `seshpeek 0.6.2` を返すことを確認。
- 未検証範囲は 0.6.1 と同じ: macOS native build / 実 macOS Chrome v10 / Keychain、
  実 KWallet5/6 daemon 経路、Windows/DPAPI、実資格情報による認証成立。macOS の CI は
  synthetic offline tests のみで、実 Chrome / Keychain の native 検証ではない。

## Runtime tests の C++17 移行（2026-12-20）

- main 作業ツリー: `tests/*.py`（17 files）を C++17 に移植し、`tests/harness.hpp` を追加。
  `fixtures.py` / `source_context.py` / runtime Python suite を削除。product は C17 のまま。
- CMake: `BUILD_TESTING=ON` のときだけ `enable_language(CXX)`、`CMAKE_CXX_STANDARD=17`。
  runtime tests は `tests/register_tests.cmake` で `test-*` executable + `add_test` として登録。
  Python は検証 checkout の release / installer / smoke / tool tests のみ。
- ローカル実測（Linux/NixOS x86_64、verification checkout dirty `a900d8f` + C++ tests 対応）:
  - Release CTest 33/33 PASS（`--parallel 4` で 84.23秒 / 85.54秒）。
  - ASan/UBSan 選択 20/20 PASS（`-LE host-tool`、15.65秒）。
  - 内訳: session-json 8、branding 6、platform-runtime 9、integration 18、ux 31、completion 18、
    offline-extra 22、live-protocol 34、chrome-offline 34、chrome-profiles 24、
    extended-features 10、sessionstore-cookies 9、tui 28、Darwin offline 8 / Darwin chrome profiles 4
    （Darwin 分は source 移植のみで Linux では未実行）。
- verification checkout 変更: `test_release.py` / `materials_context.py` の application material を
  `tests/test_cli.cpp` に変更、`verify_relink.sh` と `smoke_install.py` は `test_cli.cpp` を
  その場で C++17 compile して実行、workflow の portable check も同じ compile に変更。
  `cmake/register_tests.cmake` の旧 source 判定を `test_cli.cpp` に変更。

## Release 0.6.1 prep（2026-12-20）

- prep 時点の pair: main `082b86bbb2698229ec060fbfe7add9a6b5c9d617`（cleanup / release prep commit pending）、
  verification `b07ea14b1c0aa9523b971893e119073f22e7f41a`（cleanup commit pending）。
  `release.json` の version は `0.6.1`。公開 tag / assets は未作成・未公開で、以下の記録は 0.6.1 公開時点のものではない。
- 0.6.0（main `10048b3` / verification `1d9c2c3`）以降の変更:
  - PR #5（mydd7）: Firefox offline の sessionstore 保存 Cookie 補完。`originAttributes` の scope 正規化、
    重複判定、DB/snapshot 同一 scope の統合を修正し、`tests/test_sessionstore_cookies.py` を追加。
  - 選択 docs（README.ja / VALIDATION.ja / INSTALL.ja / DARWIN_EXPERIMENTAL.ja / CHROME_OFFLINE.ja）を tracked 化。
  - 通常の functional / runtime tests を application repo の `tests/` へ移行。
  - テスト環境の軽量化と CI 整理（installer shard、ASan/portability の選択、workflow pin 検査など）。
  - `src/offline.c` の sessionstore 部分を `src/offline_sessionstore.c` / `src/offline_internal.h` に分割
    （`eb3045e`）。分割後に Release 31/31、ASan/UBSan 20/20 を再実行して pass。
- 0.6.1 固定 pair: main `b768315664f8bfe03da9a97ebe981497ac3abefb`、verification
  `e66d9f72911105d740f9682b271738495f598276`。CI `50526793390` は全 10 verification jobs success
  （native 3m0s、portable 4m36s、Darwin 42s / 1m6s、portability 52s〜1m50s）。
  local static portable build → export-portable（materials 4307 files、SHA256SUMS 4305 entries）→
  provenance / pristine+modified relink PASS → build-release で 10 assets を作成。
  annotated tag `v0.6.1` を作成して GitHub Release を公開、latest / draft=false / prerelease=false を確認。
  公開 asset 10件の `SHA256SUMS` 9 entries を全件検証し、`PROVENANCE.txt` の source/verification SHA 一致、
  公開 binary `--version` 0.6.1、local installer `--artifact-dir` install で seshpeek / bsess / seshui の
  `--version` 0.6.1 を確認。native installer smoke（test-only 0.6.0 upgrade / rollback / uninstall / reinstall）
  も PASS。

## PR #5 / 通常テストの main 移行・docs 公開（2026-12-20）

- main: `f2a292baec32f404c6b5182d792935b437500781`、verification: `b07ea14b1c0aa9523b971893e119073f22e7f41a`。
- `mydd7/seshpeek` の `fix/firefox-sessionstore-cookies`（PR #5）を取り込み、Firefox offline の
  sessionstore 保存 Cookie 補完に回帰テスト `tests/test_sessionstore_cookies.py` を追加。
  `originAttributes` の正規化（Firefox 形式の compact suffix、`.` 等の unreserved 扱い、既定属性省略）と
  重複判定の未知分離属性保持、DB/snapshot 同一 scope の session bundle 統合を修正。
- 通常の functional / runtime tests（C harness 9 + runtime Python 14 + sessionstore-cookies）を
  application repo の `tests/` へ移し、`tests/register_tests.cmake` から登録。
  verification 側 `cmake/register_tests.cmake` は helper 定義後に application 側を include。
  `test_release.py` / `materials_context.py` / `verify_relink.sh` / smoke_install / workflow の
  参照を更新し、application tests の欠落・改変を provenance で拒否。
- 選択 docs（README.ja / VALIDATION.ja / INSTALL.ja / DARWIN_EXPERIMENTAL.ja / CHROME_OFFLINE.ja）を
  tracked 化し、README / BUILDING のリンクを整理。`docs/VALIDATION.ja.md` の履歴 IP は
  `100.x.x.x` にマスク。
- ローカル実測（main `53221c9` 相当 + verification `b07ea14`）:
  Release CTest 31/31 PASS（`--parallel 4` で 77.91秒）、ASan/UBSan 20/20 PASS（12.39秒）、
  `test_verify_source.py` 15/15、`test_audit.py` 11/11、`test_release.py` 40/40、`test_develop.py` 13/13。
  `verify-source.py --mode check` は exact pair `f2a292b` / `b07ea14` で PASS。
  CI `50519265297`（main `e4e1b27` / verification `b07ea14`）は全 10 verification jobs success（native 3m13s、portable 6m36s）。

## テスト環境の軽量化・CI 整理（2026-12-20）

- main: `45a0a204c69bd15696d02b81fd2110c39d15a9ca`、verification: `b5d9267df9b65d1280af37eae2df8671fef22a4a`
  （`ca5bef1` テスト削減、`b5d9267` CI/検証ツール整理、main は verification pin 更新）。
- ローカル実測（Linux/NixOS x86_64）:
  - Release 全 CTest: 30/30 PASS、`--parallel 4` で **85.77秒**（変更前 27/27・直列 360.65秒）。
    `installer` を 4 shard に分割（最大 shard 78.35秒、全 shard 合計 211秒）。
  - 単体 `test_installer.py`: 357.27秒 → 241.95秒（invocation 521 → 334）。
  - `test_completion.py`: 15.03秒 → 1.84秒、`test_release.py`: 9.97秒 → 3.62秒、
    `test_live_protocol.py`: 11.9秒 → 1.3秒、`test_ux.py`: 2.8秒 → 2.06秒。
  - ASan/UBSan の CTest 選択（`host-tool` ラベル除外、19 tests）: **15.09秒**（変更前 10 tests 42.01秒）。
  - `smoke_passwords.py`（実 gnome-keyring + 実 NSS）PASS、`test_verify_source.py` 15/15 PASS、
    `test_audit.py` 11/11 PASS（pin 一致検査を含む）。
- CI 変更: native ASan を full 27 から host-tool 除外 19 tests + parallel に削減、CTest を全 runner で並列化、
  portability 6 構成は host-tool 除外 + 5 個の installer smoke に集約、Darwin の重複 installed test を削除、
  portable の非 release run では nixpkgs source tar と不要な dist 組立を省略、workflow concurrency 追加、
  `verification.json` の厳密 schema 検査と main workflow pin 一致テスト追加、
  flake から未使用 `clang-tools` を削除し `gnome-keyring` を `#browsers` のみへ移動。
- 新 CI `50511010724`（main `45a0a20` / verification `b5d9267`）は全 10 verification jobs success。
  native 3m59s、darwin 34s / 59s、portability 6 構成 56s〜1m51s、portable 5m51s（変更前 native 18m48s、workflow 19m02s）。

## 実 browser / keyring / NSS 追加検証（2026-12-19）

- main: `3bcc847d20d888ba38a1203dd0af5e3dfc3add09`（`c99d426` passwords / `27d639e` chrome relaunch /
  `909df19` README / `2402049` verification pin / `c38189f` verification 0.6 series pin /
  `b28124d` Darwin Chrome offline TUI selection / `3bcc847` verification 0.6 demo & portability pin）。
  verification: `65dcc85da1f9b470a8a332d40cec7412996f883d`（`2ff5a2e` Firefox modern fields test、
  `0106a36` isolated real keyring / NSS / Chrome relaunch smoke、`flake.nix` に `nss` / `nss.tools` / `libsecret`、
  `77382f3` で `source_series` を 0.6 に対応、`65dcc85` で 0.6 UX 向け demo/fixture 修正）。
- CI 修正: 初回 `50496694423` は native が verification の series 検査（0.6.0 source を拒否）で失敗し、
  macOS は既存 TUI test が失敗した。`77382f3` で series を 0.6 に更新後の `50497035184` では
  native の Release/ASan CTest と portable は pass したが、`demo.py` が 0.6 の ANSI 色付き output と
  27 行スクロール・短縮 duration に未追従、portability の `extended-features` が liblz4 を Nix store
  固定で探して Ubuntu/Fedora/Alpine で失敗、macOS は `src/tui.c` の古い Darwin Chrome 禁止 guard で
  TUI test が失敗した。`65dcc85` と `b28124d` で修正して `3bcc847` に再 pin し、CI `50500021661` を実行した。
  `50500021661` は identity / native / portable / darwin arm64・x86_64 / portability 6 構成の
  全 10 verification jobs が success（publish skipped）。
  ローカルでは修正後に `tui` Release/ASan、`extended-features`、実 PTY/GIF `test_demo.py` 11 tests を pass。
- 変更:
  - `src/passwords.c`: Firefox modern `encryptedUsername` / `encryptedPassword`（legacy `encrypted` fallback 維持）、
    NSS stack `SECItem` を `SECITEM_FreeItem(..., 0)` で解放、空 plaintext password が NSS status を隠さない、
    decrypted JSON / 生バイト両対応、平文 buffer cleanse。
  - `src/live.c`: Chrome `--relaunch` profile copy で深い cache / extension storage dir を skip し
    depth limit 超過を解消、終了時 `copy_root` path を `free`（ASan leak 修正）。
- 検証環境: Linux/NixOS x86_64、`nix develop path:/tmp/opencode/darwin-chrome-verification#browsers --no-write-lock-file`。
  Firefox 161.0 + geckodriver 0.37.1、Google Chrome 158.0.8127.88、gnome-keyring 50.0、NSS 3.125.1。
- 結果（最終 commit の clean な working tree から build。browser smoke は隔離 HOME/XDG/D-Bus、合成 fixture のみ）:
  - Release CTest 27/27 PASS（360.65秒）。ASan/UBSan selected 10/10 PASS（42.01秒）。
  - 新規 `tests/smoke_passwords.py` Release / ASan PASS（隔離 D-Bus 上で実 gnome-keyring + `secret-tool` により
    Chrome `Login Data` v11 を実鍵で復号、Secret Service 経路の `authorization_verified=true`。実 `certutil` /
    `sdrtest` で作った合成 NSS DB の Firefox `encryptedUsername` / `encryptedPassword` を実 libnss3 SDR で復号）。
  - 実 Firefox profile の読み取り専用コピーに対する実 `key4.db` + 実 libnss3 SDR 復号 PASS
    （`nss_status=empty-master-password`、`decryption=nss-sdr-decrypted`、`key_verified=true`、
    `validation=decrypted-candidate`。元 profile は不変、一時コピーは削除済み）。
  - `smoke_live.py`: Firefox / Chrome 共 PASS（managed launch/stop、live tab、Cookie、redaction 等）。
  - `smoke_chrome_offline.py` Release / ASan PASS（Chrome 158 schema 24 / v11 / secret-service / session restore / cleanup）。
  - 新規 `tests/smoke_chrome_relaunch.py` Release / ASan PASS（`cookies --relaunch` で永続 Cookie 復元、
    元 profile の stat/SHA-256 不変、workspace/process 残留なし、`copied_bytes` 約2.3MB）。
  - Firefox live storage / offline storage、Chrome live/offline storage は既報の隔離実測 PASS
    （今回の差分は passwords.c と live.c relaunch のみ）。
  - `--verify` 実 HTTPS endpoint（`https://httpbin.org/cookies`）に合成 Cookie を保存した隔離 profile から
    差分 GET を実行し、`candidates=2, validated=2, method=differential-response`、
    `validation=candidate-vs-verified differential response; server acceptance and session lifetime are not proven` を確認。
    実 credential や既存 profile は使用していない。
- 未検証: macOS native build / 実 macOS Chrome v10 / Keychain、Linux 実 KWallet5/6 daemon 認可 UI 経路、
  Windows/DPAPI、実資格情報による認証成立・session 有効期間。
  README.md / README.en.md を絵文字付きで更新し、実測済み範囲と未検証範囲を分離して記載した。
  verification pin 更新により CI は新 verification commit を参照する。

## Release 0.6.0（2026-12-18）

- App main `10048b3ee955c5b99a81ad18b0d57151a77edbd4`（feat `6231830` / docs `fab6843` /
  verification pin `7b627cc` / release prep `10048b3 [skip ci]`）、verification
  `1d9c2c3b0c0693356210c0f0368940435b1d1f4a`。`main` と annotated tag `v0.6.0` を push。
- 検証: Release 全 CTest 27/27 pass（350.06秒）、ASan/UBSan selected 10/10 pass（41.23秒）。
  clean な exact HEAD pair から local で static portable build → export-portable → provenance /
  pristine+modified relink PASS → build-release を実行。10 assets を GitHub Release v0.6.0 として公開、
  latest / draft=false / prerelease=false を確認。公開 `SHA256SUMS` 一致、`PROVENANCE.txt` の
  source/verification SHA 一致、local installer dry-run + install + seshpeek/bsess/seshui
  `--version` 0.6.0、`--details` / 複数 command help を確認。
- 未検証範囲は 0.5.7 と同じ（macOS native / 実 Chrome / Keychain / OS keyring / NSS 実鍵 / 実サイト）。

## Cybersecurity UX 改修（複数コマンド・詳細表示・配色・redaction・help）（2026-12-18）

main 作業ツリーの UX 改修を external verification checkout の更新 tests で検証した（Linux/NixOS x86_64）。

- 変更: `seshpeek tabs urls` / `tabs -- urls` の複数コマンド、global/local option 分離、
  `help CMD...`、`--details` / `-d` と専用 human renderer（tabs / profiles / cookies / session /
  storage / sessions / passwords / artifacts / doctor）、情報種別ごとの semantic color palette、
  `--redact` の拡張（username / realm / `_encrypted_hex` / token / authorization / encrypted_value /
  password_value）、doctor の強制 redaction 廃止、root/command help 更新、completion の複数コマンド対応。
- Build: Release 成功、warning なし。ASan/UBSan build 成功。
- Release 全 CTest: 27/27 pass（349.87秒）。追加・更新した `ux`（複数コマンド / `--` / details /
  palette / redaction / doctor）、`completion`（details / 複数コマンド補完）、`extended-features`
  （human renderer / details / redaction）を含む。
- ASan/UBSan 選択 10 suite（session-model, cookie-model, tui, integration, ux, offline-extra,
  chrome-offline, chrome-profiles, live-protocol, extended-features）: 10/10 pass（42.27秒）。
  途中 parse 失敗時の positional array leak を LeakSanitizer が検出したため解放を追加して再実行。
- 未検証: macOS native build、実 Chrome / Keychain / OS keyring / NSS 実鍵、実サイト検証は従来どおり未実施。

## P1〜P3 / 1.0 実装・合成・実ブラウザ smoke 検証（2026-12-18）

main 作業ツリー（未 commit）の P1〜P3 / 1.0 実装を、external verification checkout
`/tmp/opencode/darwin-chrome-verification` の更新 tests（branch `port/darwin-chrome-verification`、
変更未 commit、`verification.json` pin は未更新）で検証した。Linux/NixOS x86_64 のみの実測であり、
macOS native build / 実 Chrome / Keychain / 実サービス検証とは区別する。

- Build: Release 成功。ASan/UBSan build（`-DBSESS_SANITIZE=ON`）成功。
- Release 全 CTest: 27/27 pass。追加 suite は `extended-features`（storage / sessions / passwords /
  artifacts / verify / diff）、`live-protocol` の live storage 追加、`completion` の新 command/option 期待値更新。
  `installer` 回帰も pass。最終 source での全 CTest は 27/27 pass、349.90秒。
- ASan/UBSan 選択 10 suite（session-model, cookie-model, tui, integration, ux, offline-extra,
  chrome-offline, chrome-profiles, live-protocol, extended-features）: 10/10 pass、40.89秒。
  LeakSanitizer で検出した新規コードの参照 counting / pack 漏れを修正後に再実行。
- Fuzz: Clang 21.1.8 で `cmake -DBSESS_FUZZING=ON` build 成功（`ws-fuzz`, `leveldb-fuzz`）。
  `ws-fuzz` 100,000 runs / `leveldb-fuzz` 100,000 runs 共 exit 0、crash なし。
  最終 source の hardening 後にも各 10,000 runs を再実行し exit 0。
  途中 `leveldb-fuzz` が 1 byte 入力で truncated log record header の OOB read を検出したため、
  header 長検査を修正し regression test を `extended-features` に追加して再実行した。
- Synthetic coverage:
  - Chrome LevelDB log / SSTable (CRC32C、Snappy literal block、UTF-16LE/Latin1 StorageFormat key/value、
    Local Storage / extension storage / IndexedDB) と破損 CRC / truncated header の fail-closed。
  - Firefox `storage/default/<origin>/{ls,idb}` SQLite（UTF-16LE、IndexedDB `object_data`）、
    legacy indexedDB、origin の明示 port 一致。
  - Chrome SNSS v3 session restore、encrypted v5 の未復号明示。
  - Firefox `recovery.jsonlz4` に raw DEL (0x7f) と `\u0000` escape が含まれても最新 snapshot を採用し、
    古い `previous.jsonlz4` へ fallback しない回帰。
  - Chrome saved password plaintext / Linux `peanuts` v10 fallback candidate（`key_verified=false`）、
    Firefox plaintext-field candidate / `key4.db` 不在時の `key4-missing` 候補維持。
  - Artifacts: AWS / GitHub token / `.env` / `.netrc` の pattern・名前辞書・score、JWT の
    `exp/sub/scope` decode と `signature_verified=false`、`--min-score`、`--redact`、symlink 非追跡、
    `--diff` rotation。
  - `--verify` の loopback 差分 GET（Cookie 有無で status/body が変わる場合だけ
    `cookie-validated-differential`、同一なら `cookie-candidate`）、`--diff` の Cookie rotation。
  - Live storage の CDP / BiDi synthetic protocol fixture、tab scope 再検証、redaction。
- 実ブラウザ smoke（各専用 temp HOME/runtime、合成 loopback fixture、実プロフィール不使用）:
  - Firefox 162.0 + geckodriver 0.37.1（bounded `nix shell`）: `smoke_live.py --browser firefox` PASS
    （managed launch/stop、live tab / session-only / HttpOnly / persistent Cookie、redaction、doctor、
    P1/legacy parity、offline persistent Cookie 突合）。
  - Firefox live `storage` PASS（localStorage + IndexedDB、origin に明示 port を含む）。
  - Firefox `cookies --relaunch` PASS（WAL の永続 Cookie を取得、元 temp profile 167 files の
    path/size/mode/inode/mtime/ctime/SHA-256 不変、workspace/process 残留なし）。
  - Google Chrome 159.0.8154.58（NIXPKGS_ALLOW_UNFREE + `nix shell`）: `smoke_live.py --browser chrome` PASS。
  - Chrome live `storage` PASS（localStorage + IndexedDB structured value、redaction、port 付き origin）。
  - Chrome offline `storage` PASS（実 Chrome 159 の `Local Storage/leveldb` から key/value 完全一致、
    IndexedDB raw record、暗黙 port なし URL では 0 件）。
  - Chrome `cookies --relaunch` PASS（一時 profile copy の永続 Cookie 取得、元 temp profile 156 files /
    77 dirs の stat/SHA-256 不変、stale `DevToolsActivePort` を無視、workspace/process 残留なし）。
- Remote stale-tab 症状の原因確認（read-only）: `razero@100.x.x.x` で既存 `seshpeek 0.5.5` の
  `tabs` が生成 ID から古い `sessionstore-backups/previous.jsonlz4`（10 tabs）を入力にしていたことを確認。
  新しい `recovery.jsonlz4` は Jansson が拒否する `\u0000` escape（および raw control byte）を含み、
  `load_session` が parse に失敗して古い fallback を返していた。`src/offline.c` で JSON 文字列内の
  raw control / `\u0000` / 孤立 surrogate を正規化するよう修正し、remote の実データを Jansson に
  通す read-only 検証でも windows parse 成功を確認した。remote の profile / repo / system 設定は変更していない。
- Release 0.5.7: app main `5837cdc76482743a0d03d8181e7d140f7b78b22d`（fix `fbeac30` / feat `18ad5c6` / release prep `5837cdc [skip ci]`）、
  verification `cd1ad268fd69a68d7fc993b4d57c7a401d9260e5`。`main` と annotated tag `v0.5.7` を push し、
  GitHub Actions の push CI は `[skip ci]` で skip。clean な exact HEAD pair から local で static portable build →
  export-portable → provenance / pristine+modified relink 検証 → build-release を実行し、
  10 assets（binary / LICENSE / notices / materials / source archive / PROVENANCE.txt / SHA256SUMS / installer /
  release.json / README.txt）を GitHub Release v0.5.7 として公開、latest 確認。
  公開 `SHA256SUMS` 一致、`PROVENANCE.txt` の source/verification SHA 一致、local installer dry-run + install +
  seshpeek/bsess/seshui `--version` 0.5.7 を確認。
- 未検証として残るもの: macOS native build / 実 Google Chrome v10 Cookie 復号 / 実 Keychain、
  Linux/macOS の実 OS keyring 鍵による Chrome 保存パスワード復号、実 Firefox `key4.db` + libnss3 SDR 復号、
  Windows/DPAPI、実サイトに対する credential/`--verify` 検証、長時間 fuzz、verification checkout の
  commit / `verification.json` pin 更新、新機能に対する配布物の外部 network 検証。
  ドキュメントは README / CLI / CAPABILITIES / DESIGN / GOAL / ROADMAP / INSTALL / BUILDING / PORTABILITY /
  DISTRIBUTION / THIRD_PARTY / MIGRATION / CHROME_OFFLINE / BENCHMARK / DARWIN_EXPERIMENTAL を更新し、
  未検証範囲を実測と分離して記載した。

## P0 / milestone 0.6 synthetic 検証（2026-12-16）

main 作業ツリー（未 commit）の P0 実装を、external verification checkout
`/tmp/opencode/darwin-chrome-verification` の tests（branch `port/darwin-chrome-verification`、
変更未 commit）で検証した。`verification.json` の pin 更新は未実施。

- Build: `nix develop /tmp/opencode/darwin-chrome-verification -c cmake --build /tmp/opencode/bsess-p0-test`
  成功（Release、Linux/NixOS x86_64）。
- 全 CTest: 26/26 pass、348.23秒。P0 で追加・更新した `cookie-model`、`integration`、`ux`、
  `completion`、`offline-extra`、`chrome-offline`、`chrome-profiles`、`tui` を含む。
  `completion` は新 option / format / key-store 候補へ期待値を更新した。
- ASan/UBSan build: `-DBSESS_SANITIZE=ON` で build 成功。選択 suite（session-model、cookie-model、
  tui、integration、ux、offline-extra、chrome-offline、chrome-profiles）8/8 pass、27.02秒。
- Synthetic coverage: RFC 6265 §5.4 の host-only / domain suffix / IP exact / path prefix /
  default path / secure、期限切れの既定除外と `--include-expired`、session-only と永続期限の区別、
  同一 scope 重複の `creation_utc` → `last_accessed` 最新選択と stderr 警告（値は出力しない）、
  異なる scope / path の保持、同一 path 長の `creation_utc` 順と長い path 優先。
  `netscape`（`#HttpOnly_`、host-only / domain flag、session expiry 0）、`curl`、
  `har` 1.2（ISO 8601 expiry、session の expires 省略）、`burp-json`、`env`、`--redact`、
  export の不正入力拒否、元 DB / WAL / SHM / journal の inode / mtime / size / mode / SHA-256 不変。
- 上記は Linux synthetic fixture の実測。実 Google Chrome 専用 profile smoke、macOS native build、
  実 Google Chrome / 実 Keychain 復号、Darwin managed live、配布 / install / update / provenance の
  今回変更に対する再検証は未実施。macOS の Chrome offline は source 実装のみで未検証。

## macOS Chrome offline port candidate（2026-12-14）

ユーザーの明示追加依頼により開始。source `/tmp/opencode/darwin-chrome` commit `1a8c7bcc9acce256b1010945e0eb9c99afe039f5`、
tools `/tmp/opencode/darwin-chrome-verification`（native tests/実Chrome probe準備中）。
parentがdiscovery roots、Darwin CMake/Security.framework・CoreFoundation/Threads、CLI guard/option registry、
OS固有cipher定数とnative Keychain adapterを実装。Linux v11とDarwin v10を明示的に分離。
実upstream158 revisionのasync/browser/keychain_key_provider.mmとcommon/keychain_password_mac.mmをwebfetchで照合。
旧sync pathは削除済みで404、131の歴史的sourceを現在build根拠には用いない。
Keychainはread-only/noninteractive、doctor attributesのみ、callerはmonotonic deadline。
timeout後もOS queryはworkerに残り得るが、参照寿命を維持してlate secret resultを清掃する。OS内部copy消去は保証しない。
Linux既存source-audit/integration/ux/chrome-offline/chrome-profiles各5 suites、Release5.63秒/ASan12.81秒成功。
これはDarwin sourceのnative compile/API/実Chrome互換性の証明ではない。native gate・releaseは未完了。
managed liveはunavailableを維持。別のread-only調査では安定signal/controlとdetach子孫cleanupが別問題であり、
公開された通常SDKでLinux相当subreaper保証が未確立。kqueue監視+kill(pid)を安定handleの代用にしない。

## Firefox distinct-profile選択candidate（2026-12-12）

source `/tmp/opencode/firefox-profile-selection` commit `bea3ca548b27391c18ecea8328cff1e32dfdd365`。
公開0.5.5後の責務調査に基づき、offline.c内の一致候補distinct path scanだけを共通化。
filesystem/discovery/error文言/owned path/public API/再探索時機は変更せず、Chrome/managed/completionは対象外。
先行する非一致aliasと同じpathでも、一致aliasを抑制しない条件を維持。
既存tools e898977でplatform-runtime/integration/ux/offline-extraの4 suites成功、3.78秒。
親が公開0.5.5の二つの旧scanと新helperを実sourceから抽出し、実bs_strを使用したpure oracleで比較。
seed5506、50000 synthetic配列・7選択+default、400000件のcount/borrowed record identity一致。
通常C17/WerrorとASan/UBSan+leaksの双方で400000件成功、sanitizer診断なし。
再現入口 `/tmp/opencode/firefox-profile-review/generate_oracle.py`、inputs.json/oracle.c/oracle.logを保持。
常設alias/default/legacy差異testsは外部tools worktreeで実装中。全suite/CI/配布未完了、未公開。
常設tests追記: tools `a96240f39fe7550d28c753549b25e97a62fbdff6`、追加6 tests。
親がdiff・通常/ASanの完了log・LastTest件数を照合、各4 suites/74 methods成功。
内訳offline-extra22/ux28/platform-runtime9/integration15。alias順序・一致aliasだけのpath計数・defaultとlegacy差異・directory bypassを含む。
test側の初回期待値は既存regular-file status7へ訂正、製品側errorカテゴリを変更したものではない。
最終candidate `6f89005edabbeaf0d3a9e0687c7b703e8e8fe4e0`、version0.5.6、上記toolsをpin。
bea3ca5からのoffline.c byte不変を親がGit diffで照合。READMEは公開0.5.5とbyte一致。
固定pair全26suite Release/ASan、CI48853473811、配布/whole-output gateを開始。まだ成功・公開扱いにしない。
追記: 最終6f89005/a96240fのRelease全26/26成功、335.21秒。親が実log・両HEAD/cleanを照合。
log `/tmp/opencode/release056/full-release.log`。ASan・CI・配布gateは別途進行中。
続報: 同じ固定pairのASan/UBSan全26/26成功、355.25秒。親が実logと両HEAD/cleanを直接照合。
ローカル全suiteはRelease/ASan双方成功。CI・配布gateの完了とは区別する。
配布gate追記: `/tmp/opencode/release056/local-release/{REPORT.md,evidence.json}` 全成功。
親がstatic/rebuilt/installed各15/28、demo11、installer72の実log、local-dist7checksumと全30 commands exit0を照合。
Git-free whole-output checkはexit0、実23 C compile+1 link、derivation source/tools trees一致。
materials4262・両archive nested4262、app66/tools64全bytes、両relink各15/28、test-only057 upgrade/rollback等成功。
raw binary SHA256 `188c92d81763663ba0e476d20205adf0fd784b270d3af3d67a42ae601c0ce596`。
ローカル全gate完了。固定pair CI・資産照合は別途進行中、未公開。
CI failure追記: run48853473811 ARM Alpine job150224991482はinstaller CTest600.09秒timeout。
uploaded ctest.logを親が直接確認し、installerは進捗出力なし、他25/26成功。原因は未特定。
profile対象offline-extra22/ux28、capture-link4も成功したが、installer失敗を成功へ読み替えない。
再試行・timeout延長・公開はしない。元runの残りnative結果と証跡を別途保存中。
診断用tools b697ba7はtest名verbosity2/per-test60秒faulthandlerだけを追加し、製品・600秒制限は不変。
first lexical testのattribute-copy caseはlocal1.561秒成功、ARMの原因証明ではない。
diagnostic-only CI48856443867（workflowhead ff287e3、実application6f89005/tools b697ba7）でnative ARM Alpineを調査中。
この診断成功を元固定pairの公開gate成功に代用しない。公開main/latestは0.5.5のまま。
調査追記: 同系Alpine CTest4.1.3の対照実験で、flush済み改行なしdotはtimeout時にverbose/LastTestへ残らず、
改行付きdotは残ることを再現。親もcontrol-ctest.logを直接照合。無出力から最初のtest停止とは推定できない。
amd64 Alpineでfirst lexical attribute-copy testは4/4成功（container外側1.46–1.77秒）、cp wrapper再帰の証拠なし。
full suite限定観測は90秒で調査上限停止、41成功/42番目開始、processは進行しておりhang再現ではない。
ARM timeout原因は未確定。証跡 `/tmp/opencode/release056/installer-investigation/REPORT.md` と同directory各log。
元CI最終結果はfailure（10 verification jobs成功、ARM Alpineだけinstaller timeout）。
親が実API failure/完全SHAとforensic資産integrity.logを照合。outer9/inner4262/app66tools64/provenance/raw一致は
forensic完全性の証拠に限り、公開資産acceptanceではない。final-assets.pathは作成しない。
installer test/templateは公開0.5.5 tools e898977と今回A962でbyte不変を親がGit diff確認。
このsuiteはsynthetic scriptsを使い、失敗containerではSESHPEEK_INSTALLER指定もない。原因分類は依然未確定。
診断runner b697ba7のlocal72/72は271.592秒で成功、watchdog出力・diagnostic errorsなし。
parentが実log/cleanを照合。native ARMのtimeout原因や診断CI成功の代用ではない。
native ARM診断追記: run48856443867は26/26成功、installer72/72・354.074秒、600秒制限不変。
親も実artifact ctest.logのstackと最終成功を照合。60秒dumpは15通りfault-recoveryを行う
test_tui_alias_failures_term_and_kill_recover_two_to_three_transitionsのrun_install retry中で、その後成功。
これは60秒の診断閾値到達であり、hang/CTest failureではない。元600秒timeoutは未再現、原因未特定。
操作・fault contextと各run_install所要時間を追加したtools `c5ec0e10a9b6586e102b1ec78b36b7cbab88eebb` を作成。
parentが長いmatrix+first lexicalの2 tests/76操作begin/end一致を49.247秒で確認、assertions/600秒制限/製品変更なし。
新固定candidate source `6876864c995a450cebca1ead2221f93610e38a23` はCI pin2filesだけ変更し、
src/include/README/release/ARCH/CMakeは旧6fとbyte一致をGit diffで確認。
新pairの全26suite/CI48858298099/配布gateを `/tmp/opencode/release056-final/` で検証し直す。
元run failure・診断成功・新pair結果は区別して保存し、原因修正済みとは主張しない。main/latest055のまま。
新固定6876864/c5ec0e1のRelease全26/26成功、352.34秒。親が実log・両HEAD/cleanを直接照合。
log `/tmp/opencode/release056-final/full-release.log`。旧6f/A962の結果と混同せず、残るASan/CI/配布gateを別途確認する。
同じ新固定pairのASan/UBSanも全26/26成功、373.19秒。親が実log・両HEAD/cleanを直接照合。
新pairローカル全suiteは双方成功。CI・配布gateは別途進行中で、元timeout原因の確定を意味しない。
新pair配布gate追記: `/tmp/opencode/release056-final/local-release/{REPORT.md,evidence.json}` 全成功。
親がstatic/rebuilt/installed各15/28、demo11、installer72の実logと30 commands exit0、dist7checksumを照合。
診断installer72は280.550秒、563操作begin/end一致。Git-free whole-output exit0、実23 C compile+1 link。
materials4262/両archive nested4262/app66tools64全bytes、canonical record、derivation trees一致。
新pairで実測rawも188c92d8...c0ce596。旧pairの同値を前提にせず、新成果物を測定した結果。
残るのは新CI48858298099と専用資産照合。公開main/latestは0.5.5、元timeout原因UNKNOWNを保持。
新pair CI最終blocker: attempt1/2ともmacOS arm64 runner未取得でcancelled、stepsなし。
親が実APIのfailure/完全SHA・attempt2 job150252290635のcapacity annotationを照合。
他10 verification jobsは全成功（ARM Alpineも成功）。一度許可したcapacity retry後、追加自動retry/監視は停止。
未実行ARM gateを省略せず、候補6876864/c5ec0e1を固定して公開保留。main/latestは0.5.5を実API確認。
`/tmp/opencode/release056-final/BLOCKER.md` に固定pair・実測済みgate・外部依存・再開条件を記録。
残るCI/native/資産証跡はforensic-onlyとして保存し、全CI成功・release acceptanceとは扱わない。
証跡保存完了: 親がci-evidence-summary.json/ci-summary.md/ci-assets-forensic/integrity.logを直接照合。
native Release/ASan各26・clean-before/after、Linux6各26、Intel Mac13成功。
ARM Alpine installer72は367.603秒成功、563操作begin/end一致・未完了0、最長個別操作3.397秒。
一度の60秒dumpはtest method開始からの閾値であり、その時点の個別操作が60秒待った証拠ではない。
forensic資産9+4262checksum/app66tools64/provenance/static ELF/new local binary一致も保存済み。
親が候補source6876864/tools c5ec0e1の完全HEAD/cleanとfinal-assets.path不在を確認。
外部macOS arm64 runner容量不足だけが新pair公開gateを阻害。自動retry・監視停止、未公開を維持。
2026-12-14追記: ユーザー明示依頼で再試行。attempt3でarm64も成功、固定pair全11 verification jobs成功。
親が実API・完全SHA・acceptance.json・9checksum/PROVENANCEを照合。元CI ZIP/API digestを保持し、
一時的に取得API404となったCI資産も固定Git bytes/raw一致で再検証。新pair gateをaccept。
main6876864へfast-forward、immutable v0.5.6 tag作成、専用CI資産10件公開・latest056実API確認。
公開後全gate PASS `/tmp/opencode/release056-public.fk7X/{SUMMARY.md,evidence.json}`。
親が公開9checksumと全70 commands exit0/pending空を照合。HTTPS10資産=accepted CI、内4262/app66tools64、
runtime15/28/24/9、実fresh056/055→056更新、両relink各15/28、公開Git-free whole-output実23C+1link exit0成功。
旧9release/tag不変、旧installer timeout原因UNKNOWNの履歴は保持。0.5.6完了と新Mac portを混同しない。
新CI attempt1はmacOS arm64のrunner容量不足cancelledだけで終了、他10jobは全成功（ARM Alpineも成功）。
親が実API終端/完全SHAと実annotationを照合し、失敗jobだけ一度 `gh run rerun --failed` を実行。
これは容量未取得への一回限定の再試行で、元installer timeoutの原因修正・旧pair成功とは扱わない。
fresh remote candidate cloneからtools c5ec0e1自動取得、対象4 suites成功・source clean、4.38秒。
証跡 `/tmp/opencode/release056-final-clone.ufVP/`。手動第2checkout/SHA指定不要。
README本文・既存公開tag/assetsは変更しない。

## 0.5.5 dependency capture再現性修正candidate（2026-12-12）

source `cc44badaa517653281c0d5c603d8051d328ec0d2` `/tmp/opencode/release055-repro`、
tools `e8989772fbd532ade2c4dadf4cd7660b2d93d841` `/tmp/opencode/deterministic-capture`。
公開0.5.4のwhole-output不一致を修正する保守candidate。新機能phaseではない。
toolsのcapture_link.pyでNinja object recordを名前順にしmtimeを除去。各objectの依存先・順序・重複・件数を保持。
stale/不正record/件数不一致/重複objectは失敗。synthetic4 testsと実測不一致captureの正規化一致成功。
sourceはversion/pin/ARCHITECTUREのみ変更。runtime C処理・READMEは0.5.4から変更しない。
親がstatic実build後、同derivationの `--rebuild --keep-failed` を実行しwhole-output比較exit0。
さらに `--cores 1` でserial再コンパイルしてexit0、前者build flags -j10/後者-j1をlogで照合。
package `/nix/store/hzd9s3a04ia82rj4fd9k98gy7k6qj1vi-seshpeek-portable-static-x86_64-unknown-linux-musl-0.5.5`。
証跡 `/tmp/opencode/release055/{portable-published-pin,rebuild-check,rebuild-serial}.{stdout,stderr}`。
最初のbuild評価は未push tools SHAのGitHub archive404で停止。指定branch push後に解消、失敗logも保持。
全26suite Release/ASan、CI48844902362、配布/relink/Git-free whole-output比較は別途進行中。
追記: 固定cc44bad/e898977のRelease全26/26成功、330.26秒。親が完了logと両HEAD/cleanを照合。
log `/tmp/opencode/release055/full-release.log`。ASan全suite・CI・配布gateの完了とは区別する。
続報: 同じ固定pairのASan/UBSanも全26/26成功、350.91秒。親が完了log・両HEAD/cleanを直接照合。
ローカル全suiteはRelease/ASan双方成功。CI・配布gateの最終結果は別途確認中。
配布gate追記: `/tmp/opencode/release055/local-release/REPORT.md` 全成功。
親がstatic/rebuilt/installed各CLI15/PTY28、demo11、installer72の実log、local-dist7checksum/rawhash、
Git-free whole-output checkのexit0/実23 C compile+1 link/derivation trees一致を直接照合。
両GLib relink各15/28、materials4262・両archive nested4262、test-only056 upgrade/rollback等も成功。
raw binary SHA256 `45cbd2da7b0a6e13b2dd8e93c4b66748dbc7bff98ddaa0bef891a1bd95659182`。
ローカル全gate完了。CI・その資産照合は別途進行中で、まだ公開しない。
追加pure oracle: seed5501の合成依存集合5000件で、別mtime/完了順の2入力が期待canonical出力に一致。
件数不正の5000変種もfail closed。path順序・空白・重複保持を照合。log `/tmp/opencode/release055/capture-oracle.log`。
CI状況: 初回arm64 job150194595368はrunner容量不足でcancelled、stepsなし。
親が実APIで他job成功/native ASan進行中を確認。全体終了後、他jobが全成功かつこの容量不足だけなら
当該失敗jobを一度だけ再試行する判断。未実行・未取得をテスト成功へ読み替えず、公開保留。
続報: nativeも成功し、全体終了・他10job成功・失敗はarm64容量不足のみを確認後、一度だけ再試行。
attempt2 job150209005874も195秒時点でrunner未割当。親が実APIを照合し、追加retryせず既存jobのみ有限監視。
並行して親が成功済みportable CI資産を取得・照合。最初のgh run downloadは120秒timeoutで展開物なし、
artifact APIのzip取得へ切り替え398851818bytes取得成功（個別600秒budget）。
`/tmp/opencode/release055/verify-assets.py` 実行成功、outer9/inner4262、全regular file coverage、
source archive66/app66/tools64全Git bytes、README0.5.4 byte一致、derivation/capture/lock/recipe検証成功。
CI raw binaryはlocalで検証した45cbd2da...とbyte一致、INTERP/NEEDEDなし。
証跡 `ci-integrity.log`、専用資産path `final-assets.path`。資産照合成功はarm64成功の代用ではない。
最終CI追記: attempt2のarm64も成功しrun48844902362は全11検証job成功。容量不足job一度だけの再試行。
親が実API/完全SHAとnative clean-before/after証跡・各26suite、Mac両CPU各13suiteを照合。
Mac installed PTYは28件中27実行成功/1skip、Linuxの全28実行とは区別する。
公開追記: 固定cc44badへmain fast-forward、immutable v0.5.5 tag、専用CI資産10件を公開。
実API latest0.5.5確認、verification branchもe898977へfast-forward。旧tag/assetsは変更しない。
公開後は匿名取得・実network054→055更新・公開materialsのwhole-output再buildを別途進行中。
fresh remote main cloneでtools e898977自動取得、capture-link/tui-job/integration3 suites成功、source clean。
証跡 `/tmp/opencode/release055-clone.kv3X/`。公開物の再現性gate完了とは読み替えない。
公開後最終追記: `/tmp/opencode/release055-public.1G7I/{SUMMARY.md,evidence.json}` **全gate PASS**。
親も公開9checksum、runtime/rebuilt/update後CLI15/PTY28 log、全69 commands exit0/pending空を照合。
匿名10資産=CI、内側4262、source66/tools64全bytes、実network fresh055/054→055、両relink各15/28成功。
公開Git-free通常realization後、必須--rebuildで実23 C compile+1 link、whole-output比較exit0。
derivation trees/header capture/raw一致、再構築15/28成功。旧8release/tag不変/latest055確認。
0.5.4再現性failureは履歴として保持し、0.5.5の成功へ書き換えない。任意環境の再現性保証ではない。
main/tag/latestは公開0.5.4のまま。0.5.5は未公開。
ローカル配布driverがbuild生成default_patterns.hをGit source snapshotに要求して停止。
親が生成headerをexport済みtemplate/入力JSONと実CMake生成物の完全一致で検証する形へ修正。
source/store依存と生成物を区別し、未知のbuild生成pathは引き続き拒否。
修正後にcanonical23 objects/1288 dependency entries検証成功、配布gate残りを続行中。
CIは両Macのrunner未割当を183秒で検出。親が実APIでqueued/no steps/no failuresを照合し、
既存jobsのまま容量警告のみacknowledgeして継続。cancel/失敗/step停滞の検知は維持、再試行なし。

## TUI backend job lifecycle candidate（2026-12-12）

修正後candidate source `ec184a98e8840fa45949f4196aaa7d1f71ddfd61`、
tools `bf75b3bcf066ecea05ad95b4d321a886121fbccb`、version0.5.4（未公開）。
独立常設tests69f7c5cは旧8376108でcancel時の外部reap済みPIDへのkillを再現（case35、通常/ASan両方）。
親がTERM前/KILL直前のwaitpid(WNOHANG)確認を実装。回収済み/ECHILD/確認不能ではsignalせず、
他thread/handlerの同時reapは非対応（jobの単独所有が前提）。確認失敗時の追加2casesも親が追加。
常設lifecycle/fault testsは通常37/37、ASan/UBSan37/37成功（2.75秒/4.46秒）。
partial-start pipe/fcntl/fork、allocation/read/reap failure、EINTR、byte長cleanse、
4MiB境界/overflow、stderr drain、EOF/reap順序、timeout、TERM無視、direct-child-onlyを含む。
log `/tmp/opencode/tui-job-fixed-extra.log` と各harness `Testing/Temporary/LastTest.log`。
固定pair全25suite Release/ASanとCI48839828918は開始済み、まだ完了扱いにしない。
追記: 最終ec184a9/bf75b3bの通常Releaseは25/25成功、330.50秒。
親がsource/tools両SHA・clean状態と完了logを直接確認。常設tui-job37 casesもこの全suiteで成功。
この追記時点でASan全suite・CI・配布gateの完了はまだ確認していない。
続報: 同じ最終pairのASan/UBSanも25/25成功、350.03秒。親が完了log・常設37 cases・両SHA/cleanを照合。
これでローカル全suiteはRelease/ASan双方成功。CI・配布gateは別途確認中。
配布gate追記: `/tmp/opencode/release054/local-release/REPORT.md` 全成功。
親もoriginal/rebuilt/installed各CLI15/PTY28、demo11、installer72の実log、
portable/Git-free両方のC compile/link log、local-dist7件checksumとraw binary hashを直接照合。
pristine/modified GLib relink各CLI15/PTY28、materials4261checksum・exact Git bytes/provenance成功。
test-only0.5.5 upgrade/rollback/uninstall/PATH/foreign files/lock保持成功。
raw candidate SHA256 `495532c615daad70aaf5d0704edc2055fa0f455ae6ac15bb7f9e480fbe34c1be`。
残る公開前gateは固定pairのCI完了・CI資産照合。ローカル資産の成功をCI成功へ読み替えない。
最終CI追記: run48839828918は全11検証jobs成功、publish skipped。
native Release25/ASan25、Linux6各25・lifecycle各37、Mac両CPU各12・portable lifecycle各14成功。
Mac PTYは28件中27実行成功/1skip。native実描画demo11成功、CTest内demoの3描画skipとは区別。
Mac arm64容量待ちは同じattempt1/jobで回復し、再試行なし。
親が実APIのsuccess/完全SHA、資産9checksum/PROVENANCE、rawhashのlocal配布物との一致を直接確認。
CI資産は内側4261checksum、source66/tools63全tracked bytes、README0.5.3 byte一致。
証跡 `/tmp/opencode/release054/ci-summary.md` と同directoryのci-job-logs/。
公開追記: mainをec184a9へfast-forward、immutable v0.5.4 tag作成、専用CI資産10件を公開。
latest0.5.4・remote main/tag/verificationの完全SHAを実API/Gitで確認。公開後gateは別途進行中。
fresh remote main cloneからtools bf75b3bを自動取得、tui-job/tui/integration3 suites成功、clean。
証跡 `/tmp/opencode/release054-clone.Am7k/`。通常contributorに手動第2checkout/SHA選択を要求しない。
公開後追記: `/tmp/opencode/release054-public.YgG1/` は **functional_passed_reproducibility_failed**。
公開10資産/9+4261checksum/source66tools63一致、runtime15/28/24/9、実network fresh054/053→054、relink各15/28成功。
Gitなし通常realizationは成功したが、既存valid outputへの--rebuildはwhole-output不一致で失敗。
親が--keep-failedで実再compileし.checkを保存、全58 entries比較でheader-dependencies.txtだけ異なると確認。
23 objectの依存先は同じでmtimeとparallel完了順のみが異なる。raw binaryは公開物と同一hash。
元outputと新compile.check双方のCLI15/PTY28、derivation source/tools exact tree、旧7release/tag不変/latest054も親が完了。
**機能gateは成功、package全体の再現性gateは失敗のまま。全gate成功へ読み替えない。**
公開tag/assetsは変更しない。再現性修正は上記0.5.5candidateで別途検証。
CIがbranchのprepare_release=trueでもpublishはskipされる。main/tag/公開資産は0.5.3のまま。

隔離source `/tmp/opencode/tui-job-runner`、commit `83761086b8fed278e75386e1fcc1fcf82654389d`。
`src/tui_job.c` / `include/bsess_tui_job.h` にowned direct child / bounded capture / deadline / cancelを分離。
親がmodule/header/TUI差分を確認し、argv構築・tab/context bindingブロックが公開0.5.3とbyte一致することを検証。
既存tools a6be07eで通常Release24/24（317.52秒）、ASan/UBSan24/24（335.08秒）成功。
親が完了logとclean source SHAを直接照合。log `/tmp/opencode/tui-job-runner-{release,asan}.log`。
実描画依存付きdemo testsもcandidate binaryに対して11/11成功、skipなし。
log `/tmp/opencode/tui-job-review/real-demo.log`。合成fixtureであり実browser/認証検証ではない。
常設lifecycle/fault testsは別tools worktreeで実装中。追加tests・固定pairのCI・配布gateは未完了、未公開。

## 0.5.3 Tab binding / CLI demo candidate（2026-12-12）

公開後検証 COMPLETE PASS: `/tmp/opencode/release053-public.xr7y8gbz/evidence.json` / `SUMMARY.md`。
外部driver生成・編集のindent不備2件と誤ったNix --rebuild指定を修正し、親が残る全gateを直接実行。
--rebuildは既存outputの比較用であり、未buildのderivationに指定した失敗。通常buildで実コンパイルを実施。
公開10資産はCI bytes一致、checksum9+4257、source/toolsの全tracked bytes一致。
公開binary CLI15/PTY28/Chrome24/Firefox9、pristine/modified GLib relink各CLI15/PTY28成功。
Gitなし公開materialsの実コンパイルlogを確認、生成binaryも公開binaryと一致、CLI15/PTY28成功。
実network fresh installと公開0.5.2→0.5.3更新、各fresh/before/after CLI15/PTY28成功。
cookie/session互換・alias/PATH/uninstall/foreign files/lock保持、旧6release/tag不変・latest0.5.3確認。
実browser/認証成立の検証ではない。録画時generator hashを現行tools hashと同一視しない。

公開追記: 0.5.2公開後の全gate成功を証跡・実ログ・checksumで親も確認後、
mainを最終source a3799a9へfast-forward、v0.5.3 tagを作成し、固定CI資産10件を公開。
GitHub latest v0.5.3を実APIで確認。公開後検証は別途進行中で、まだ完了とは扱わない。

CI修正後の最終source `a3799a964bd1dfc68fcd01875e97b10d9bcfdc53`、
tools `a6be07efa765b65834c1ada2d6b6351aad3491f8`。
旧CI d0/5cb はLinux全6構成demo-fixturesがpyte不足で失敗。Nix test shellでのみ検証しstdlib経路の依存漏れを見落とした。
raw CLI captureを描画依存から分離。python -Sで8実行/3実描画skip、実描画付き11/11成功。
Mac設定は導入済みHomebrewをupgradeしない形へ修正（公式manpageで環境変数仕様確認）。
最終CI `48829563145` は全11検証jobs成功。
native Release24 / ASan24 / guards15 / real demo11、Linux6各24、Mac両arch各11 / offline8 / PTY28成功。
portable CLI15 / pristine・modified relink各CLI15。外側checksum9 / 内側4257、両SHA/tree/capture provenance一致。
source archive64files、tools62filesを固定Gitと比較一致。READMEはuser91本文＋CLI GIFのみ。
親もGitHub APIのsuccess/headShaと公開予定assets9チェックサム / PROVENANCEを直接照合。
Assets directoryは `/tmp/opencode/release053/final-assets.path` に記録。まだtag/releaseは未実施。
fresh remote cloneでtools自動取得、Cookie/Tab/integration3 suites成功、同入口の実CLI GIF生成成功。
証跡 `/tmp/opencode/release053-clone.38AA/`、`/tmp/opencode/release053/ci-fixed-summary.md`。
0.5.2公開と公開後検証が先行条件。新しい機能phaseを増やさず残るrelease gateを処理する。

以下は先行candidate d0/5cbの記録。C実装は最終sourceから差分なし、CI/tool修正は区別する。
Source `d0e6dabb54049e2f846239164f58b6c3718e077e`、tools `5cb5b1168b49d12bec026712c49248a3e19b1b31`。
typed tab metadata / query / binding / private ref cache validationを共有。
main→liveの取得前と取得後でnullable contextを含め再検証。queryのNULL（条件省略）とbindingのNULL（未知）を区別。
ID重複・context NULL↔emptyをfail closed。formalIDとshort ref、Cookie context numeric aliasを混同しない。
TUIは既知contextだけ子argvへ固定。不明contextのUI表示→exec間固定は対象外でArchitecture/release notesに明記。
ref付与はshallow staging・必要なcache保存後にallocation-free commit。失敗時の入力部分変更を解消。
Release / ASan各102/102 Python tests＋新C harness成功。実APIのOOM・invalid profile・unsafe-runtime savefailure rollbackを確認。
独立refreshed oracle：276,982 checks＋JSON-free core169 checks成功。
Actual API各Release/ASan19,446checks、non-save54 / save73 allocation失敗で入力非変更。
旧partial mutation17/100は0/100へ。証跡 `/tmp/opencode/tab-oracle-review/REPORT.md`（hashes/limits含む）。

CLI実PTYデモ3コマンド、全exit0、合成URL一致 / redaction / role / evidence確認。
CLI GIF 1096×708 / 5frames / 16.9秒。SHA256 `e9340449d95daadd7b25095eb4285f0ee9f3abd897f9da451ec7b12aedd1c75f`。
candidate source a5209e0の実buildから録画、public binaryとの同一性は主張しない。
既存TUI5を含むdemo10tests成功。実profile/認証データ不使用。通常runtimeに描画依存なし。
ユーザー手修正91bab4fcの日英READMEを維持し、CLI GIF2行の追加以外byte一致を確認。
親がGIF先頭frameとsession詳細frameを読み取り確認。rootREADMEに設計/制約の説明を戻していない。
最終pair全24 CTest / sanitizer / static export / relink / rebuildは統合実行中。
実CI `48823366699` 実行中。branch実行のためpublish skip予定。0.5.3公開は0.5.2公開後検証完了後。

## 0.5.2 Cookie selection candidate（2026-12-12）

公開後検証 COMPLETE PASS: `/tmp/opencode/release052-public.TZls/evidence.json` / `SUMMARY.md`。
匿名HTTPS10資産はCI bytes一致、checksum9+4249、公開binary CLI14/PTY25/Chrome24/Firefox9成功。
公開materialsのpristine/modified GLib relink、Gitなし実コンパイル各CLI14/PTY25成功。
再構築binaryも公開binaryと一致。実network fresh install/公開0.5.1→0.5.2更新、
cookie/session互換、PATH/uninstall/foreign files/lock保持、旧5release/tag不変を確認。
親も公開資産9checksum、再構築実ログ、再構築と更新後テストログを直接照合。
以下のrunner未取得記録は初回attemptの履歴であり、最終attempt2は全11検証job成功。

CI修正後の最終source `678f1c7414f5385af31ee5dca2e7bbdd648f051a`、tools `a424104e1e2101500c81c5c743297411e48a4674`。
実CI `48821800587` はMac runner未取得＋IntelのHomebrew source upgradeでtimeout。pendingではなくfailure。
実ログでCMake既存4.4.3を4.5.1へ更新する27分buildを確認。HOMEBREW_NO_AUTO_UPDATE / NO_INSTALL_UPGRADE / NO_INSTALL_CLEANUP、依存step10分制限に修正。
修正後run `48829558571` のIntel依存導入は約11秒、CTest10 / offline8 / PTY25成功。
native Release/ASan23、Linux全6構成、portable成功。残るarm64はcapacityで未取得、全体終了後に失敗jobだけ1回再実行。
再試行job `150153242255` も188秒時点でrunner未割当を有限監視で検出・報告。追加retryや公開は行わず、このjobのみ監視中。
出力assets9checksum / source+tools provenance / source archive / userREADME byte一致は確認済み。
fresh cloneからtools自動取得でCookie/session/integration3 suites成功。証跡 `/tmp/opencode/release052-clone.ACEe/`。
現時点では最終pairのMac arm64は未検証、全gate成功とは主張しない。

以下は先行candidate / 旧CIの証拠（最終pairへ読み替えない）。
0.5.1候補とは別worktreeで継続。Source `e1c95f0ab61b01aa1aab3dd9daebd0dc0b08cc48`、
tools `6c9ca82492d8fa0dc6c20c1a23d66ea3fb8d5df6` を固定。
JSON非依存の共通Cookie metadata / query / policy、stable JSON selection境界、
session metadata共有、typed roleによるatomic fetch選別を実装。旧matcherを撤去し全4呼び出し元を移行。
Chrome URL filtering / scoped ciphertext / key access / 後段name選択の順序は維持。

Source core `9ce4b00` に対してfocused回帰5 suites各Release / ASanで104/104成功。
offline18 / chrome34 / live22 / session8 / UX22。
UX比較はtimings_ms / process_usageのみ正規化し、Cookie metadata / redactionは検証。
新Cookie pure coreをC17 -Werrorで単独compileし、未解決symbolにJSON/CLI依存がないことを確認。
証跡 `/tmp/opencode/cookie-verifier-{target,asan,baseline}.log`、`/tmp/opencode/cookie-pure-core.PIYo/`。
旧pair e1/6cの全Release23/23、ASan23/23、static/export/provenance/checksums4249成功。
元binary / pristine・modified GLib relink / Gitなし再構築各CLI14/PTy25、installer72、native upgrade/rollback/uninstall成功。
証跡 `/tmp/opencode/release052/local-release/REPORT.md`。
独立oracleは247,024差分cases、allocation失敗1,134箇所、ASan/UBSan/leak確認成功。
Source e1c95f0のC/headers/CMake/dataはreview対象9ce4b00とbyte一致。
固定時刻の比較ではdeep equalityとserialized key orderを確認。任意のCookie追加fieldsも保持。
最終選択だけ時刻snapshotを一度取得する実装差を再現：同時刻で有効な2 recordsが
旧per-record時計では1件、新snapshotでは2件残る。完全な時間的同一性は主張しない。
取得側per-record判定と最終passの二段階は残り、差はrelease notesに明記。
証跡 `/tmp/opencode/cookie-oracle-review/REPORT.md` と同directoryのharness/hashes/log。
実CI `48816542501` は全検証成功、checksum9/9、nested材料4249一致、publish skip。
ユーザーREADME手修正91bab4fcを継承したsource `db5e5f565e5e7de836a40344b7b1e41294494f37` へ更新。
C/headers/data/CMake/cmake/flake/release/dev/pin/workflowは旧e1からbyte差分なし。
新pair実CI `48821800587` を実行中。新artifactを使い、古いREADMEをreleaseへ戻さない。
0.5.2公開は0.5.1公開・実取得検証完了後。main / 公開tag / assetsはこの作業では未変更。

## 0.5.1 maintainability 公開完了（2026-12-12）

Source `45b0eb63baf89d9c63ede89c411ed39de70387ea`、tools `7136142ed2d2e5a746ef64057339e25b3f6b6505`。
公開v0.5.0のC機能（Chrome profiles / Firefox探索 / TUI URL editor）を保ち、
session分類coreをJSON非依存のC17型へ分離。既存APIはJSONadapterとして保持。
個別Cookieの既存aliasは成功時も書換えない。配列要素をstaging済みcopyへ交換しbundleと共有する。
エラー時入力非変更。不正Cookie配列/非objectはBS_SOURCE。backend/TUI JSON移行は未完で明記。

最終sourceに対して旧v0.5.0との独立oracleを再実行し、50,000差分cases
（bundles / mutated cookies / serialized key order）成功。allocation失敗216箇所でrollback成功。
証跡 `/tmp/opencode/release051/final-session-oracle.log`、再現harness `/tmp/opencode/session-oracle-review/`。
外部Jansson lexer内部のOOM回復は保証対象外（別agentが注入時crash観測）。

fresh remote cloneから `./dev test --nix --test 'integration|session|developer-entrypoint'` を実行。
第2checkoutやSHA手入力なしでpin取得、build、4/4 suites成功。
clone内sourceを変更し、cache側CLI testを1件追加して再実行し15 tests成功。
同じdev入口から実TUIの合成GIF生成成功。実profile・network認証は使用しない。
証跡 `/tmp/opencode/release051-clone.H7zv/`。

最終sourceのNix native build成功、version0.5.1、bare ELF、runtime closure28 paths、
Python/browser/driver不在。証跡 `/tmp/opencode/release051/native-package.path`、`native-closure.txt`。
日英README / build / architecture / contributing / demo docsの相対links、shell構文を確認。
GIF hash一致、README recipes各5行以内。実PTY/GIF/interactive終了・signal5 testsはcandidateで成功済み。

全Release/ASan統合は各22/22成功（314.98秒 / 332.24秒）。
Static build/export、両SHA・tree hash、4243 checksums成功。
元binary / pristine・modified GLib relink / Gitなし再構築各CLI14 / PTY25成功。
local package checksums7/7、installer72、実native install / test-only upgrade / rollback / uninstall smoke成功。
証跡 `/tmp/opencode/release051/local-release/REPORT.md`、assets `/tmp/opencode/release051/local-dist`。
再構築物の再export・実外部network取得はこのローカルgateでは未実施。
実CI `48811143892` 成功。macOS arm64のhosted runner容量不足のみ一度再実行。
Linux6構成各22、Mac両arch各9 / installed offline8 / PTY25、native guards15 / Release22 / ASan22 / demo5成功。
CI artifact全9 checksums / PROVENANCE pair / source archive完全一致を確認。
証跡 `/tmp/opencode/release051/ci-summary.md`。
検証済みsource45b0eb6へmainをfast-forward・pushし、v0.5.1 tagを同commitに作成・push。
CI artifactを変更せずv0.5.1公開、latest0.5.1確認。
Release https://github.com/Captain0hamu/seshpeek/releases/tag/v0.5.1 。
公開後検証完了。匿名HTTPS全10 assets / SHA9/9 / CI artifact全10ファイル一致。
Fresh公開materials4243 checksums、両SHA/tree/capture provenance、source全56files一致。
公開ELF CLI14 / PTY25 / Chrome profiles24 / Firefox platform9成功。
公開fresh materialsのpristine / modified GLib各CLI14 / PTY25成功。
実network fresh installと公開0.5.0→0.5.1 update、前後CLI14 / PTY25 / roles/hints/session互換確認成功。
3aliases / PATH / uninstall rc復元 / foreign保全 / stable lock成功。
Installed PTYのみharness BINARY.resolve()でalias所在がずれる問題を外部copyのabsolute()で調整。
製品・固定tools・公開物は未変更。将来のtests側修正は0.5.3で別扱い。
旧4releases metadata/assets/tags不変。終了時latest0.5.1。
証跡 `/tmp/opencode/release051-public.xjs3/evidence.json`、`SUMMARY.md`。

## v0.4.1 保守版公開完了（2026-12-11）

commit `82ebd053cdf108a91422c59c73bb7b81bfdb42d1` の v0.4.1 公開完了。
Tag workflow `48792158799` 成功。latest は v0.5.0 維持。
9 assets匿名HTTPS取得、checksum8/8一致（未署名）。
公開ELF / 新規NETWORK install / 実0.4.0からのupdate各CLI14 / PTY21成功。
Install既定 / alias重複排除 / 異なる既定の曖昧性 / 未一致fallbackを確認。
Fresh materialsのpristine / modified GLib relink各CLI14 / PTY21成功。
aliases / PATH / FEATURES / uninstall rc復元・foreign保全・stable lock確認。
旧0.3 / 0.4 / 0.5 assets・tags不変。main / 実profile変更なし。
証跡 `/tmp/opencode/release041-public.iwi0yryf/evidence.json`（success=true）。

## main / verification 分離・統合中（2026-12-11）

最終候補は source `3131283e9ea38786e191f515f946759542a1d60c`、
tools `750caf5abc1e73191e662bcfa45d816ff6fecc56`。
配布材料の nixpkgs override を共通 lock / rev / NAR hash と比較して拒否する assertion を追加。
同じ nixpkgs の path override（revisionなし）も実際に拒否。
最終候補 CMake native build/install、installed CLI14 / PTY21 成功。
Python discovery なし。dev shell 起動時に libpcre2-8 の pkg-config diagnostic が出たが build/tests は成功。
証跡 `/tmp/opencode/split-cmake-install.lhay/`。
最終候補を private Nix profile に実 install、version / 3 aliases / 9 completions 成功。
証跡 `/tmp/opencode/split-private-profile.kh07/`、source/tool一致と45 filesの一覧は
`/tmp/opencode/split-final-audit/final-inputs.json`。
最終 pair の static 配布経路は統合検証成功。
static build / export / 両 SHA・tree hash / regular-file checksums4223件成功。
元 binary / Gitなし二root再構築 binary各CLI14 / PTY21成功。
Pristine / modified GLib relink各CLI14 / PTY21成功。
生成installer72件成功、native upgrade / rollback / uninstall / reinstall成功。
local download mirror成功（実外部network取得の検証ではない）。
`build/rebuild.sh` は0644、文書どおり `sh build/rebuild.sh` で成功。
再構築物の再exportは未実施。tracked edits / 公開変更なし。
証跡 `/tmp/opencode/split3-execution-report.md`、材料 `/tmp/opencode/split3-materials.exec01`。
最終 pair の全 CTest は Release17/17（303.72秒）、ASan/UBSan17/17（326.07秒）成功。
両 evidence passed、終了時 source/tools clean。
証跡 `/tmp/opencode/split-final-release-287VqyGr/`、`/tmp/opencode/split-final-asan-yglrI7Kw/`。
Negative実測5/5：source/tools SHA不一致、両root内build、合成cloneのdirty sourceを拒否。
証跡 `/tmp/opencode/split-negative-f_u_906v/negative-results.json`。
同 pair の実CI `48796917483` は native checkout の shallow Git による
`revCount is not available` で失敗（Release/ASan開始前）。guards12成功。
Linux6構成各17/17、Mac両arch各CTest7 / installed CLI8 / PTY21、portable export / relink / package成功。
native両checkoutにfetch-depth0を追加したtools `78dba84051b49555a84f13427cf795ca4f4f3a3e` と
pinのみ更新したsource `a7f2273fc6704e5faa184e59f4cbcd1e77fb74e0` をrefactor branchへpush。
新pair exact-input preflight成功、runtime / tests / build / export codeは前pairから変更なし。
修正後実CI `48801980502` は全11検証jobs成功、publish skipped。
native guards12 / Release17 / ASan17、Linux6構成各17、Mac両arch各CTest7 / installed CLI8 / PTY21成功。
portable build / export / pristine・modified relink / build-release / checksums成功。
両native evidenceでsource/tools SHA・tree・実行前後cleanを確認。
証跡 `/tmp/opencode/split-ci-full-history-summary-48801980502.md`。
同じ検証済みsource commit `a7f2273fc6704e5faa184e59f4cbcd1e77fb74e0` へmainをfast-forwardしpush済み。
primary checkoutもmainに切替、tracked45 files / clean、Python・tests・tools・内部docs公開なし。
内部docsはローカル保持、SECURITY.mdは復活させていない。
remote main / verification pin一致、旧v0.4.0 / v0.4.1 / v0.5.0タグ不変、latest0.5.0を更新後に確認。
main pushに伴う同一SHAのCI再実行の完了は、この記録では主張しない。

以下は先行候補での記録（最終候補へ流用して runtime 以外の成功を主張しない）。
候補 source `197a7d615c692aad1cb50d0f503860c1213e51e9`、tools `5aade5c737fc2e6e400e81b09fe64dd27d4ffcac`。
候補 main は tracked 45 files。Python / tests / tools / 内部 docs / SECURITY.md なし。
C / headers / data / release.json は v0.4.1 の `82ebd053` と差分なし。
tools checkout から重複 runtime source / metadata を除去。
manifest protocol1、固定 SHA reusable caller、README recipes の構文・各5行以内を確認。
通常 native / static を最終候補から Nix build し、bare ELF / version 0.4.1 を確認。
closure は native28 paths / static4 paths。Python / browser / driver 不在。
証跡: `/tmp/opencode/split-final-audit/runtime.json`。
exact-pair runner preflight 成功、異なる source SHA を実際に拒否。
Nix の `--override-input` により self.rev が消える挙動を再現。
tools revision は source pin の Git tree と self.narHash の一致時のみ復元。
最終 pair は tools SHA 一致、不一致の旧 pin では uncommitted（export拒否）を実測。
全 CTest / ASan / static export / relink / rebuild / installer / GitHub CI は進行中。
main はまだ更新していない。公開タグ・既存 assets の変更なし。

## v0.5.0 公開完了 / v0.4.x PR review（2026-12-11）

v0.5.0 は `feature/lean-native` commit `6d12ca249dfa2d749cf195b6bb81812eda5e5901` から公開済み。
[Release](https://github.com/Captain0hamu/seshpeek/releases/tag/v0.5.0)、draft=false / prerelease=false / latest確認。
[Tag workflow 48780808555](https://github.com/Captain0hamu/seshpeek/actions/runs/48780808555) 全4 jobs success。
全9 assets匿名HTTPS取得、checksum8/8、static hashはcandidate b013735a…と一致。
公開ELF CLI14 / PTY25 / Chrome profiles24 / FF platform9成功。
Network install実prefix CLI14 / PTY25、PATH / FEATURES / uninstall保全成功。
公開fresh materialsのpristine / modified GLib relink各CLI14 / PTY25成功。
証跡: `/tmp/opencode/release050-public.j1ujrein/evidence.json`。
v0.3.0 / v0.4.0 assets・tags、main `2d1143b` は不変。

PR #2 (`9921236`) を隔離worktreeでreview。関連5 suitesはRelease / ASan各成功。
同じcanonical profile pathの別IDが複数あると、PR単体はdefaultsを重複計上してexit2になるregressionを再現。
既存v0.4.0は同fixtureでexit0、v0.5.0もexit0。
`fix/v0.4.1-profile-default` にPR原commit＋補正4089ee1＋現main docsのmergeを用意・push。
HEAD `b1cf3402c7874bdc5631315b9642543957fecce2`、mainとの差分はsrc/offline.c / tests/test_offline_extra.pyの2 filesのみ。
追加testのred→green、offline14、関連5 suites各Release / ASan成功。
証跡: `/tmp/opencode/pr2-maintenance-tests.log`、`/tmp/opencode/pr2-alias.1dgk82sj/evidence.json`。
PRのmain merge / v0.4.1 tag・releaseは未実施。v0.4.1を公開するならlatestはv0.5.0に維持する。

## 0.5.0 native CI 修正後（2026-12-11、6d12ca2）

`6d12ca249dfa2d749cf195b6bb81812eda5e5901`。
先行a3b807bのUbuntu ARM矢印検査失敗 / Darwin PTY timeoutを受け、
tests/test_tui.pyのみduplex nonblocking送信・partial write / EINTR / EAGAIN処理・完全frame acknowledgementへ変更。
本体C / headers / CMake / flake / versionはa3b807bと一致。

- [Normal CI](https://github.com/Captain0hamu/seshpeek/actions/runs/48775617884): Release / Sanitizer各18/18、native closure / ELF gate成功。
- [Portability](https://github.com/Captain0hamu/seshpeek/actions/runs/48775617990): 全6構成18/18、TUI25/25。
  Fedora両CPUのFirefox162.0 / geckodriver0.37.1 smoke12 / stop成功。
- [Darwin attempt2](https://github.com/Captain0hamu/seshpeek/actions/runs/48775617997/attempts/2):
  Intel / arm64各7/7、configured / installed TUI各25 methods中24成功1skip（Chrome offline未対応）。
  Installed offline8、aliases / 9 completion files成功。
  Intel初回は依存導入中cancel、1回のjob再実行で成功。arm64は初回成功の引継ぎ。
  証跡: `/tmp/opencode/release050/native-6d12-summary.md`。
- v0.5.0 tagをこのcommitに作成・push。mainは2d1143b維持。Tag release workflowは別担当で追跡中。
- リモートv0.5.0 tagからprivate Nix profileへ実install成功、version / 3aliases / ELF magic確認。
  Runtime closure28 paths、Python / Firefox / geckodriver / Chromeなし。
  証跡: `/tmp/opencode/release050/nix-tag-install.cHVNaIpV/`。

## 軽量 native branch / profile 探索（2026-12-11、a3b807b）

`feature/lean-native` source `a3b807b2806097b616332a05b0c4414399bb270d`、0.5.0 candidate。
main は `2d1143bd66dc4cbc3d37b28529bc1810aef927ac` のまま。新tag / releaseはまだ未作成。

- Host Release / ASan・UBSan各18 suites成功（315.73秒 / 336.55秒）。
  証跡: `/tmp/opencode/release050/host-{release,asan}-ctest.log`。
- Default Nix packageはwrapper無しELF。runtime closure 28 paths / 95,872,000 bytes、Python / Firefox / geckodriver / Chromeなし。
  旧defaultは315 paths / 1,616,670,096 bytes。共有依存先を含むclosure合計で、download量や単体ELFサイズではない。
  `checks.x86_64-linux.lean-runtime`成功、実packageのChrome profiles24 / PTY24成功。
  private Nix profile installでも3 entrypointsとversion0.5.0 / help / ELF magic確認。
- Static candidate: 18,343,680 bytes、SHA256
  `b013735aaf1aa4fcb6817f199678789976cd4a4372162bd4640fb3e996d7759f`。
  17 C17 units / 17 objects、INTERP / dynamic / NEEDED / RPATHなし、GNU_STACK非実行。
  CLI14 / PTY24 / Chrome profiles24 / Firefox・platform9成功。
- scratch: Python / shell / browser / driver / Nix無し、read-only・network無し・bind無しで14 checks成功。
  Firefox / Chrome自動探索と平文抽出、複数Chrome候補のexit2 / 明示ID選択を含む。
- pristine / modified GLib relink各CLI14 / PTY24、実installer CLI14 / PTY24、実0.4 downgrade / 0.5 rollback / rc復元 / foreign files / stable lock成功。
  Export28 components / 4,210 checksums。
  証跡: `/tmp/opencode/release050-candidate.E1SUEiqh/evidence.json`。

友人環境のOS / エラー全文は未提供で、その環境での成功は未確認。
Chrome discovery / URL TUIの実browser互換性は合成fixture試験と区別する。
既存v0.3.0 / v0.4.0 tag・assetsは変更していない。branch native CIは別担当で追跡中。

## 通常 Usage と README の簡素化（2026-12-11）

実装 `4594c49`、READMEの追加簡素化 `39c0044`。mainへ通常push済み。
通常起動は11行のUsage / 主要コマンド / help入口のみ。
Purpose-command default / Also / 全option / browser・legacy構文は明示helpへ分離。
installed firefox-localの実PTY helpでargparse配色を確認し、見出し青 / command緑 / optionシアン / 引数黄 / executable紫を使用。
短長optionは両方シアンへ統一。説明文は無彩色。

- UX21 tests: Release / ASan・UBSan各成功。TTY / pipe / NO_COLOR / TERM=dumb / explicit override / JSONを検査。
- 最終source全17 suites: Release313.29秒 / ASan331.67秒、各17/17成功。
  証跡: `/tmp/opencode/help-compact-final-{release,asan}-ctest.log`。
- README148行、全12 Bashブロックは2〜5行。bash -n / fences / details検査成功。
  Source導入のgit clone / cd、Macの前提、Nixのclone不要経路を明示。
- Source audit検出0件（heuristicの限界は従来どおり）。既存profile / firefox-local installationは変更なし。

新releaseは作成せず、公開v0.4.0のtag / assetsは変更していない。
今回変更のMac / native ARM再実行はこのlocal gateには含まない。

## v0.4.0 公開完了（2026-12-11）

ユーザーの明示的な release 作成依頼により、annotated tag `v0.4.0` を
`088851330886385ff01bc6fc151456317a36b8da` に作成。
実装・tests・build files は検証済み `e438983` と一致し、差分は README のみ。

- [Release](https://github.com/Captain0hamu/seshpeek/releases/tag/v0.4.0): draft=false / prerelease=false / latest確認。
  公開時刻: 2026-12-11T05:26:07Z。
- [Tag workflow 48717929303](https://github.com/Captain0hamu/seshpeek/actions/runs/48717929303):
  validate / checks-native / checks-portable / publish の4 jobsすべてsuccess。
- 全9 assetsを認証header無しの匿名HTTPSで取得、SHA256SUMSの8 entriesが全て一致。
  公開binaryは18,330,840 bytes、SHA256
  `4a746268f82948ee29343dcc12123581786a7d660e2d94405f662a412913c3f1`。
- 公開binary CLI14 / PTY21、network modeで導入した実prefix entryのCLI14 / PTY21がskip無しで成功。
  private HOMEで3aliases / FEATURES tui=1 / Bash PATH、uninstallのforeign sentinel保持 / rc復元 / stable lockを確認。
- 公開source tarに内部docs / AGENTS / SECURITY / private dataなし。tagのREADMEとinput parserが存在。
- v0.3.0のasset IDs / digests / size / updated_at / tag targetは公開前後で不変。
- 証跡: `/tmp/opencode/release040-public.e2a9sqkh/evidence.json`。
  最終Nixpackageのwrapper19 / hiddenELF2、直接nix runのsynthetic PTY操作も成功。
  証跡: `/tmp/opencode/nix04-independent-MUXdPH4j/REPORT.json`。

Checksumsは未署名。公開配布targetはLinux x86_64のみ。
macOSは実験的Firefox offline-only、ARM / Mac配布artifactや一般サイト認証成立は主張しない。

## TUI 最終修正の native / static gate（2026-12-10、e438983）

対象 source: `e4389833385094db758dea608dc0cce8e701cc93`。0.4.0 は未公開。
入力期限の検査を explicit monotonic time を渡す pure C parser unit に分離。
100ms＋100ms の回帰検査は runner の sleep 精度に依存せず、期限更新を除いた mutation が失敗することを確認。
PTY21件では実入力・画面遷移・terminal復元・alias/backend接続を別途検査する。

- [Linux native matrix](https://github.com/Captain0hamu/seshpeek/actions/runs/48503132089):
  Ubuntu / Fedora / Alpine × x86_64 / aarch64 の全6構成、各17 suites成功。
  Fedora両CPUの Firefox162.0 / geckodriver0.37.1 smoke12 checks / stop成功。
- [Release / Sanitizer](https://github.com/Captain0hamu/seshpeek/actions/runs/48503132176): 各17 suites成功。
- [Darwin](https://github.com/Captain0hamu/seshpeek/actions/runs/48503132237):
  arm64はattempt1成功。Intelは依存導入時cancel後、[attempt2](https://github.com/Captain0hamu/seshpeek/actions/runs/48503132237/attempts/2)成功。
  両CPUともconfigured7 suites / PTY21、installed offline8 / PTY21、aliases / 9 completion filesの検査成功。
  Intel環境: macOS15.7.9 / Darwin24.6.0 / x86_64 / Apple clang17.0.0 / Xcode16.4 / SDK15.5。
  Firefox offline-onlyというcapability制限は変わらない。Mac live / Chrome / Keychain / 配布artifactの成功ではない。
- Fresh Linux x86_64 static candidate: SHA256
  `4a746268f82948ee29343dcc12123581786a7d660e2d94405f662a412913c3f1`、18,330,840 bytes、16 objects、9 completions。
  Interpreter / dynamic sectionなし、GNU_STACK非実行。CLI14 / PTY21 / pure C input unit成功。
  Pristine / modified GLib relink各CLI14 / PTY21、installed CLI14 / PTY21、rollback後PTY21成功。
  実0.3.0へのcontrolled downgrade / rollbackでTUI alias消失 / 復元、PATH / rc / foreign files / stable lock / retirement receiptsを確認。
  Export4,207 files / 28 components / 212 notice pathsをchecksum検証。
  証跡: `/tmp/opencode/seshui-e438-4y_mjhpx/FINAL-REPORT.json`。

公開v0.3.0 assetsは変更せず、新tag / releaseは作成していない。
自動・合成試験の成功を、任意サイトの認証成立や全ユーザー環境での互換性へ一般化しない。

## TUI 導入後の再検証（2026-12-10、7e1966c）

未公開 0.4.0 の source `7e1966ccb25f67569d12d772ac70fed51a969fd4`。
公開 v0.3.0 の tag / assets とは別の検証。

- Host Release / ASan・UBSan は各16 suites成功（317.96秒 / 332.87秒）。
  証跡: `/tmp/opencode/seshui-7e1966c-{native,asan}-ctest.log`。
- [native-portability run 48490125642](https://github.com/Captain0hamu/seshpeek/actions/runs/48490125642):
  Ubuntu / Fedora / Alpine × native x86_64 / aarch64 の6 jobsすべて成功。
  各 CTest16 / TUI21。Fedora 両CPUの専用profile実 Firefox smoke / stop成功、
  Firefox162.0 / geckodriver0.37.1。サーバー認証成立の検証ではない。
- [native-and-release-checks run 48490125573](https://github.com/Captain0hamu/seshpeek/actions/runs/48490125573):
  2 jobs成功。Release / Sanitizer 各16 suites、installer72、release tooling28、audit7、portable CLI14。
- [Darwin run 48490125510](https://github.com/Captain0hamu/seshpeek/actions/runs/48490125510):
  Intel / arm64 とも CTest5/6、TUI21中1件失敗。
  `test_split_arrows_use_inter_byte_not_whole_sequence_deadline` の delayed Down が timeout。
  Terminal属性復元assertionは解消し、kernel-only往復の `lflag=0x20000000` 差分を観測。
  Installed alias / installed PTY stepは両CPUともskippedで未検証。

先行 local static candidate の SHA-256 `81bb89b00de6e247481874633b12457bb146b924259913c4d1b5d189c056a32c`
は、その後の renderer / input 修正前の artifact。CLI14 / PTY19、pristine / modified GLib relink、
実0.4→0.3 downgrade→rollbackの成功記録は保持するが、最終修正版の検証へ流用しない。
証跡: `/tmp/opencode/seshui04-nusczvdr/FINAL-REPORT.json`。

## 公開 v0.3.0・複数 distro・native Mac・ARM cross の結果確定（2026-12-10）

先行 Linux x86_64 の P2〜P5 配布 goal は公開・network installまで確認した。
新しい active goal（`GOAL.ja.md`、local-only）は継続中。以下の成功は commit / artifact / 実行方式ごとに分け、
過去節の未完了状態・旧名・countsは当時の記録として保持する。

### Immutable v0.3.0 の公開と匿名 network install

公開先: [v0.3.0](https://github.com/Captain0hamu/seshpeek/releases/tag/v0.3.0)。
Release workflow `48455503390` は全 jobs成功、対象は immutable `bbb2e2f`。
`source.tar.gz` を含む9 assetsを公開し、匿名 HTTPSで取得した `SHA256SUMS` の8 entries全てを検証した。
公開 executable の approved SHA-256は `a41194536e615853eedd3059a06f8f358fc2ad2c6bda31567e714bd720e85b63`。

実 network installer を private HOME / prefixで実行し、両aliases / help、tagのCLI14 tests、
owned uninstall、foreign sentinel保持、stable prefix lock / receiptsの保持が成功した。
Evidenceは `/tmp/opencode/seshpeek-public-installer.log`、`/tmp/opencode/seshpeek-public-private-home.log`、
`/tmp/opencode/seshpeek-release-48455503390.log`。
公開 installer は shell startup filesを変更せず、PATHは手動設定。
Main の新しい PATH flags / 自動設定をこの immutable assetへ適用・転記しない。
Unsigned same-origin checksumsは破損検出であり、署名者真正性の証明ではない。

### Native macOS arm64 / Intel の限定 gate

対象 commitは `82eca127fd739491d8df0a90eec766e84a30da4c`、workflow `48463761562`。

| Runner CPU | Native OS | Toolchain / SDK | CTest |
|---|---|---|---|
| arm64 | macOS15.8.2 | Apple Clang17 / SDK15.5 | 4/4成功、1.00秒 |
| x86_64 | macOS15.7.9 | SDK15.5 | 4/4成功、3.61秒 |

Configured4 suitesは Darwin Firefox-offline Python8 methods、completion-build5 methods、
Darwin metadata C harness、unavailable-capability C harness。
Native SDK / libc / filesystemで synthetic Firefox offline / CLI ordering と拒否境界を確認した。
実 macOS Firefox browser smoke、Chrome / Keychain、managed live、Mach-O配布 / signing / notarizationは含まない。
`e272c40` のprintf format annotationは Linux rebuild / selected tests成功だが、
Apple Clangでwarningが消えたかを確認する最新CIは未実測。この旧commitの成功で代用しない。

### Nixなし Linux distro / libc gate

いずれも x86_64 Docker userspaceの native buildとCTestであり、別kernel / desktop / 実browserの成功ではない。

| Distribution | Compiler / libc / curl | CTest14 suites | Private log directory |
|---|---|---:|---|
| Ubuntu26.04.1 | GCC15.2 / glibc2.43 / curl8.18、ws/wss=1 | 成功、204.39秒 | `/tmp/opencode/distro-ubuntu.PkXTS1/logs/` |
| Fedora43 | GCC15.3.1 / glibc2.42 / curl8.15、ws/wss=1 | 成功、146.76秒 | `/tmp/opencode/distro-fedora.TwkXH8/logs/` |
| Alpine3.23.8 | GCC15.2 / musl1.2.5 / curl8.23、ws/wss=1 | 成功、143.22秒 | `/tmp/opencode/distro-alpine.QgDfuA/logs/` |

各 snapshotは207 Python methods + separate native process harness。Installer43を含む旧snapshotであり、
mainのinstaller57 / 221 methods成功と混同しない。
3つの source manifest bytesの SHA-256は共通で
`eba2c79b9017f4a6950967f487a4f75eff0808f843a54db042dc7d25dd5a12e8`。
Image / package / curl / source recordsは各log directoryに保持する。
Fedora43は2026-12-02 EOL（containerの `SUPPORT_END` と公式discussion210034の記録）で、
この結果は歴史的検証のみ。既定の推奨対象にせず、現行 Fedora45 gateは別担当が進行中。
Ubuntu24.04も別途buildしたが、curl8.5は ws=0 / wss=0で live-protocolが失敗した。
これは現行libcurl backendの既知制限であり、browserを別製品へ置換したり未実測fallbackで成功扱いしない。

### Main の static ARM cross / QEMU と x86_64

`78a2036` 系の現在の ARM static output:
`/nix/store/0hjj70dd5d4926m8w0ibgilzbw03qx9s-seshpeek-portable-static-aarch64-unknown-linux-musl-0.3.0`。
SHA-256: `89db4bc819f0e4f7924ee8419f343333a231eed54528149cde0b0c10b6caed32`。
Actual ELFは AArch64、interpreter / dynamic sectionなし、application objects13個、installed completions6 filesを確認した。
QEMU user-mode（x86_64 host）で CLI14 / UX18 / branding3 methodsが成功した。
これは実ARM machine codeのemulated実行であり、native ARM / ARM browser / keyring成功ではない。
`release.json` の公開targetは拡張しない。

Current x86_64は dynamic / staticの両方でCLI14ずつ成功し、completions6 filesを確認した。
Current static SHA-256: `7494c200c108e3ab415f824d8907daff5103e810fa2d19195dcdd539f53ea6de`。
この新binaryを公開 v0.3.0 の `a411…` hashへ読み替えず、既存tag / assetsも上書きしない。
旧harnessのobject数12というassertionは新しい `platform_linux.c` の13個と不一致だったが、
CLI / completion成功と切り分け、最終ELF / 全13 objectsを別途確認した。
Evidence: `/tmp/opencode/portability-current-{arm-build,arm-smoke,arm-elf,x86-build,x86-tests}.log` と
`/tmp/opencode/portability-final-binary-evidence.log`。

### 最新 host の full suites と実 browser / keyring

先行節の host Release14 suites / 190.77秒、ASan・UBSan14 suites / 205.93秒を維持する。
Linux登録対象の `def test_*` をregexで数え、221 Python methods（Darwin専用8を除く）+ native process harnessを確認した。
Release / ASanの各binaryで Firefox live / persisted offline、実 Google Chrome live、
Chrome offline / isolated actual Secret Serviceの3 smokesずつ（計6）が成功した。
Firefox161.0 / geckodriver0.37.1、Google Chrome158.0.8127.88。
Evidence: `/tmp/opencode/seshpeek-porting-browser-smoke.log`。

Main新PATH機能は下記のprivate native smokeで確認済みだが、旧 approved binaryを組み合わせた独立検証である。
今後の native ARM CI、Fedora45、最新MacCI、追加targetの実browser / packagingは未完了gateとして残す。

## Porting goal・cross-safe build・main PATH 機能の追加検証（2026-12-10）

ユーザーの明示依頼で `GOAL.ja.md`（local-only）を active goal にした。
複数 Linux distro / libc / CPU と macOS の環境依存除去・実測が主目標で、README 刷新は副作業。
以下は最新 host で確認した結果と、まだ完了通知のない gate を分けた記録。過去節は上書きしない。

### Linux host の最新 full regression

| Build | Suites | 実時間 | Private evidence |
|---|---:|---:|---|
| Release `build-migration` | 14/14成功 | 190.77秒 | `/tmp/opencode/seshpeek-porting-native-ctest.log` |
| ASan/UBSan `build-migration-asan` | 14/14成功 | 205.93秒 | `/tmp/opencode/seshpeek-porting-asan-ctest.log` |

Installer57 / release24 / completion-build5 methodsを含め、installer / release の除外なし。
Linux process harness、branding、platform、CLI / UX、実 shell completion、offline / live protocol /
Chrome offline / checker guards を実行した。
これは Linux host の結果であり、新 distro / ARM / native macOS の成功を意味しない。
以前の Debian13 suites + 計6実 browser/keyring smokes は当時の snapshot として保持し、新 PATH機能の Debian実測に転用しない。

### Cross-safe completion と platform 境界

- `e6fc1e9`: completion3種類を build 時に生成し、install は両名の6 filesを `install(FILES)` で配置する。
  Install 時 / cross install 時には target executable を起動しない。
  Fresh native build と private prefix `/tmp/opencode/sp-prefix.eIuRcCmc` の aliases / 6 completion filesを確認した。
  Helper5 synthetic testsは0.067秒で成功。Version / shell / nonempty output と atomic publish / failed temporary cleanup を検査する。
- Cross configure は emulator / 同 version host generator / 明示 disable のいずれもない場合に明確な error、
  `build-porting/seshpeek` を host generator に指定すると成功した。
  Fake aarch64 system + native compiler を使った policy testであり、ARM code生成・ARM実行の証拠ではない。
- `0f492d0`: timestamp identity / fd-relative private runtime の POSIX共有部と、Linuxの stat members /
  RSS KiB / executable / Firefox registry roots を分離した。
  Browser executable 探索から NixOS固有 path を外し、標準 fallback `/usr/local/bin:/usr/bin:/bin` を維持した。
- `98d9d3f`: Linux configure で SQLite deserialize、curl WebSocket API、pidfd syscall declarations を compile/link検査。
  Package名の存在だけで feature対応とは扱わない。Runtime WebSockets / kernel API 成功の証明とは別。

### Experimental Darwin と進行中の対象別 gate

`82eca12` は明示 `BSESS_EXPERIMENTAL_DARWIN=ON` の場合だけ Firefox offline core と Darwin metadata adapter を選ぶ。
Managed live / Chrome offline / Keychain は profile / runtime / browser / network / keyring操作前に unsupported を返す。
Linux pidfdを無条件PID signalで代用しない。GIO / Linux lifecycle sources は Darwinに linkしない。
Unavailable harness の Linux C17/Werror/assert有効 build / 実行と Python syntax は成功した。
Native Darwin SDKは hostにないため、これらは macOS build / runtime proofではない。
Native arm64 / Intel workflow `48463761562` は結果待ち。8 Firefox-offline Python tests / metadata harness等の native結果は未確認。

Ubuntu26.04 / Fedora43 / Alpine3.23 の digestを記録する Docker gate は実行中で、まだ成功を記録しない。
Linux aarch64 の flake / dependency / build gate も別担当が進めており、ARM成功の通知はない。
Emulation / cross configure / native runner / browser smoke はそれぞれ別の証拠として扱う。

### Main の installer PATH と private native lifecycle

`a98886f` の main installer は PATH bootstrap を追加した。実 shell startup を含む unit testsを実施し、
上記 full suites の installer57 methodsが成功した。詳細手順と opt-out は [INSTALL](INSTALL.ja.md) を参照する。
`ba98a26` は release fixtures の HOME / XDG / ZDOTDIR を private temporary scopeに固定し、package検査は `--path none` を使う。
Inherited `SHELL` があっても main host の実 HOME / startup files を変更しない。

Private evidence `/tmp/opencode/sesh-path-smoke.YM6NpDDn/` の release24 testsは8.109秒で成功。
現行 installer と旧 approved0.3.0 static binary / materialsを組み合わせ、native install / aliases / help /
CLI14 → private TEST-ONLY static0.3.1 update → rollback / CLI14 → uninstall → reinstall → uninstall を確認した。
両 CLI countsは実行時 summaryで検証。Foreign sentinels、stable lock inodeを保持し、rc filesは終了時に元のbytesへ戻った。
Private HOME / ZDOTDIR 内で Bash を選び、実 `bash --noprofile -ic 'command -v seshpeek'` が prefix/binを解決した。
Smoke出力 `persistent_shell_path=PASS` を確認した。

この実 binary の hash は旧 approved `a41194536e615853eedd3059a06f8f358fc2ad2c6bda31567e714bd720e85b63`。
**新 installer機能の独立検証であり、新しい porting core の static artifact成功ではない。**
TEST-ONLY0.3.1も公開版・次の正式 releaseとして扱わない。

### Immutable tag と公開の境界

v0.3.0 は旧 `bbb2e2f` の immutable tagとして push済みで、main の新 PATH機能・port変更を含めない。
Release workflow `48455503390` は結果待ちで、release / assets公開の成功はまだ確認していない。
最後に確認された branch CI の green / approved binary hashは旧 `bbb2e2f` のもので、新 portの成功へ読み替えない。
README刷新 `6146cb4` と docs同期 `db9a03c` は案内を更新したが、未完了 targetを対応済みにはしない。

## Remote 移行・uninstall retirement 強化の追加記録（2026-12-09）

以下は完了通知・実測 evidence を集約した最新状態。過去節の旧名・counts・途中状態は変更しない。
**最新 installer の個別試験と actual native lifecycle は成功。強化後の host 全13 suites再確認は実行中。**
最新 remote CI / tag / release 公開の成功はまだ確認していない。

### Remote 改名と CI の境界

- Canonical repository は `Captain0hamu/seshpeek` に改名済み。
  Repository ID `1489413273` を保持し、旧 `Captain0hamu/browser-session-cli` の301 redirect を観測した。
- HTTPS OAuth は workflow write scope が不足して push できず、既存 SSH 認可による push は成功した。
  認証情報・鍵・認証設定の変更は行っていない。Push 成功は CI / release 成功を意味しない。
- 旧 `b184e8b` の CI は native D-Bus socket の長い temporary path で失敗した。
  同 run の portable approved-hash gate は `a41194536e615853eedd3059a06f8f358fc2ad2c6bda31567e714bd720e85b63` で成功。
- `e55c959` で CI の private path を短い `/tmp/sp.XXXXXXXX` に変更した。
  関連する Chrome offline28 methods は Release / ASan の両方で成功したが、最新 remote CI 成功の代替にはしない。
  `1469798` は Debian context に `.github` を含める修正。旧 commit の CI 結果をこれらの成功へ読み替えない。

### Nix package と修正後 Debian gate

通常の Nix package:
`/nix/store/m3rf338pvp600qyxn41yw8nr6036jxgi-seshpeek-0.3.0`。
両 entrypoints の `seshpeek 0.3.0`、canonical auth patterns、両名の Bash / Zsh / Fish completions の install を確認。
Packaged binary に対する branding5 methodsは0.400秒で成功した。
これは Nix package の検証であり、store 不要な static artifact の検証とは別。

修正後の native Debian gate は Release / ASan 各13 suitesと、各 build の Firefox / 実 Google Chrome /
Chrome offline-keyring の3 smokes（計6）が成功した。
Summary: `/tmp/opencode/seshpeek-final-debian-fixed.log`。
詳細 logs: `/tmp/opencode/bsess-debian.WnaSKt/logs/`。
この snapshot の成功を、後から追加した uninstall retirement 強化の全 suite 成功には転用しない。

### Stable lock と atomic uninstall retirement

`f10dec7` の installer 強化は、installer43 testsが178.1秒、release24 testsが8.4秒で成功した。
Canonical root の作成・atomic retirement・復旧・EXIT cleanup を同じ prefix lock で直列化する。
Lock inode は uninstall でも unlink せず、checksum 付きのサイズ制限した receipt から cleanup を再開する。
小さな receipt は `PREFIX/share` に意図的に残す。Unverified drafts / abandoned material は保持し、推測して削除しない。
Deterministic concurrency test で cutover 中の別 process による canonical root 再作成を阻止することを確認し、
failure / SIGTERM / SIGKILL testsも成功した。運用上の保持契約は [INSTALL](INSTALL.ja.md)。

新 assets は private `/tmp/opencode/sesh-release-final.Q0PVW4/assets/`。
`SHA256SUMS` の7 entriesが成功し、生成済み asset `install.sh` と root の script が byte一致することを確認した。
Actual native binary0.3.0は引き続き hash `a41194536e615853eedd3059a06f8f358fc2ad2c6bda31567e714bd720e85b63`。
Upgrade は別途 build した private **TEST-ONLY static0.3.1**（store prefix `80psck13dqg7199g3zi29h5v7vif27v8`）で、
公開版・次の正式 release として扱わない。

`b665944` の actual smoke は install / aliases / help / CLI14 → update → rollback / CLI14 →
uninstall → reinstall / version aliases → uninstall を通過し、foreign sentinels を保持した。
Uninstall / reinstall / uninstall 前後で stable lock の `st_dev` / `st_ino` が不変で、
出力 `reinstall_with_stable_lock=PASS` を確認した。通常の user prefix は変更していない。

最新強化後の host 全 suite は以下へ記録中。**この追記時点では完了通知を受けておらず、成功を主張しない。**

```text
/tmp/opencode/seshpeek-retirement-native-ctest.log
/tmp/opencode/seshpeek-retirement-asan-ctest.log
```

Latest ready commit の選定・remote CI・tag / release 公開は、この再確認と別に結果を記録する。

## 最終 local gate 確定（2026-12-09）

下記の途中経過を上書きせず、最終完了の通知と実ログ確認を追記する。
**P3 / P4 / P5 local gate は通過。Remote 改名 / CI / release 公開 gate はまだ未完了。**
P5全体の完了や公開 download 成功を意味しない。

### 最終 Release / ASan・UBSan

| Build | Suites | 実時間 | Private evidence |
|---|---:|---:|---|
| Release `build-migration` | 13/13成功 | 117.75秒 | `/tmp/opencode/seshpeek-final-native-ctest.log` |
| ASan/UBSan `build-migration-asan` | 13/13成功 | 130.81秒 | `/tmp/opencode/seshpeek-final-asan-ctest.log` |

今回は installer を除外していない。Source の `def test_*` 宣言を regex count して196 Python methodsを確認:
既存123 + branding5 + installer37 + release24 + source-audit7。
Native process adapter harness 一つは別枠。実 Bash / Zsh / Fish の回帰も suite に含む。
下記の旧12 suites / installer除外の記録を最終結果として流用していない。

### 実 assets と native lifecycle

最終 assets は private `/tmp/opencode/sesh-final.goFaht/release-assets/` に生成した。
`SHA256SUMS` の7 entries全てを SHA-256で検証し、asset installer と root `install.sh` の byte一致も再確認した。

| Asset | Size |
|---|---:|
| `seshpeek-0.3.0-linux-x86_64` | 18,292,784 bytes |
| `seshpeek-0.3.0-linux-x86_64-materials.tar.gz` | 389,428,266 bytes |
| `seshpeek-0.3.0-linux-x86_64.THIRD_PARTY_NOTICES` | 1,907,102 bytes |

Binary hash は引き続き `a41194536e615853eedd3059a06f8f358fc2ad2c6bda31567e714bd720e85b63`。
実 assets で native installer smoke を2回通過し、install / rollback 後の各14 CLI testsを実行時 summary から検証した。
両 aliases / help、foreign sentinels の保持、owned uninstall が成功した。
Upgrade は private TEST-ONLY static0.3.1であり、公開版・次の正式 release として扱わない。

### Static runtime の観測範囲

同じ final hash に対する [次節](#最終-static-runtimep5-local-lifecycle-追加検証2026-12-09) の
host105 binary methods + metadata1、source/storeなし Debian105 binary methods、各環境の実 browser / keyring3 smokes、
4,187 material checksums、Debian pristine / modified GLib relink 各14 testsの記録を維持する。
Debian の runtime-only環境には CMake/source helper を置いていないため、branding全5 methods成功とは主張しない。
Binary-facing4 methodsは成功。Build-only1 methodを含めた最初の実行の helper不在errorも保持する。

CI artifact upload は tagだけ・retention1日とする変更を追加したが、remote CIの実行・成功はまだ確認していない。
本節は local gate の確定であり、remote/publication の結果を先取りしない。

## 最終 static runtime・P5 local lifecycle 追加検証（2026-12-09）

以下は main / installer / static 検証担当から確認した最新の測定を集約したもの。
過去節の counts / names / 未完了状態は当時の記録として保持する。
**最終 Release / ASan・UBSan の全13 suites はこの追記時点で実行中。成功したとはまだ記録しない。**
Remote 改名・push・release 公開も未実施。

### 同一 final hash の host / Debian runtime

Private evidence: `/tmp/opencode/sf-j0djr0rk/REPORT.md` と同 directory の logs / JSON records。
Binary は18,292,784 bytes、SHA-256:
`a41194536e615853eedd3059a06f8f358fc2ad2c6bda31567e714bd720e85b63`。

- Host: binary-driven105 methods + build-metadata1 method成功、skip0。
- Debian: binary-driven105 methods成功、skip0。`/nix/store` / `/src` / application source / data なし。
  最初に full branding suite を実行した際、build-metadata の1 method は source/CMake helper 不在で error。
  Binary-facing の4 methods は成功し、明示的な binary-only 再実行でも4/4成功した。
  この source を必要とする method の error を runtime failure や無条件の全 suite 成功へ読み替えない。
- Host / Debian の両方で Firefox live / persisted offline、実 Google Chrome live、
  Chrome schema24/v11 + isolated real Secret Service、synthetic session reuse/revoke、cleanup が成功。
- 最終 supporting materials の4,187 regular files の checksum を検証。
  Debian の Nix store / source checkout なし環境で pristine / modified GLib relink 各14 methods成功。
- ELF は interpreter / dynamic NEEDED / RPATH / RUNPATH なし、GNU_STACK は非実行。
  両 runtime gate 前後の binary hash、検査中の test/release metadata hashes は不変。
- Private TMPDIR は host26文字 / Debian18文字。Browser container は non-root runner、
  container 限定 `seccomp=unconfined` / shm-size1g。Host 設定は変更していない。
  実 profile / 外部認証サイト / installer suites はこの static 検証では実行していない。

### Installer / release 個別試験

- Installer37 tests成功、116.2秒。Release24 tests成功、8.2秒。
- Install / update / rollback の SIGTERM / SIGKILL journal recovery を含む fault tests を検証。
  Lock は `flock` を使い、verified older generations と small history journals は uninstall まで保持する。
  Unverified abandoned files は診断付きで保持し、無条件の cleanup はしない。
- Branding は5 methods成功、0.389秒。Metadata の型 / name / version / env prefix /
  runtime / repository / verified target を検証し、不正値は header 書込前に拒否する。
- Bootstrap は Linux/GNU core tools / `flock` 等を使う。
  Kernel >=5.3は pidfd API 前提条件の floor であり、Linux5.3 runtime 成功を示す記録ではない。
  実測 kernel は6.18系で、新 kernel でも sandbox が API を拒否する可能性を残す。

### 実 native binary の private-prefix lifecycle

`tests/smoke_install.py` を実 assets directory `/tmp/opencode/sesh-final.goFaht/release-assets/` に対して2回実行し、
両方で install / aliases / help / update / rollback / owned uninstall / foreign files 保持が成功。
Assets の `install.sh` と repo root の生成済み script が byte一致することを確認した。
Install 後と rollback 後はそれぞれ14 native CLI synthetic testsを実行し、stderr の test count から14を検証した。

Upgrade 用は別途 build した **TEST-ONLY0.3.1**:
`/nix/store/80psck13dqg7199g3zi29h5v7vif27v8-seshpeek-portable-static-x86_64-unknown-linux-musl-0.3.1/bin/seshpeek`。
次の正式 release、公開 asset、実ユーザーの update 成功を意味しない。
Synthetic upgrade notices と private temporary prefix を使い、通常の user install は変更していない。

CLI fixtures は inherited `BSESS_*` / `SESHPEEK_*` を除去し、HOME / XDG paths を owned temporary scope に限定する。
親環境に XDG profile registry の設定があっても実 registry を読まず、private `TMPDIR` の扱いは維持した。
最新の運用手順・保持方針は [INSTALL](INSTALL.ja.md) を参照する。

## P3 material・P4 local 移行の追加検証（2026-12-09）

正式名 `seshpeek`、version0.3.0、legacy `bsess` の local unit を検証した。
既存の P1 / P2 / P3 記録の旧名・version・commands・hash はそのまま残す。
本節の runtime / relink 結果は main session が実行・確認した結果の集約であり、docs 作業で再実行したとは扱わない。

### Canonical build と回帰

- Fresh `build-migration` の canonical target と legacy `--target bsess` の build が成功。
- Release は13 suites成功、29.74秒。ただしこの実行は installer の追加 fault-test 修正前の snapshot。
- ASan/UBSan は `-E installer` で12 suites成功、44.13秒。
  Installer agent が4件の SIGKILL / rollback tests を修正中のため除外した。
  この結果を最終 installer suite や全13 suitesの最終成功とは扱わない。
- Release と ASan/UBSan の各 binary で、専用 Firefox live、実 Google Chrome live、
  Chrome offline / isolated actual keyring の3 smokesずつがすべて成功。
- Branding と既存回帰 tests で正式名 / version、旧 entrypoint、環境変数の新名優先・旧名 fallback、
  machine schema / exit categories、同一 runtime と completion の互換範囲を回帰確認した。
  KWallet は synthetic API tests と実 Secret Service smoke を区別し、実 KWallet 認可 UI 成功を主張しない。

### 最終 static artifact と material

```text
Output:  /nix/store/9dhxnan1yzvapyd9b0n5b27dwzg9qz68-seshpeek-portable-static-x86_64-unknown-linux-musl-0.3.0
Binary:  bin/seshpeek
Size:    18292784 bytes
SHA256:  a41194536e615853eedd3059a06f8f358fc2ad2c6bda31567e714bd720e85b63
```

Source の最終 core はこの artifact の material に含む source bytes と対応する。
Parent が確認した最終 material は private `/tmp/opencode/sesh-final.goFaht/materials/`。
`export.log` は28 source components / 41 linker inputs、inventory の component notice entries は212件。
別途 GPL-3.0 / LGPL-3.0 texts を含め、notice directory の実 file 数は214件。
Application objects は12個。Corresponding source / patches / derivations / build recipes と、
static GNU ld2.46を含む relink bundle を export した。

`relink.log` で pristine archive と modified GLib archive の両 relink を確認し、
それぞれ14 synthetic CLI testsが成功した。Modified wrapper の symbol も検査した。
Supporting linker は本体とは別の GPL-3.0-or-later tool とし、対応 source / patches / recipes を含める。
同梱 linker による relink は Nix / compiler を要しないが、検証 script は Python3 / cc / ar / nm / objcopy を使う。
これは P3 technical material gate の成功であり、包括的な法的適合性・別 linker / 別 OS の成功を保証しない。

### 未完了の公開 gate

P4 local 移行回帰は通過したが、remote はまだ `Captain0hamu/browser-session-cli`。
`Captain0hamu/seshpeek` への remote 改名・push・release 公開を本節の成功に含めない。
P5 installer transaction の SIGKILL / rollback tests と最終全 suite は進行中。
公開 asset / checksum / installer の取得経路もまだ公開済みとはしない。

## P2 OS 境界・native target 追加検証（2026-12-09）

追加依頼の active goal（`GOAL.ja.md`、local-only）による検証。P1 の既存差分は維持した。
今回観測した host は Linux 6.18.60 / x86_64 / NixOS 26.11。
以下の過去の環境・kernel 記録を今回の観測として流用していない。
Toolchain / libraries は同じ pinned flake から GCC 16.2.0、CMake 4.5.0、Ninja 1.13.2、
SQLite 3.54.0、LZ4 1.10.0、Jansson 2.15.1、curl 8.23.0、OpenSSL 3.5.9、GIO 2.90.1。

### P2a: Linux adapter と temporary path

`src/process_linux.c` と `include/bsess_process.h` へ process identity / pidfd signal /
direct-child cleanup / subreaper / getrandom / pipe2 / binary 探索を移した。
`src/platform_posix.c` と `include/bsess_platform.h` へ stat timestamps / identity、RSS KiB、
self executable / Firefox registry roots、runtime の create / read-only policy を分離した。
現在は Linux のみを実装し、他 OS は configure 時に unsupported とする。

`XDG_RUNTIME_DIR` → `TMPDIR` → `/tmp` の明示された選択に統一した。
本体・completion・tests・manual checker から開発用 temporary directory の必須条件を取り除いた。
Completion は同じ policy の read-only mode を使い、不在でも directory を作らない。
Configured path の不正、unsafe permissions、symlink（末尾 slash 付きも含む）は黙って fallback しない。
既存 file generation の hash 入力・namespace / DB+WAL / source / unknown 契約は変更していない。

再現:

```bash
nix develop -c cmake -S . -B build-native -G Ninja -DCMAKE_BUILD_TYPE=Release
nix develop -c cmake --build build-native -j4
nix develop -c ctest --test-dir build-native --output-on-failure
nix develop -c cmake -S . -B build-asan -G Ninja -DBSESS_SANITIZE=ON -DCMAKE_BUILD_TYPE=Debug
nix develop -c cmake --build build-asan -j4
nix develop -c ctest --test-dir build-asan --output-on-failure
```

Release 21.61秒、ASan/UBSan 34.91秒:

```text
100% tests passed out of 9
```

Python test methods は122（P1 の115 + runtime6 + manual temp policy1）。
別に native process adapter harness 一つを実行した。

```text
process adapter: pipes/random/identity/pidfd/zombies/subreaper cleanup PASS
```

Native harness は mismatched start-time への SIGKILL を拒否し、正しい own child を pidfd で停止、
zombie を dead と判定、group を離れた adopted descendant を subreaper が回収することを検査した。
新規 runtime tests は TMPDIR、XDG 優先、0700 child、owned / sticky shared base、不正設定・
symlink・unsafe permissions の拒否、completion の非作成を合成 metadata だけで検査した。
Manual checker は引き続き opt-in で、実サイト・既存 user profile を今回実行していない。

同じ三つの実 browser smoke を Release / ASan・UBSan の両 binary で再実行した:

```bash
nix develop .#browsers -c python3 tests/smoke_live.py build-native/bsess --browser firefox
nix develop .#browsers -c python3 tests/smoke_live.py build-native/bsess --browser chrome
nix develop .#browsers -c python3 tests/smoke_chrome_offline.py build-native/bsess
# build-native を build-asan に置き換え、同じ3 commands を実行。
```

Firefox 161.0 / geckodriver 0.37.1、実 Google Chrome 158.0.8127.88。
Live scope/value/source parity、browser inference、Cookie lifetime / HttpOnly、persisted Firefox、
Chrome schema24/v11 + isolated actual Secret Service、fixture session reuse / revoke、
owned stop / temporary cleanup がすべて PASS。

P3 前の現状確認として `readelf -l -d build-native/bsess` を実行した。
Interpreter / RUNPATH はまだ Nix store を参照し、SQLite / LZ4 / Jansson / curl / OpenSSL /
GIO / GObject / GLib / libc の shared NEEDED がある。
P2a の成功を自己完結配布 executable 完成とは扱わない。

### P2b: Linux/Debian x86_64

P2 snapshot を pinned Debian linux/amd64 の native dependencies で build した。
実 browser は non-root、container-local `seccomp=unconfined` / shm-size1g を使用。
Default Docker seccomp 下で user namespace 操作が EPERM、緩和後は成功したことを先に確認した。
これは disposable container のみの設定で、host sandbox / NixOS は変更せず `--no-sandbox` も使っていない。
Base image は `debian@sha256:8aa5a7bf5a1955bddbe7d74fcdd0b91ab30e74362a8b73af672b0481b35b44a0`。
Image digest は base filesystem の pin であり、apt repository の全 package pin ではない。

再現 helper は browser download の SHA-256 を検証し、source を read-only mount、
container 内に copy して Release / ASan・UBSan を build する。

```bash
sh tools/test-debian.sh
```

Observed: GCC14.2.0-19、CMake3.31.6-2、glibc2.41-12+deb13u6、curl8.14.1-2+deb13u7（ws/wss probe成功）、
Firefox153.8.0esr、geckodriver0.37.1、実 GoogleChrome158.0.8127.88 / CDP1.3、
gnome-keyring48.0-1、D-Bus1.16.6-0+deb13u1。
Release24.40秒 / ASan32.62秒で9 suites成功、122 Python methods + native harness、skip0。
両 build で Firefox / Chrome live、Firefox persisted offline、Chrome v11/schema24 + 実 keyring、
fixture session restore/revoke、source不変、cleanup がすべて PASS。
Debian ELF interpreter は `/lib64/ld-linux-x86-64.so.2`、Nix paths / RPATH / unresolved libraries はなかった。
Dynamic Debian artifact の成功であり、別 kernel / CPU / standalone 配布の成功ではない。
Helper 実行中の編集と umask 下の helper read permissions による runner failures は修正し、最終 exit0を確認した。
記録: private `/tmp/opencode/bsess-debian.nT4XoH/logs/` の source hashes、package versions、全 test / smoke / ELF logs。

## P3 static candidate 追加検証（2026-12-09）

技術 candidate を build・検証したが、本体 license / 全 static notices / LGPL source・relink 材料が
未確定のため、配布 gate は未完了。新規 LICENSE や remote release は作成していない。

```bash
sh tools/build-portable.sh
```

Pinned flake の musl/static target、native C17 core と既存 library/API を維持した。
Default rules は CMake が `data/auth-patterns.json` から byte array を生成して内蔵。
移設した executable の隣に不正 rules file を置いても default は成功し、
明示 `--patterns` / `BSESS_PATTERNS` override は動作、不正・不在 override は拒否する新規 test を追加した。
この source の通常 Release / ASan・UBSan も9 suites成功（22.08秒 / 36.84秒、123 Python methods + native harness）。

```text
Size:    18216840 bytes
SHA256:  db9018a9830bc8a731ac2e7164516319ef972eafea08e4721f9323fb0d6366dc
ELF:     EXEC; no PT_INTERP, dynamic section, DT_NEEDED, RPATH or RUNPATH
Stack:   GNU_STACK RW, non-executable
Rebuild: identical bytes after clean-source and Git-visible staging builds
```

Host static candidate: binary-driven101 methods + synthetic checker guards11 =112成功、skip0。
`test_offline_extra.py` は別 native driver を compile するため、static candidate の method 数へは算入しない。
Python のみを加えた fresh Debian base で single binary + synthetic CLI harness の14 methods成功。
Browser用 Debian image では binary と synthetic tests だけを read-only mount、
`/nix/store` / `/src` がないことを前後で確認した。
Host / Debian の両方で Firefox、実 Chrome live、Chrome offline/keyring の各3 smokesが成功。
Browser / driver / keyring は external runtime のまま。既存 profile・実サイトは使っていない。
Dependency-origin store文字列は binary に残るが、上記の実行経路では storeなしで成功した。

初回 host Chrome launch の失敗も記録した。追加の controlled 8 trials では dynamic/static とも
219文字TMPDIRで失敗、40文字TMPDIRでは成功し、約240文字runtime path自体は成功した。
短い private TMPDIR で live/offline smoke を再実行して通過。Static固有の regression とは判定しない。
Chrome内部の failure mechanism / 最大許容長は未特定で、`DISTRIBUTION.ja.md`（local-only）に制約を記録した。

同 host、10,000 synthetic DB rows / 1,000一致、20 fresh processes:

| metric | static candidate |
|---|---:|
| Query warm median / p95 | 13.20 / 14.07 ms |
| Data-cache eviction要求 median / p95 | 14.72 / 15.85 ms |
| Warm CPU median | 11.10 ms |
| Warm peak RSS最大 | 27,384 KiB |
| `--help` startup、50回 median / p95 | 1.946 / 2.311 ms |

Eviction は advisory。別時点の dynamic baseline との差を speedup として主張しない。
再現 query: `python3 tests/benchmark.py CANDIDATE/bin/bsess --rows 10000 --rounds 20`。
Private evidence: `/tmp/opencode/bsess-static-runtime-hw7ofz17/REPORT.md` と各 synthetic logs。
最終通常 build の再回帰も Release21.78秒 / ASan34.67秒で9 suites成功。
全 local Markdown links74件の file/anchor 欠落0、C/header formatting、shell syntax、diff whitespace も通過した。

## P1 UX 追加検証（2026-12-09）

今回の source から再 build・再実行した記録。下記以外の過去の成功を今回の結果には転用していない。
開始時の `git status --short` は空。Installed `$HOME/.local/bin/firefox-local` の source、
`--help` / `session --help` だけを読み取り参照し、installation は変更していない。
通常の user profile / 実サイト / 明示手動 checker は今回実行していない。

### Build と synthetic regression

```bash
nix develop -c cmake -S . -B build-native -G Ninja -DCMAKE_BUILD_TYPE=Release
nix develop -c cmake --build build-native -j4
nix develop -c ctest --test-dir build-native --output-on-failure
nix develop -c cmake -S . -B build-asan -G Ninja -DBSESS_SANITIZE=ON -DCMAKE_BUILD_TYPE=Debug
nix develop -c cmake --build build-asan -j4
nix develop -c ctest --test-dir build-asan --output-on-failure
```

両 build が成功し、空一覧 cache の修正後も Release 21.37秒、ASan/UBSan 33.59秒で以下を観測した。

```text
100% tests passed out of 7
```

| suite | test methods |
|---|---:|
| CLI integration | 13 |
| UX（新規） | 18 |
| Bash/Zsh/Fish completion | 16 |
| Firefox offline extra | 11 |
| Live protocol / lifecycle（UX 3件追加） | 19 |
| Chrome offline / isolated key storage | 28 |
| Manual checker synthetic guards | 10 |
| 合計 | 115 |

UX tests は以下を実行した。Subtests は method 数へ別加算していない。

- `session` / `cookies` preset と旧 `extract` の envelope keys、scope と全 record の一致。
  新 preset と旧 flags の混在・target 不足・重複 URL・format 競合・未知 backend を値なしで拒否。
  Options の command 前後、positional URL / `--url`、`--json` を検査。
- Firefox 一意候補・一意 default、default 複数・default なしの複数候補、明示 profile 選択。
  Backend の旧 `bs_ff_profile` 契約は維持し、新入口だけ default resolver を使う。
- 正式 ID と短 ref、300秒期限・未来 timestamp・cache 不在・profile/context/snapshot mismatch、
  cache の0600/0700、symlink / unsafe permissions 拒否、cache に URL/title/path/値がないこと。
  空の context/profile 一覧でも cache を置換し、前の一覧の ref を拒否する回帰を追加。
- Exact Cookie name、同名の異なる path の保持、0件、unknown lifetime / expiry、未取得との区別。
- 実 PTY（32 columns）/ pipe、Unicode、長い URL、空 title、ESC / OSC / C1 / 改行の escape。
  TTY auto / 非空・空 `NO_COLOR` / `TERM=dumb` / explicit always・never。
  JSON / NDJSON / URL 一行出力 / 0600 output file は always でも ANSI-free。
- Picker の成功・profile→tab・非 TTY・q・空入力・EOF・無効番号、選択中の snapshot 変更を拒否。
  FIFO の Cookie DB によって、help / metadata / cancel が DB を開かないことを検査。
  Fake browser 起動 marker は全 UX tests で作成されなかった。
- Managed protocol fixture の tabs/urls は metadata method のみ、help/completion は接続なし。
  Session/cookies は従来の scoped Cookie protocol を使い、unknown 値を保持。

実 shell 確認（`nix develop` 内、skip なし）:

```text
GNU bash, version 5.3.20
zsh 5.9.2
fish, version 4.9.3
Ran 16 tests in 14.687s
OK
```

`tests/test_completion.py` は registry 候補のほか Bash readline / Zsh ZLE の実 TAB 挿入、
Fish の実 completion、新 commands / `--json` / `--pick` / `--name` / `--color` を検査した。
旧 tests の default format / timeout を helper が二重挿入していた箇所は、
override 指定時に default を付加しない形へ修正。相反する重複を黙って上書きする動作は採用しない。

### 専用 browser / keyring smoke

```bash
nix develop .#browsers -c python3 tests/smoke_live.py build-native/bsess --browser firefox
nix develop .#browsers -c python3 tests/smoke_live.py build-native/bsess --browser chrome
nix develop .#browsers -c python3 tests/smoke_chrome_offline.py build-native/bsess
nix develop .#browsers -c python3 tests/smoke_live.py build-asan/bsess --browser firefox
nix develop .#browsers -c python3 tests/smoke_live.py build-asan/bsess --browser chrome
nix develop .#browsers -c python3 tests/smoke_chrome_offline.py build-asan/bsess
```

Firefox 161.0 / geckodriver 0.37.1、実 Google Chrome 158.0.8127.88 / CDP 1.3。
Release と ASan/UBSan の両方で以下を観測した。

```text
Firefox live + persisted offline parity     PASS
Google Chrome live parity                  PASS
P1/legacy scope-values-source equality     PASS
Manifest browser inference / urls / name   PASS
Owned stop + temporary cleanup             PASS
Chrome offline schema24 / v11              PASS
Secret Service / authorized read           PASS
P1_legacy_scope_values_source              PASS
Fixture session reuse / revoke / cleanup   PASS
```

Chrome は protocol Cookie 列挙順が呼出し間で変わるため、smoke 比較を record 全 field の一致を
保った順序非依存比較に修正した（URL 一覧の順序保持 tests は別に維持）。
初回の順序依存 assertion は失敗し、修正後に再実行して通過した。
Fixture の persistent expiry も固定し、favicon 再取得で Max-Age 起点が変わらないようにした。
Cookie の値や失敗時の record はログに出していない。
Chrome offline は独立 D-Bus / HOME / keyring / temporary browser と loopback site の合成 session。
既存の fixture 再利用・未認証対照・revoke 後拒否・元 source 不変の checks も両 build で通過した。
これを本体の server validation 成功へ変更していない。

### P1 完了と残る境界

新しい最短入口は `bsess tabs` → `bsess urls` / `bsess session --tab REF` /
`bsess cookies --tab REF --name sessionid`。今回の target は Linux/NixOS x86_64 のみ。
P2 の別 OS/arch、P3 の自己完結 binary、P4 の改名、P5 の installer / release は未実装・未検証。
実 KWallet daemon の認可、外部サイト、別 browser build の互換性は今回の検証に含めない。
P1 の受入 gate で停止し、後続段階は `ROADMAP.ja.md`（local-only）の別 goal とする。
変更文書の local Markdown links は60件を検査し、参照 file / anchor の欠落は0件。
変更した C source / header の `clang-format --dry-run --Werror` と `git diff --check` も通過した。

## Baseline 環境（P1 と同じ pinned flake）

- Linux 6.18.65 / x86_64 / NixOS。
- Nixpkgs: `e713fda5ec9fad59317d86214b1ee646a11896ea` (`flake.lock`)。
- GCC 16.2.0、CMake 4.5.0、Ninja 1.13.2。
- SQLite 3.54.0、liblz4 1.10.0、Jansson 2.15.1。
- libcurl 8.23.0、OpenSSL 3.5.9。
- GIO/GLib 2.90.1。追加の normal session-bus API client に使用。
- gnome-keyring-daemon 50.0（実 Chrome offline smoke の隔離 service）。
- libcurl は Nixpkgs の `websocketSupport = true` override を使用。
  標準 build には ws/wss protocol がなかったことを確認した。
- Firefox 161.0、geckodriver 0.37.1。
- Google Chrome 158.0.8127.88、CDP protocol 1.3。

## Build / tests

```bash
nix develop
cmake -S . -B build-native -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-native -j4
ctest --test-dir build-native -V
cmake -S . -B build-asan -G Ninja -DBSESS_SANITIZE=ON -DCMAKE_BUILD_TYPE=Debug
cmake --build build-asan -j4
ctest --test-dir build-asan -V
```

Release と ASan/UBSan の両方で以下が成功。

| suite | test methods |
|---|---:|
| CLI integration | 13 |
| Bash/Zsh/Fish completion | 16 |
| Firefox offline extra | 11 |
| Live protocol / lifecycle | 16 |
| Chrome offline / isolated key storage | 28 |
| Manual checker consent / scope / redaction guards（合成・mock のみ） | 10 |
| 合計 | 94 |

観測した CTest 結果:

```text
100% tests passed, 0 tests failed out of 6
```

実サイト checker の合成 guard tests 追加後、Release 20.00 s、ASan/UBSan 29.62 s を観測した。
Subtests は上記 method 数に別加算していない。

主な coverage:

- 候補抽出と全 Cookie、scope 欠落、相反する flags、短縮形、JSON/NDJSON。
- Cookie domain/path/Secure/expiry/container、同名 Cookie と chunk gap。
- Stale tab generation、history index、壊れた LZ4/JSON、未知 schema。
- Exclusive WAL、hot journal、private copy、元 DB の保持、signal cleanup。
- 安全な新規出力、redaction、symlink、Cookie を読まない metadata completion。
- Bash/Zsh の実際の TAB 挿入、Fish completion、
  quoting/Unicode/`--flag=value`/`--`/コロンを含む tab ID。
- Partial HTTP/WS、48 KiB 以上の payload、fragmented text、
  ping/events、timeout/SIGINT、異常な protocol result。
- 不正な WebSocket Accept の拒否。Client nonce を管理し、
  RFC6455 の SHA-1/Base64 と Upgrade/Connection/status を検証する。
- Browser/profile/manifest/process identity の不一致を拒否。
- 起動結果の出力に失敗した場合の停止・cleanup。
- Chrome offline の schema probe で元 profile に SHM を作らないこと。
- 独立 D-Bus 上の合成 Secret Service / KWallet6 API、通常の caller identity、
  locked/denied/missing/ambiguous、総期限、異常 reply、鍵の後始末。
- `v11` の復号、host digest、padding、切断、未知 prefix、平文混在の拒否を個別確認。
  不正 framing / 未対応 cipher / scope 内0件では鍵を読まない。
- Schema 10 の現行列による合成入力、23 の digest なし、24 の digest あり、
  v9 旧 boolean 列名の拒否、異常・重複 `meta.version`。
  Schema 10..23 のすべての旧 browser を実機検証したものではない。
- 小さい view DB からの巨大結果の拒否、再帰 query の期限・SIGINT と private copy cleanup。

## 実 browser smoke

```bash
nix develop .#browsers
python3 tests/smoke_live.py build-native/bsess --browser firefox
python3 tests/smoke_live.py build-native/bsess --browser chrome
```

両方で以下を観測:

```text
managed launch                 PASS
live tab / browser version     PASS
session-only + HttpOnly Cookie PASS
persistent Cookie              PASS
fetch / all distinction        PASS
redaction / doctor             PASS
owned stop + temporary cleanup PASS
```

Loopback HTTP fixture が発行した synthetic Cookie だけを使用。
通常の user profile や外部サイトのログイン状態は使用していない。

Firefox 161.0 の実 managed profile に保存された persistent Cookie を、
offline backend からも取得できた。観測値:

```text
moz_cookies schema_version = 17
access_path = private-copy
copied_bytes = 163920
database_bytes = 98304
recorded profile version = 161.0_20261118180411/20261118180411
```

Firefox の live 取得は BiDi の domain/path exact filters を先に送信し、
partition 全体の秘密値を取得してから絞る方式にはしていない。
深い URL の exact filter 組み合わせは最大256で制限し、
超過時に scope を広げる fallback はしない。

Offline tabs の LZ4/JSON/history/generation は synthetic fixtures で検証。
Live tab の取得は実 Firefox/Chrome で検証。
外部サイトの認証成立や操作成功を検証したという意味ではない。

## Chrome offline / normal OS key storage

```bash
nix develop .#browsers -c python3 tests/smoke_chrome_offline.py build-native/bsess
```

実 Google Chrome 158.0.8127.88 と実 gnome-keyring を、独立 D-Bus・HOME・XDG・
専用 profile で実行。ブラウザが通常の Secret Service 経路で保存した合成 Cookie を使用し、
schema 24 / `v11` の offline 復号と値の一致を観測した。
`source.key_store.authorization_verified=true` を確認。
Doctor の metadata probe について、`dbus-monitor --profile` の header-only 観測で
secret read が発生しないことを確認した。秘密値・鍵・暗号文はログに出力しない。
Browser / keyring の停止と temporary directory cleanup も確認した。
同じ smoke を Release と ASan/UBSan の両 binary で実行し、以下の session 再利用検証を含め成功した。

Source 照合と API・形式・再現方法は [Chrome offline](CHROME_OFFLINE.ja.md) に記録。
KWallet5/6 は API 実装を持つが、実 KWallet daemon の認可 UI・鍵取得は未検証。
合成 API の成功を実 desktop の認可成功とは扱わない。

### 追加依頼: 抽出 Cookie／session ID の再利用

同じ smoke に server-side session registry を持つ local fixture を追加し、
runtime に生成した session ID を `auth_token` Cookie に保存した。
Cookie 名の分類ではなく、fixture server の受理と state counter を確認した。

| 検査 | 観測 |
|---|---|
| 別の空 profile の identity / POST | 401 / counter 0 |
| Offline 抽出 Cookie の test-only CDP import | 属性・値の一致 |
| 元 browser 停止・元 temporary profile 削除後の再訪 | identity 200 / synthetic account |
| 復元先から認証必須 POST | 200 / counter 1 |
| Logout で server session 失効後の同 Cookie replay | identity・POST とも401 / counter 1のまま |
| 元の Cookie records / 両 instance manifest / native validation metadata | 変更なし |
| 復元先 browser・keyring・一時領域 cleanup | PASS |

別 process・別 profile・別 debugging connection を使用し、元 profile のコピーは行わない。
復元前の未認証と失効後の拒否も必須とし、Cookie があるだけでログイン済みとは判定しない。
この成功は fixture に限定した観測。本体の `validation=not-tested; candidates only` と
live capability `server_validation=false` は変更しない。
任意の外部サイト、MFA・端末 binding、CSRF 要件の成立を保証するものではない。

## 明示許可による実サイト手動確認

ユーザーから「この local の Firefox の既存 tab の session を使用してよい」と
明示許可を受け、GitHub の認証必須ページ `/settings/profile` を対象に選択した。
既存 Firefox から native `bsess` の URL-scoped offline backend で Cookie を読み、
値をメモリ内だけで再利用して、同一 HTTPS origin への読み取り GET を比較した。
Redirect は自動追従せず、他 origin へ Cookie header を送らない。

| 検査 | 観測 |
|---|---|
| Cookie なし | HTTP 302、login への redirect、server identity なし |
| 抽出 Cookie の再利用 | HTTP 200、login redirect なし、応答内の server identity あり |

単なる公開ページの200や Cookie 名の一致ではなく、
未認証の対照と認証必須ページの server response を比較した。
Account identity の実値、Cookie/token、profile path、HTML は出力・保存しない。
既存 tab の navigation、既存 profile への書込み、logout・session 失効、
投稿・購入・設定変更は行っていない。
この結果は当該サイト・当該時点の読み取り操作に限る。
元 session の失効試験や、任意の実サイトの POST / CSRF 成功の証拠ではない。
Native CLI のすべての抽出結果を server 検証済みへ変更するものでもない。

同じ実サイトで、別の空の managed Firefox への Cookie import によるログイン復元も確認した。
テスト用 checker のみが通常の WebDriver API を使用し、本体に Cookie 注入機能は追加していない。

```bash
nix develop -c bash -c '
  export BSESS_GECKODRIVER_BINARY="$(command -v geckodriver)"
  python3 tests/check_real_firefox.py build-native/bsess \
    --allow-real-profile --temporary-session-lifetime --context 0
'
```

この checker は既存 profile を読むため、CI / CTest からは実行しない。
`--help` と明示許可なしの呼出しは profile・browser・network にアクセスしない。
Source の GitHub tab が通常 container にあることを確認し、他 container・partition を混ぜない。
Cookie・account identity・応答 HTML・profile path は出力しない。

| 別 Firefox での実サイト検査 | 観測 |
|---|---|
| Firefox / geckodriver | 161.0 / 0.37.1 |
| 空 profile の認証必須 GET | login へ redirect 後200、server identity なし＝未認証 |
| Cookie import 後の同 GET | `/settings/profile` で200、server identity あり＝認証成立 |
| 元 profile を launch したか | いいえ |
| 専用 browser の停止・一時 profile / directory 削除 | PASS |

**制限:** Source の schema 17 には `isSession` 列がなく、lifetime は unknown。
明示した `--temporary-session-lifetime` により、復元先の disposable profile でのみ
unknown 項目の expiry を省略し session Cookie として再利用した。
元 Cookie が session-only / persistent のどちらかは推測せず、
完全な lifetime / TTL の復元は成功条件に含めていない。
既知の domain・path・host-only・Secure・HttpOnly・SameSite・非 partitioned context は検査する。
元 session の logout / revoke は行わず、実サイトの認証必須読み取り GET だけを確認した。

## Nix package / install

```bash
nix build
./result/bin/bsess --version
find -L result/share -maxdepth 4 -type f
nix develop -c python3 tests/test_chrome_offline.py result/bin/bsess
nix develop .#browsers -c python3 tests/smoke_chrome_offline.py result/bin/bsess
```

`bsess 0.2.0` と、rule DB および Bash/Zsh/Fish completion の配置を確認。
Package は Firefox/geckodriver の既定 binary path を wrapper で与える。
Chrome package は `.#chrome-session` または `.#browsers` を選んだ場合に利用する。
System configuration や permanent user package profile は変更しない。

## 性能

### 0.2.0 の再測定

2026-12-09、同じ local host の Release binary、合成 Firefox DB 10,000 rows、
URL 一致1,000 rows、20回の fresh-process 実行で再測定した。

| metric | native 0.2.0 |
|---|---:|
| Warm median | 20.74 ms |
| Warm p95 | 24.20 ms |
| Data-cache eviction を要求した median | 19.71 ms |
| CPU median | 18.25 ms |
| Warm peak RSS 最大 | 27,328 KiB |

通常 read の fixture に限る。Chrome key storage、private-copy、別端末の速度ではない。
今回は Python reference との同時比較を実施していない。
以下の baseline との差を GIO だけに帰属させたり、cold の方が速いと一般化したりしない。
並行作業中の同 host 上の測定であり、負荷や cache の影響も含む。

### 0.1.0 baseline

以下は GIO 依存追加前の計測記録で、0.2.0 の speedup を表すものではない。

```bash
python3 tests/benchmark.py build-native/bsess --rows 10000 --rounds 20
```

別途、既存のローカル Python reference がある環境では:

```bash
python3 tests/benchmark.py build-native/bsess --rows 10000 --rounds 20 \
  --python-reference "$HOME/.local/bin/firefox-local"
```

DB 10,000 rows、対象 URL に一致する1,000 rows、20回の fresh-process 実行。
Reference はこの repo に同梱していないため、比較の再現には同じ reference が必要。

| metric | native C | local Python reference |
|---|---:|---:|
| Warm median | 16.76 ms | 78.44 ms |
| Warm p95 | 20.41 ms | 83.83 ms |
| Data-cache eviction を要求した median | 18.79 ms | 78.96 ms |
| CPU median | 14.29 ms | 76.30 ms |
| Warm peak RSS 最大 | 27,224 KiB | 32,668 KiB |

この条件で reference/native の median 比は約4.68。
同じ source records だが出力 envelope は異なり、
reference は常にコピー、native は可能なら direct read。
**この比を C 言語だけの効果や任意の実サイトの性能として主張しない。**

計測で不要な分類と二重の URL parse を特定し、
`-ac` で session 分類を省略、scope URL を一度だけ parse、
重複名検出を hash lookup に変更した。
改善前の同じ fixture の native median は36.00 msだった。

Cold-data 計測は `fsync` 後に `POSIX_FADV_DONTNEED` を要求したもの。
Kernel への advisory であり、machine cold boot や全 library cache の消去ではない。
`wait4` の CPU/RSS/IO counters と stage timing を別々に出力する。
IO counters は stdout の synthetic 出力も含み、物理 device byte 数とは区別する。
Firefox copy の bytes は native source metadata に別途記録する。

## 未対応・未検証

- Chrome offline は plaintext field / `v11`、schema 10..24 に限定。
  Portal / `v10` / basic / 空鍵 fallback、locked store の自動 unlock はない。
  Doctor の schema probe は WAL/rollback 状態では defer するが、
  抽出は private DB+WAL snapshot を使用する。
- Managed instance 以外への live attach、persistent managed profile、
  authenticated request、token refresh、任意の DOM/header 取得、
  tab の navigate/close、Cookie 注入は提供していない。
  localStorage / IndexedDB は live `storage` と offline reader の範囲で取得するが、任意 DOM 値の収集ではない。
- SameSite/partition の一般的な request eligibility、任意の server session validity、
  外部サイト固有の必須 credential の一般的な組み合わせは未検証。
  上記の実サイト手動確認は GitHub の読み取り GET の限定的な成功記録である。
- Debugging の loopback TCP は user 単位の認証境界ではない。
  Shared host では別途 network/process isolation が必要。
- Stable stat と quick_check は atomic/latest snapshot の証明ではない。
- SIGKILL、kernel crash、filesystem error 等の後始末は完全には保証しない。
- CI workflow は同梱したが、ローカル成功を GitHub Actions 成功と同一視しない。

## v0.6.2 機能 QA と修正（2026-12-22）

- 対象: main `e7ab885` の `seshpeek 0.6.2` / `seshui`。Linux/NixOS x86_64、合成 Firefox fixture、隔離 HOME/XDG/TMPDIR、PTY。
- 発見・修正:
  - TUI の status 色判定が文字列部分一致だったため、正常な URL 入力案内が赤、`Selected Cookie database is missing` などの error が緑になっていた。`bs_tui_status_kind` を追加し、TUI の各 status 呼び出しで ready / busy / warn / error を明示。
  - TUI の JSON 結果を横スクロールすると、切り出し後の文字列を先頭から再解釈して URL/title の色が崩れていた。`json_text()` が行全体の字句位置を保ったまま表示範囲だけを描画するよう修正。
  - help の警告色説明が実際の色（黄 221）と不一致だったため `warning yellow` に修正。
  - URL editor を開く／キャンセルすると選択中タブが先頭へ戻る問題を修正（`tab_selected` を保持・復元）。
  - 見つからない `--tab` を黙って先頭選択にしていたため、TUI に warning status を表示。
  - タブ 0 件で Result 画面へ進むのを防ぎ、`e`/`s`/`c` は選択対象がないことを案内。
  - 再読込失敗時に Result の redacted 状態・表示が残る問題を修正。busy 中の Result に `Loading result...` を表示し、失敗時は `clear_result()`。
  - `--redact` ロック時の案内、Result からの戻り先案内を実状態に合わせた。
  - 端末拡大時に Result scroll が範囲外へ残る問題を修正（draw 時に clamp）。help に `help_scroll` を追加し、最小サイズでも j/k・PageUp/PageDown で全行を参照可能に。
  - `help storage/passwords/sessions/artifacts` の `Target` 行と option 一覧から、そのコマンドで使えない `--pick` / `--tab` / `--browser` / `--profile` 等の案内を整理。
  - `validate_segment_usage()` で `doctor` の `--browser`、`storage`/`passwords` の URL、offline `storage --tab` を事前検証し、複数コマンドの後段 usage error でも前段が実行・出力ファイル作成されないよう修正。
  - 複数コマンドの `help` に `--json` / `--format ndjson` を併記した場合を usage error にし、NDJSON/JSON への平文 help 混入を防止。
  - `sessions` / `storage` / `passwords` の Firefox 曖昧 profile で暗黙 picker を起動していたのを、`--profile` を案内する error に修正。
  - `--diff` の結果を human renderer（summary / `--details`）に表示。新 extraction commands でも `--diff` を許可し、`validate_segment_usage` と実行時 validation の不整合を解消。
- 追加回帰: `tests/test_tui_render.c`（status kind、help scroll、横スクロール色）、`tests/test_tui.cpp`（status 色、help scroll、resize clamp、`--tab` missing、URL cancel 選択保持）、`tests/test_ux.cpp`（複数コマンド事前検証、help と machine format、曖昧 profile、diff 表示、redaction）。
- ローカル実測:
  - Release CTest 33/33 PASS（78.42秒）、ASan/UBSan CTest 33/33 PASS（79.62秒）。
  - 合成 TUI demo 再録画（`test_demo.py` 実 PTY/GIF 含む 11 tests PASS）。
- 公開 v0.6.2 release asset は修正前 main `613872d` のまま。本修正は v0.6.3 として release する。

## Release 0.6.3 prep（TUI QA 修正 follow-up、2026-12-22）

- 対象: main `6afe138` ベースの release 差分、verification `7473b0ad65a6c8361963fd35083b76af05a262e4`。
- `release.json` / `include/bsess_brand.h` を `0.6.3`。README / BUILDING / INSTALL /
  DARWIN_EXPERIMENTAL / demo metadata を更新。
- ローカル実測（Linux/NixOS x86_64）:
  - Release CTest 33/33 PASS（78.41秒）、ASan/UBSan CTest 33/33 PASS（77.39秒）。
  - `test_demo.py` 実 PTY/GIF 11 tests PASS。合成 TUI/CLI demo を `seshpeek 0.6.3` で再録画。
- 固定 pair: main `c704590d46db537e85e37e656d58c9de95bd089c`、verification
  `7473b0ad65a6c8361963fd35083b76af05a262e4`。annotated tag `v0.6.3` を push。
- CI: main `c704590d` の workflow_dispatch `51079789614` は identity / native / portable /
  darwin arm64・x86_64 / portability 6 構成の全 10 verification jobs success（darwin arm64 は runner 待ちの後 success）。
  tag `v0.6.3` の workflow_dispatch `51084907941`（`publish=true` / `latest=true`）は verify 全 job と
  `publish / publish` が success（darwin arm64 の rerun 後）。
- 公開: GitHub Release `v0.6.3`（10 assets、draft=false、prerelease=false、latest）。
  公開 asset を `gh release download` し、`SHA256SUMS` 9 entries 全件 OK、`PROVENANCE.txt` の source/verification SHA
  一致、公開 binary `--version` が `seshpeek 0.6.3`、source archive に `tests/test_tui.cpp` /
  `tests/test_tui_render.c` / `tests/test_ux.cpp` / `src/tui_render.c` と `release.json` 0.6.3 を確認。
  `install.sh --artifact-dir` で `/tmp/opencode/release063-install` へ install し、
  `seshpeek` / `bsess` / `seshui` の `--version` が `seshpeek 0.6.3` を返すことを確認。
- 未検証範囲は 0.6.2 と同じ: macOS native build / 実 macOS Chrome v10 / Keychain、
  実 KWallet5/6 daemon 経路、Windows/DPAPI、実資格情報による認証成立。macOS の CI は
  synthetic offline tests のみで、実 Chrome / Keychain の native 検証ではない。

## TUI Cookie 折りたたみ表示（2026-12-24）

- 対象: Linux/NixOS x86_64、native C17、合成 Firefox fixture / PTY。
- `seshui` の Cookies 結果を Cookie ごとに1行の折りたたみ表示に変更。既定は
  `{ "name": ..., "domain": ..., "path": ... }` の要約のみとし、`j` / `k`（矢印）で選択 Cookie を移動、
  `l` / `Right` / `Enter` で選択中の Cookie の `{ ... }` 内容だけを展開／折りたたみする。
  展開中に別 Cookie へ移動すると折りたたみ、`v` の reveal / redact 後も折りたたみ状態に戻す。
- 実装: `src/tui.c` に structured result の選択・展開状態を追加、`src/tui_render.c` に
  Cookie 結果専用の行生成・計測・描画を追加。JSON の既存 result envelope と redaction / color /
  horizontal scroll / resize clamp / help を維持。
- 回帰: `tests/test_tui_render.c`（折りたたみ・展開・選択・色・横スクロール・エスケープ）、
  `tests/test_tui.cpp`（PTY で Cookies 折りたたみ、移動、展開、再折りたたみ、reveal/redact、既存 cookie 回帰）。
- ローカル実測（Linux/NixOS x86_64）:
  - Release CTest 33/33 PASS（78.51秒）、ASan/UBSan CTest 33/33 PASS（78.35秒）。
  - `test_demo.py` 実 PTY/GIF 11 tests PASS。合成 TUI/CLI demo を `seshpeek 0.6.4` で再録画。
  - 未検証範囲は既存の macOS native / 実 Chrome / Keychain / 実 KWallet / Windows / 実認証と同じ。
- 固定 pair と CI / publish / asset 検証結果は次節へ追記する。

## Release 0.6.4（TUI Cookie 折りたたみ、2026-12-24）

- 固定 pair: main `53797ec63ba3f27ef9ad85cb882131c3d9af1e82`、verification
  `7473b0ad65a6c8361963fd35083b76af05a262e4`。annotated tag `v0.6.4` を push。
- 変更: `seshui` の Cookies 結果を Cookie ごとの折りたたみ表示にし、`l` / `Right` / `Enter` で
  選択中 Cookie の `{ ... }` 内容だけを展開／折りたたみ。`j` / `k` で選択移動、展開中の移動で折りたたみ。
  redaction / reveal、semantic color、horizontal scroll、resize clamp、help を維持。
  `help tui`、README、`assets/demo` の TUI/CLI 録画と metadata を 0.6.4 で更新。
- ローカル実測（Linux/NixOS x86_64）:
  - Release CTest 33/33 PASS（78.51秒）、ASan/UBSan CTest 33/33 PASS（78.35秒）。
  - `test_demo.py` 実 PTY/GIF 11 tests PASS。合成 TUI/CLI demo を `seshpeek 0.6.4` で再録画。
- CI: main `53797ec` の push run `51400700588` は identity / native / portable /
  darwin arm64・x86_64 / portability 6 構成の全 verification jobs success（run attempt 5）。
  初回〜途中の attempt は hosted `macos-15` arm64 runner の容量不足で、step 未実行のまま約15分 queued →
  GitHub 側にキャンセルされた。GitHub annotation は
  `The job was not acquired by Runner of type hosted even after multiple attempts` /
  `Due to capacity constraints, jobs targeting macOS arm64 runners may experience longer queue times.`。
  arm64 が runner を取得できた attempt では他 job とも success。
- tag `v0.6.4` の workflow_dispatch `51413988737`（`publish=true` / `latest=true`）は verify 全 job と
  `publish / publish` が success（run attempt 3。初回・2回目も同じ macOS arm64 queue でキャンセル）。
- 公開: GitHub Release `v0.6.4`（10 assets、draft=false、prerelease=false、latest）。
  公開 asset を `gh release download` し、`SHA256SUMS` 9 entries 全件 OK、`PROVENANCE.txt` の source/verification SHA
  一致、公開 binary `--version` が `seshpeek 0.6.4`、`help tui` に Cookie 折りたたみ案内を確認。
  source archive に `src/tui_render.c` / `tests/test_tui.cpp` / `tests/test_tui_render.c` /
  `tests/test_ux.cpp` と `release.json` 0.6.4 を確認。
  `install.sh --artifact-dir` で `/tmp/opencode/release064-install` へ install し、
  `seshpeek` / `bsess` / `seshui` の `--version` が `seshpeek 0.6.4` を返すことを確認。
- 未検証範囲は 0.6.2 / 0.6.3 と同じ: macOS native build / 実 macOS Chrome v10 / Keychain、
  実 KWallet5/6 daemon 経路、Windows/DPAPI、実資格情報による認証成立。macOS の CI は
  synthetic offline tests のみで、実 Chrome / Keychain の native 検証ではない。


## PR #7 / #8 macOS 実機検証と NSS 自動検出修正（2026-12-28）

- 対象: 外部 contributor `@riozee` の PR #7（docs）と PR #8（`src/passwords.c`）。Linux 側の確認はこの環境で実施し、macOS 実機確認は issue #4 / PR の報告を出典として分離する。
- PR #7: macOS 27.2.1 (`arm64`) 実機で native build・CTest 18/18・`seshui` TUI・合成 Firefox offline（`cookies` / `storage` / `passwords` NSS SDR）を確認した報告と、隔離合成 Chrome 159.0.8154.113 の Keychain read-only 取得 PASS / `v11` 復号 FAIL を `BUILDING.md` / `docs/DARWIN_EXPERIMENTAL.ja.md` に記録。NSS の `SESHPEEK_NSS_LIBRARY` 補足は PR #8 の自動検出に合わせて更新。
- PR #8: `src/passwords.c` で macOS の Homebrew `nss`（`/opt/homebrew/opt/nss` / `/usr/local/opt/nss` 等）と `/Applications/Firefox.app/Contents/MacOS/libnss3.dylib` を候補に追加。`Firefox.app` 同梱では同階層 `libmozglue.dylib` を `RTLD_GLOBAL` で先読み。PR 報告では環境変数なしの Homebrew `nss` 自動検出と、`SESHPEEK_NSS_LIBRARY=/Applications/Firefox.app/Contents/MacOS/libnss3.dylib`（`DYLD_LIBRARY_PATH` なし）の NSS SDR 復号 PASS を確認。
- レビュー: 両 PR を確認・Approve。PR #7 の CI は全 11 必須 check PASS、PR #8 は GitHub hosted `macos-15` arm64 runner の容量待ちで初回キャンセル後に再実行し、attempt 3 で全 check PASS。PR #7 は merge commit `c37bd0f`、PR #8 は merge commit `14b04e3` で main にマージ。
- 注: macOS 実機の実測値・Chrome v11 未対応は contributor 報告に基づく。実 Chrome 159 の `v11` 復号、macOS x86_64 実機、Chrome offline の実用化は未完了（issue #4 継続）。

## Release 0.6.5 prep（macOS NSS 自動検出修正、2026-12-28）

- 対象: main `14b04e3` ベースの release 差分、verification `7473b0ad65a6c8361963fd35083b76af05a262e4`。
- `release.json` / `include/bsess_brand.h` を `0.6.5`。BUILDING / INSTALL /
  DARWIN_EXPERIMENTAL / demo metadata を更新。
- ローカル実測（Linux/NixOS x86_64）:
  - Release CTest 33/33 PASS（80.83秒）、ASan/UBSan CTest 33/33 PASS（80.88秒）。
  - `test_demo.py` 実 PTY/GIF 11 tests PASS（2.56秒）。合成 TUI/CLI demo を `seshpeek 0.6.5` で再録画。
- 以降の CI / publish / asset 検証結果は Release 0.6.5 節へ追記する。


## Release 0.6.5（macOS NSS 自動検出修正・実機検証記録、2026-12-28）

- 固定 pair: main `112c7815f574d03c69b007161227bb2769c7994a`、verification
  `7473b0ad65a6c8361963fd35083b76af05a262e4`。annotated tag `v0.6.5` を push。
- 変更:
  - PR #8 `src/passwords.c`: macOS で Homebrew `nss` の keg-only path と
    `/Applications/Firefox.app/Contents/MacOS/libnss3.dylib` を自動検出し、同階層の
    `libmozglue.dylib` を先読み。既存の `SESHPEEK_NSS_LIBRARY` / `FIREFOX_BINARY` 経路は維持。
  - PR #7: macOS 27.2.1 arm64 実機での native build・CTest 18/18・`seshui` TUI・合成 Firefox offline、
    隔離合成 Chrome 159 の Keychain read-only 取得 / `v11` 未対応を docs に記録。
    NSS の説明は自動検出に合わせて更新。
- CI: main `112c781` の push run `52299927622` は identity / native / portable /
  darwin arm64・x86_64 / portability 6 構成の全 verification jobs success（attempt 1）。
- tag `v0.6.5` の workflow_dispatch `52301618719`（`publish=true` / `latest=true`）は verify 全 job と
  `publish / publish` が success（run attempt 2。初回は hosted `macos-15` arm64 runner の容量待ちで
  キャンセル、再実行で success）。
- 公開: GitHub Release `v0.6.5`（10 assets、draft=false、prerelease=false、latest）。
  公開 asset を `gh release download` し、`SHA256SUMS` 9 entries 全件 OK、`PROVENANCE.txt` の source/verification SHA
  一致、公開 binary `--version` が `seshpeek 0.6.5`、`help tui` に Cookie 折りたたみ案内を確認。
  source archive に `src/passwords.c` / `src/tui_render.c` / `tests/test_tui.cpp` と
  `release.json` 0.6.5 を確認。
  `install.sh --artifact-dir` で `/tmp/opencode/release065-install` へ install し、
  `seshpeek` / `bsess` / `seshui` の `--version` が `seshpeek 0.6.5` を返すことを確認。
- 未検証範囲: macOS x86_64 実機、Chrome `v11` 復号、実 KWallet5/6 daemon 経路、Windows / DPAPI、
  実資格情報による認証成立。macOS arm64 の実測は contributor 報告（issue #4 / PR #7 / #8）に基づく。


## main 追加機能（TUI copy / Playwright export / audit / MCP、2026-12-28）

- `seshui` Cookie 結果の選択中レコードを `y` で curl コマンドとして OSC 52 クリップボードへコピー（redaction 状態を維持、`--redact` ロック時は redacted のみ、クリップボード非対応端末では利用不可）。
- `--format playwright`: Playwright `storageState`（`cookies` / `origins`、session expiry `-1`、既知の SameSite のみ `Strict`/`Lax`/`None` に変換）。
- `audit`: selected cookie の静的衛生検査（`samesite-none-without-secure` / `persistent-without-expires` / `broad-domain` / `long-lived` / `chunk-gap`）、値非出力、text / JSON / NDJSON。
- `mcp`: stdio JSON-RPC 2.0 のローカル MCP サーバ。`cookies_for`（既定 `[redacted]`、明示 `reveal` は `--redact` でロック）と `tabs`（URL/title を除く metadata のみ）。stdout は protocol のみ、network listener / browser launch なし。
- ソース: `src/audit.c` / `include/bsess_audit.h` / `src/mcp.c` / `include/bsess_mcp.h` を追加、`src/export.c` / `src/tui.c` / `src/tui_render.c` / `src/main.c` / `src/render.c` / `src/completion.c` / `src/diff.c` を更新。合成 fixture のみでテスト。
- ローカル実測（Linux/NixOS x86_64）:
  - Release CTest 35/35 PASS（72.53秒）、ASan/UBSan CTest 35/35 PASS（75.21秒）。
  - `audit` と `mcp` の回帰を `tests/test_audit.cpp` / `tests/test_mcp.cpp` に追加、Playwright は `tests/test_cli.cpp`、TUI copy は `tests/test_tui.cpp` / `tests/test_tui_render.c` に追加。
- 未検証範囲: 実 browser の新 format 受け入れ、OS 実機での MCP クライアント接続、実 credential を使った認証成立。機能は main に追加済みで、v0.6.5 release asset には含まれない。


## Release 0.6.6 prep（TUI copy / Playwright / audit / MCP、2026-12-28）

- 対象: main `61136b4` ベースの release 差分、verification `7473b0ad65a6c8361963fd35083b76af05a262e4`。
- `release.json` / `include/bsess_brand.h` を `0.6.6`。BUILDING / INSTALL / DARWIN_EXPERIMENTAL / demo metadata を更新。
- 0.6.5 以降の main 追加分: Playwright `storageState` 出力、`audit` 静的衛生検査、`seshpeek mcp` stdio MCP サーバ、
  `seshui` Cookie の OSC 52 curl コピー、README ライセンス要約・macOS 検証状態更新。
- ローカル実測（Linux/NixOS x86_64）: Release CTest 35/35 PASS（75.07秒）、ASan/UBSan CTest 35/35 PASS（75.09秒）。
  合成 TUI/CLI demo を `seshpeek 0.6.6` で再録画し、`test_demo.py` 実 PTY/GIF 11 tests PASS。
- 以降の CI / publish / asset 検証結果は Release 0.6.6 節へ追記する。


## Release 0.6.6（TUI copy / Playwright / audit / MCP、2026-12-29）

- 固定 pair: main `6a5960e4764832501f2481e684f6cb51471d3bbb`、verification
  `7473b0ad65a6c8361963fd35083b76af05a262e4`。annotated tag `v0.6.6` を push。
- 変更:
  - `seshui` Cookie 結果の選択中レコードを `y` で curl コマンドとして OSC 52 クリップボードへコピー
    （redaction 状態を維持、`--redact` ロック時は redacted のみ、クリップボード非対応端末では利用不可）。
  - `--format playwright`: Playwright `storageState`（`cookies` / `origins`、session expiry `-1`、
    既知の SameSite のみ `Strict`/`Lax`/`None` に変換）。
  - `audit`: selected cookie の静的衛生検査（`samesite-none-without-secure` /
    `persistent-without-expires` / `broad-domain` / `long-lived` / `chunk-gap`）、値非出力、text / JSON / NDJSON。
  - `mcp`: stdio JSON-RPC 2.0 のローカル MCP サーバ。`cookies_for`（既定 `[redacted]`、明示 `reveal` は
    `--redact` でロック）と `tabs`（URL/title を除く metadata のみ）。stdout は protocol のみ、
    network listener / browser launch なし。
  - `3909a3e`: `seshui` の OSC 52 コピー出力を status 再描画より前に移動し、実 terminal テストが旧 frame の
    途中でクリップボードシーケンスを読む競合を解消（macOS CI で検出）。
  - `6a5960e`: `tests/test_ux.cpp` の cache mutation test で replacement を lambda が参照中に
    `json_decref` していた use-after-free を、`Json` 所有コピーの保持に修正（Alpine portability CI で検出）。
- ローカル実測（Linux/NixOS x86_64、最終 main `6a5960e`）:
  - Release CTest 35/35 PASS（76.44秒）、ASan/UBSan CTest 35/35 PASS（76.39秒）。
  - 合成 TUI/CLI demo は prep 時に `seshpeek 0.6.6` で再録画し、`test_demo.py` 実 PTY/GIF 11 tests PASS
    （demo asset は prep 以降変更なし）。
- CI: main `6a5960e` の push run `52316691707` は identity / native / portable /
  darwin arm64・x86_64 / portability 6 構成の全 verification jobs success（attempt 1）。
  途中の main run では macOS TUI test と Alpine UX test の失敗を上記修正で解消した。
- tag `v0.6.6` の workflow_dispatch `52318200177`（`publish=true` / `latest=true`）は verify 全 job と
  `publish / publish` が success（attempt 7）。attempt 1〜6 は hosted `macos-15` arm64 runner の容量待ちで
  arm64 のみ cancelled となり、他 job は success、failed job の再実行で attempt 7 success。
- 公開: GitHub Release `v0.6.6`（10 assets、draft=false、prerelease=false、latest）。
  公開 asset を `gh release download` し、`SHA256SUMS` 9 entries 全件 OK、`PROVENANCE.txt` の
  source=`6a5960e4764832501f2481e684f6cb51471d3bbb` / verification=`7473b0ad65a6c8361963fd35083b76af05a262e4`
  一致、公開 binary `--version` が `seshpeek 0.6.6`、`help audit` / `help mcp` / `help tui` に各追加機能の
  案内を確認。`--format playwright` が format として受理されることも確認。
  source archive に `src/audit.c` / `src/mcp.c` / `tests/test_audit.cpp` / `tests/test_mcp.cpp` /
  `tests/test_ux.cpp` と `release.json` 0.6.6 を確認。
  `install.sh --artifact-dir` で `/tmp/opencode/release066-install` へ install し、
  `seshpeek` / `bsess` / `seshui` の `--version` が `seshpeek 0.6.6` を返すことを確認。
- 未検証範囲: 実 browser の新 format 受け入れ、OS 実機での MCP クライアント接続、実 credential を使った認証成立、
  macOS x86_64 実機、macOS での Chrome `v11` 復号、実 KWallet5/6 daemon 経路、Windows / DPAPI。
