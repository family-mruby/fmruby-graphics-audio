# Family mruby Graphics-Audio firmware

## 基本的な注意事項

- コミュニケーションは日本語で行う
- 無断で git 操作をしない
- 無断でファイルを削除しない
- コミットの規約 (接頭辞・英文・Co-Authored-By・求められたときだけ) は
  fmruby-core/CLAUDE.md の「コミット規約」節を準用する
  (件名は `<種類>(<場所>): <要約>`。種類は feat / fix / docs / refactor / perf / test / build / chore)

## 目的

ESP32-WROVER-E/IE をターゲットとして、以下の２つの機能を提供する。
- 映像
  - LovyanGFX を利用して NTSC-J 出力する
- 音声
  - apu_emu を利用して、I2S 出力する

これらの機能は、別の ESP32-S3 で動く fmruby-core から、UART (921600 bps) の通信で使われる。
通信の仕様は ../doc/core_wrover_protocol.md、描画側が守ることは
../doc/wrover_implementation_contract.md。SPI の経路も残っているが、手入れの対象にしていない
(2026-12-22)。

## ビルド方法

### ESP32向け

```
rake build:esp32
```

### Linuxシミュレーション

```
rake build:linux
```

### ビルドの置き場 (2026-11-17)

- Linux (sim) は `build-linux/` (sdkconfig は `build-linux/sdkconfig`。
  `-DSDKCONFIG` で分けている)、ESP32 は `build/` (sdkconfig は一番上)。
  切り替えに `rake clean_all` は要らない (2 回目からはどちらも数秒)。
- `rake clean_all` は ESP32 の分 (build/・sdkconfig) だけ。sim は `rake clean:linux`。
- `rake build:linux` は作ったソースの印 (`build-linux/fmrb_build_stamp.json`。
  道具は fmruby-core の `tools/build_stamp.rb`、種類 `ga-linux`) を書き、
  sim_up と tools/dev_run_check.sh が古いビルドを断る (fmruby-core
  doc/regression/usage.md 2.1)。

## fmruby-core と共有するヘッダ

リンクのプロトコル (`fmrb_link_protocol.h`・`fmrb_link_version.h`)、フレーム
(`spi_frame.h`・`uart_link_frame.h`)、COBS (`fmrb_link_cobs.h` と `.c`)、HID イベント
(`fmrb_hid_event.h`)、sim の共有メモリ (`shm_display.h`) は、**隣の fmruby-core の
`components/fmrb_wire/include` が正で、このリポジトリに写しは置かない**。

- `main/CMakeLists.txt` が `../fmruby-core` を直接 include する。fmruby-core が隣に
  無いと CMake が止まる。
- `rake build:*` のコンテナには `../fmruby-core` を `/fmruby-core` に読み取り専用で
  mount する (ルートの docker-compose.yml の graphics-audio も同じ)。
- sdl2-display のイメージは compose の `additional_contexts` (`wire`) から取り込む。
- 写しの残り・参照の外れは fmruby-core の `rake wire:check` が止める。
- 入力イベントの型を足すときに直すのは fmruby-core の `fmrb_hid_event.h` と、
  `main/input_linux/input_handler_ipc.c` の switch。

## LovyanGFXについて

ESP32では、CVBS実装を利用する。
以下参照
components/LovyanGFX/doc/Panel_CVBS.md

Linuxシミュレーションでは、SDL2を用いる。

## 音 (apu_emu)

`components/apu_emu` が NES 形式の音源 (nofrendo の APU) で、口は `include/apu_if.h`。

- 音源は 2 つある: BGM 用の `APUIF_INSTANCE_MAIN` と効果音用の `APUIF_INSTANCE_SUB`。
  レジスタに書く前に `apuif_select()` で選ぶ。
- 1/60 秒ごとに `apuif_process_mix()` で両方を混ぜた波形を作り、`apuif_audio_write()` で
  出す。本番の流れは `main/tasks/audio_task.c`。
- 音源ごとの状態を、関数の中の `static` に置かない (2 つの音源が混ざって雑音になる。
  fmruby-core の doc/reference/apu_shared_filter_state.md)。
- 最小の使い方は `main/audio/audio_check.c` (NSF を 1 本鳴らす試験)。
