# Darwin experimental adapter の境界

2026-12-20 更新。これは native macOS build / runtime 成功の記録ではない。
source 実装は Firefox offline と Chrome offline（profile discovery、Darwin v10 復号定数、
read-only Keychain adapter）、および P1〜P3 / 1.0 の新規 offline module / command
（storage / sessions / passwords / artifacts）を含む。managed live は引き続き `BS_UNSUPPORTED` で拒否する。
Linux の v11 鍵や弱い process adapter で代用しない。
実 Chrome 専用 profile と synthetic loopback fixture 以外を使わず、既存 profile / Keychain item を変更しない。
配布 target、既存の公開 tag / assets、[release.json](../release.json)（version `0.6.0`、supported target は `linux-x86_64`）は拡張しない。
実 Google Chrome / 実 Keychain の native 検証は未完了で、owner @riozee の [issue #4](https://github.com/Captain0hamu/seshpeek/issues/4) で追跡する。

## 調査した一次資料

- [Apple dyld.h](https://github.com/apple-oss-distributions/dyld/blob/main/include/mach-o/dyld.h):
  `_NSGetExecutablePath(char *, uint32_t *)` は macOS 10.2 以降。buffer 不足は -1 と必要容量を返す。
  返却値は real path ではないため `realpath` で正規化し、正規化後も容量を再検査する。
- [Apple XNU stat.h](https://github.com/apple-oss-distributions/xnu/blob/main/bsd/sys/stat.h):
  Darwin の timespec member は `st_mtimespec` / `st_ctimespec`。
  POSIX feature macro と併用する場合は `_DARWIN_C_SOURCE` が必要。
- [Apple XNU kern_resource.c](https://github.com/apple-oss-distributions/xnu/blob/main/bsd/kern/kern_resource.c):
  `calcru` は `tinfo.resident_size_max` を `ru_maxrss` に直接代入する。
  [task_info.h](https://github.com/apple-oss-distributions/xnu/blob/main/osfmk/mach/task_info.h)
  の resident size は bytes。KiB へ1024で除算する。
  古い Apple archive の getrusage manpage は kilobytes と記述しており、実装と不一致。
- [Apple getopt_long.3](https://github.com/apple-oss-distributions/Libc/blob/main/stdlib/FreeBSD/getopt_long.3)
  と [実装](https://github.com/apple-oss-distributions/Libc/blob/main/stdlib/FreeBSD/getopt_long.c):
  option string の先頭 `-` は non-option を option `1` の引数として返すことを明記。
  実装も `FLAG_ALLARGS` / `INORDER` を持つ。先頭 `-` が GNU 専用という理由だけで
  parser を変更しない。Native SDK / libc での CLI order / `--` 試験結果は別 gate。
- [GitHub runner reference](https://docs.github.com/en/actions/reference/runners/github-hosted-runners):
  調査時点の標準 label は arm64 `macos-15`、Intel `macos-15-intel`。
  `macos-14` は一覧にないため使用しない。Workflow 内で `uname -m` も検査する。

## Integration と検証 gate

- Darwin CMake: 明示 `BSESS_EXPERIMENTAL_DARWIN=ON` の場合にのみ build を許可する。
  共有 `platform_posix.c` + `platform_darwin_metadata.c` を使用する。
  `process_linux.c` / `live.c` / `key_store.c` は link せず、
  `live_unavailable.c` / `chrome_offline.c` / `chrome_profiles.c` / `key_store_darwin.c` を選ぶ。
  Security.framework / CoreFoundation / Threads を link し、GIO は依存に含めない。
- `key_store_darwin.c` は既存 `Chrome Safe Storage` / `Chrome` item の read-only query のみ。
  作成・unlock・ACL 変更・自動承認・fallback key を行わない。
  呼び出しは worker thread + monotonic deadline で、timeout 後に遅れて返る secret も清掃する。
  OS 内部コピーの消去までは保証しない。
- `main.c` の Darwin dispatch は managed live / browser / instance を
  profile DB、runtime instance record、browser、network、keyring の操作前に拒否する。
  Chrome offline の explicit profile / URL 抽出は許可する。
- 必須: `test_darwin_offline.py BINARY`、`test_unavailable.c`、`test_darwin_metadata.c`。
  C harness は Release の `NDEBUG` により assert が消えないよう `-UNDEBUG` を付ける。
  Unavailable harness は `live_unavailable.c`、metadata harness は Darwin metadata source と
  Jansson に link する。各 harness が小さな `bs_fail` を持つため util.c は link しない。
- Firefox core 全体の追加試験は native adapter 対応済みの offline suite を CMake で選ぶ。
  Linux lifecycle / Chrome tests を skip して full parity と呼ばない。
- Chrome offline の Darwin 専用 synthetic metadata test（`test_darwin_chrome_profiles.py`）と
  isolated synthetic Keychain fixture が別 checkout にあるが、この Linux 環境では実行できない。
- Browser smoke、実 Chrome v10 復号、実 Keychain、managed live、
  Mach-O 配布 / signing / notarization は未完了・未検証（実 Chrome / Keychain は
  owner @riozee の [issue #4](https://github.com/Captain0hamu/seshpeek/issues/4)）。

## Local integration の観測範囲

Linux host で native C17 build と既存回帰 suite の一部を実行した記録は [VALIDATION](VALIDATION.ja.md) に残す。
この環境には macOS SDK / 実 Chrome / Keychain がないため、Darwin source の compile や API 適合、
実 Chrome 互換性は未検証である。Linux 上の確認を macOS 対応完了・native build 成功とは扱わない。
