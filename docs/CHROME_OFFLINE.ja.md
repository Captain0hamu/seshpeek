# Chrome offline の方式と再現

## Source evidence

実機 Google Chrome `158.0.8127.88` が報告した revision:
`0cefb18236a23db1ebb6b2bc040fbbaf8cbe759e`。
Chromium の以下の同一 revision の source を照合した。

- [Freedesktop provider](https://chromium.googlesource.com/chromium/src/+/0cefb18236a23db1ebb6b2bc040fbbaf8cbe759e/components/os_crypt/async/browser/freedesktop_secret_key_provider.cc)
- [Provider constants](https://chromium.googlesource.com/chromium/src/+/0cefb18236a23db1ebb6b2bc040fbbaf8cbe759e/components/os_crypt/async/browser/freedesktop_secret_key_provider.h)
- [Encryptor](https://chromium.googlesource.com/chromium/src/+/0cefb18236a23db1ebb6b2bc040fbbaf8cbe759e/components/os_crypt/async/common/encryptor.cc)
- [Cookie store / migrations](https://chromium.googlesource.com/chromium/src/+/0cefb18236a23db1ebb6b2bc040fbbaf8cbe759e/net/extras/sqlite/sqlite_persistent_cookie_store.cc)

各 URL に `?format=TEXT` を付けた応答を Base64 decode すると再取得できる。
`src/chrome_offline.c` の `chrome_format` と `src/key_store.c` の provider constants が
version-dependent な値の設定箇所。別 build について同じ形式であると無条件には主張しない。

観測した形式:

- `v11` tag、salt `saltysalt`、PBKDF2-HMAC-SHA1 1 iteration / 128-bit key。
- AES-128-CBC、IV は16 bytes の ASCII space、PKCS#7 padding。
- Schema 24 では plaintext の先頭32 bytes が `SHA256(host_key)`。
  照合後に除去する。CBC とこの hash は authenticated encryption ではない。
- Schema 10 で旧 boolean 列に `is_` prefix が追加された。
  10未満は拒否する。10..23 は host digest なしの形式として扱うが、
  これらの全 browser build を実機検証したという意味ではない。
- Darwin は `v10` tag、salt `saltysalt`、PBKDF2-HMAC-SHA1 1003 iterations / 128-bit key、
  AES-128-CBC、IV は16 bytes の ASCII space。既存 Keychain item
  service `Chrome Safe Storage` / account `Chrome` の read-only query のみを使う
  (`components/os_crypt/async/browser/keychain_key_provider.mm`, `common/keychain_password_mac.mm`)。
  Linux の `v11` (1 iteration) とは明示的に分離し、相互 fallback しない。
  `v10` の歴史的な basic password、空鍵、portal cipher、
  その他の未対応形式を fallback として試さない。

## 通常の key storage API

Secret Service:

1. 明示した local session bus と実行中 service の owner を確認。
2. `ReadAlias("default")`、collection の `Locked`、
   `SearchItems({"application":"chrome"})`、一意な item の `Locked` を確認。
3. 明示抽出時だけ `OpenSession("plain")` → `Item.GetSecret` → `Session.Close`。
   Plain session は local Unix transport に限定する。

KWallet5/6:

1. `isEnabled`、`networkWallet`、`isOpen`。
2. 明示抽出時だけ、独自 caller `seshpeek` で `open`（移行方針）。
3. `hasFolder("Chrome Keys")`、`hasEntry("Chrome Safe Storage")`、
   `readPassword`、`close(handle, false, "seshpeek")`。
   ブラウザの caller identity や旧 `bsess` の既存認可を借用しない。
   旧 alias 経由でも新 caller を使う。詳細は `MIGRATION.ja.md`（local-only）。

Doctor は step 2 の secret read / wallet open を行わない。
稼働 service や unlocked item の存在と、鍵取得の認可成立を区別する。
項目の作成・変更・削除、automatic unlock、service activation は行わない。
KWallet は unlock 済みでも通常のアプリ認可 UI が出る場合がある。
期限到達時の後始末は best effort で、service 側の状態まで保証しない。

## SQLite と failure

元ファイルは通常の file IO でのみ読む。DB+WAL を 0700/0600 の私有領域にコピーし、
そのコピーを SQLite で検査・query する。元 DB/SHM に SQLite の書き込みは行わない。
前後 stat と `quick_check` は atomic/latest snapshot の保証ではない。
Rollback journal、変化し続ける source、不正 schema、結果サイズ超過は拒否する。
Copy・quick_check・query は期限と signal cancellation を検査する。
Key storage の接続・全呼出し・後始末にも別の総期限を適用する。

Scope の判定を終えてから必要な鍵だけを取得する。
未対応 cipher や不正 framing、scope 内0件なら鍵取得へ進まない。
鍵と復号作業 buffer は使用後に `OPENSSL_cleanse` する。
OS/GIO 内部の buffer の消去までは保証しない。
失敗時は Cookie 値や remote error の生文字列を診断へ出力しない。

## macOS Keychain adapter

`src/key_store_darwin.c` は Security framework の通常 API (`SecItemCopyMatching`) で
既存 generic password item の属性または secret を読む。`kSecUseAuthenticationUI` は UI fail とし、
item 作成、keychain unlock、ACL 変更、自動承認は行わない。`missing` / `interaction-required` /
`permission-denied` / `unavailable` を区別する。鍵エラー時も候補自体を隠さず、
未検証であることを出力・diagnostic に残す。この adapter の native build・実 Keychain 検証は未実施。

## 再現

```bash
# verification.json の exact pin を取得して synthetic tests を実行
./dev test --nix --test 'chrome-offline|chrome-profiles'
./dev test --nix --sanitize --test 'chrome-offline|chrome-profiles'
# 実機 smoke は verification.json で固定した外部 verification checkout の helper を build 済み binary に明示実行
export VERIFICATION_DIR=/absolute/path/to/verification
nix develop .#browsers -c python3 "$VERIFICATION_DIR/tests/smoke_chrome_offline.py" /path/to/seshpeek
```

Unit/integration tests は独立 D-Bus の合成 Secret Service / KWallet と合成 SQLite を使用。
実機 smoke は独立 D-Bus・HOME・XDG・実 gnome-keyring と専用 Google Chrome を使用する。
通常の user profile や既存の key storage は使用しない。
実施結果は [VALIDATION](VALIDATION.ja.md) を参照する。

## 追加の session 再利用検証

追加依頼により、同じ local fixture 内で抽出 Cookie／session ID の再利用も確認する。
別の空 profile が未認証であること、抽出 Cookie の通常の CDP API による test-only 復元、
ログイン状態の復元、認証必須操作、session 失効後の拒否を別々に検査する。
これは検証 harness の操作で、本体 CLI に汎用 request／Cookie 注入機能を追加するものではない。
Fixture の認証成功を任意の実サイトの成功や抽出候補の十分性へ一般化しない。
