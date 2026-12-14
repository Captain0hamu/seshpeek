# macOS / Google Chrome の読み取り専用 probe

`probe-darwin-chrome.sh` は native macOS の環境確認専用です。
製品本体の build、Chrome offline 復号、Keychain 認可、managed live、
browser smoke、配布の成功判定とは分けて扱います。

```sh
sh tools/probe-darwin-chrome.sh "$RUNNER_TEMP/chrome-probe"
python3 tests/test_darwin_probe.py -v
```

出力先は新しい directory に限り、既存 directory は上書きしません。
非 Darwin host は status 4 で拒否し、実機結果へ読み替えません。

記録するもの:

- 時刻、OS version / build、native architecture、Apple SDK path / version、compiler。
- C17 の Security / CoreFoundation framework link と公開 API symbol の利用可能性。
  `SecItemCopyMatching` / add / delete は参照だけで、呼び出しません。
- `/Applications/Google Chrome.app` の bundle identifier / version、実 binary の
  architecture / SHA-256、codesign 検証と読み取り専用 Gatekeeper assessment。

Chrome は起動せず、profile / Cookie DB / 既存 Keychain item は読みません。
既存 installation / trust / default Keychain / search list は変更しません。
Chrome が既定 path に存在しない場合は status 3 で blocker とし、
Chromium への置き換えや自動 download / install は行いません。

`test_darwin_probe.py` の2 tests は shell syntax と非 native host 拒否の
local guard であり、macOS / Chrome / Keychain の動作証明ではありません。
診断 workflow は source 側の独立した `diagnose/mac-chrome-probe` branch で、
既存 `.github/workflows/ci.yml` のみを一時的に置換します。
`contents: read` のみ、publish job / release pin / version / installer の変更はありません。

## 明示した private Keychain fixture

別の `tests/test_darwin_keychain_fixture.c` は、専用 temporary directory の
`synthetic-fixture.keychain` を通常の公開 API で作成し、合成 generic-password
item を add / read / delete して private keychain 自体を削除します。
Chrome の service/account 名、実 browser key、製品の key provider は使いません。
認可 UI は要求せず、認可不能は失敗のまま記録します。ACL は変更しません。
既存 default keychain と search list は取得・比較だけで、変更・復元しません。
Apple Security の `StorageManager::shouldAddToSearchList` は private keychain の
作成を search list 変更から除外しています。この前提も実行時に比較検証します。

```sh
cmake -S cmake/darwin-keychain-fixture -B "$RUNNER_TEMP/keychain-build"
cmake --build "$RUNNER_TEMP/keychain-build"
ctest --test-dir "$RUNNER_TEMP/keychain-build" --output-on-failure --verbose
```

この CMake target は C17 で Security / CoreFoundation framework に link します。
Darwin 製品 CTests にも登録しますが、browser-key 認可の証拠へ読み替えません。
Private file-keychain の公開 lifecycle API は deprecated のため、この合成 fixture
target に限って deprecated warning を抑制し、他の warnings は error にします。
