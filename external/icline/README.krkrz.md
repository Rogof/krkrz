# icline (同梱版)

REPL の行編集・履歴・色付け (bbcode) に使う行入力ライブラリ。
[isocline](https://github.com/daanx/isocline) (Daan Leijen, MIT) のフォークで、
文字幅を Unicode 17.0 + 書記素クラスタ単位に改めたもの
(文字幅表は [gstr](https://github.com/edwardedmonds/gstr) 由来の `src/gstr.h`)。

## 出所

- 元リポジトリ: `https://github.com/deths74r/icline` — **2026-11 時点で消失** (作者アカウントは
  改名され、icline リポジトリは転送されず削除または非公開化)。以前は CMake の FetchContent で
  取得していたが、新規 clone で configure できなくなったため取り込んだ。
- 取り込んだ版: v1.2.0 (commit `f1ae897877697400963995bd117b54084f2ef4df`, 2026-07-08)。
  手元のビルドフォルダに残っていた FetchContent 取得物を無改変でコピーした。
- 取り込んだのは `LICENSE` / `readme.md` / `include/` / `src/` のみ。上流の `CMakeLists.txt`
  (サンプル・テストも登録する) / `test/` / `doc/` は除いた。ビルドは `src/core/CMakeLists.txt` が
  `src/icline.c` (単一翻訳単位で全ソースを include する) を直接静的ライブラリにする。
- ライセンス: MIT (`LICENSE`)。本体のライセンス一覧には `licenses/texts/icline.txt` で掲載済み。

## 更新するとき

上流が無いため、修正はこのフォルダへ直接入れる。改変した場合はこのファイルに記録すること。
文字幅表を新しい Unicode に追従させたいときは gstr の `gstr.h` を `src/gstr.h` に差し替える。
