# Brand assets

- `logo.svg`: README 用のオリジナルロゴ。紫 `#a855f7` / `#c084fc`、暗色パネル、角張った bracket / eye / prompt を組み合わせる。
  Wordmark と icon は自作 SVG geometry。小さな副題だけ system monospace を使い、外部 font・画像・script は参照しない。
  Nerd Font 風の terminal 表現だが、特定 font の glyph や他 project のロゴは複製・同梱しない。
- `title.txt`: 将来の TUI 検討で再利用できる ASCII fallback / Unicode 案と配色。Unicode の表示幅は採用時に別途検証する。

現行 CLI の起動 banner や TUI を追加するものではない。stdout / JSON / NDJSON、metadata、renderer は変更しない。
README の code block は ANSI 色を描画しないため、色付きの表示には checked-in SVG を使う。

本 repository の MIT + NO CLAUDE License (MITNC-1.0) に従う。Third-party font の追加・install は不要。
