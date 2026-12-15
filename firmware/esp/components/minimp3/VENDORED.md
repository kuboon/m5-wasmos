# minimp3（同梱）

- 元: https://github.com/lieff/minimp3 コミット 6a249cb（2026-12-10）の
  minimp3.h だけ （sha256
  eb4b44812cfe77a358aa1820462cc877473a8d97206009ebecd18b60a123875a）
- ライセンス: CC0 1.0（LICENSE）
- 実装は minimp3.c で展開する（MINIMP3_ONLY_MP3 / MINIMP3_NO_SIMD）。使うのは
  main/mp3_stream.c

同梱している理由: 単一ヘッダで依存が無く、ESP-IDF のコンポーネントレジストリ
（このリポジトリの開発環境からは確かめられない）を増やさずに済む。
