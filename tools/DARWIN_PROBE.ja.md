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
