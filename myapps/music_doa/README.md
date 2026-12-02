# Spresense アナログマイク4ch リアルタイム音源測位

Spresense 2台とマイクアレイ2組を使い、音源の方向と位置をリアルタイムに求めるプログラムです。

- 各 Spresense が、4本のアナログマイクの信号から MUSIC 法で音の到来角を求め、USB で PC に送ります（1台あたり約20回/秒）。
- PC は2台から受け取った到来角を三角測量して、音源の位置を表示します。
- 測位と同時に、各ボードの SD カードへ WAV ファイルを録音することもできます。

## 必要なもの

| もの | 数 | 備考 |
|---|---|---|
| Spresense メインボード（CXD5602PWBMAIN1） | 2 | ブートローダは SDK v3.3.0 のもの |
| Spresense 拡張ボード（CXD5602PWBEXT1） | 2 | |
| Mic&LCD KIT for SPRESENSE のマイク基板 | 2 | |
| アナログマイク（ECM-PC60 など） | 8 | 1アレイ4本 |
| microSD カード | 2 | 録音するときだけ必要 |
| PC（Windows） | 1 | Python 3 |

## 1. 配線とマイクの並べ方

- マイク基板を拡張ボードのマイク用ピンヘッダ JP10 に挿し、4本のマイクを MICA〜MICD（ch0〜ch3）につなぎます。
- 4本のマイクを **0.17 m 間隔で一直線**に並べて1組のアレイにします（間隔を変えた場合は `--spacing` で指定）。
- 2組のアレイを **6 m 離して横に並べ、同じ方向に向けます**（距離を変えた場合は `--array-dist` で指定）。
- 到来角はアレイの正面が 0° で、番号の大きいマイク（ch3）側が正です。

## 2. ボードへの書き込み（初回のみ）

ファームウェアは `release/nuttx_analog4_doarec_20261126.spk` です。到来角の推定（`music_doa`）と、推定＋録音（`music_doarec`）の両方が入っています。

**Windows の場合**（コマンドプロンプトで、リポジトリのフォルダから実行。`COM6` は自分の環境のポート番号に変える）

```
sdk\tools\windows\flash_writer.exe -s -c COM6 -d -b 115200 -n release\nuttx_analog4_doarec_20261126.spk
```

**Linux / WSL の場合**

```
./sdk/tools/flash.sh -c /dev/ttyUSB0 release/nuttx_analog4_doarec_20261126.spk
```

2台とも同じファイルを書き込みます。ポート番号はデバイスマネージャーの「ポート（COM と LPT）」で確認できます（CP210x と表示されるもの）。

## 3. PC の準備（初回のみ）

```
pip install pyserial matplotlib
```

## 4. 測位する

プログラムは `myapps/music_doa/pc/realtime_locate_record.py` を使います（同じフォルダのほかの .py は使いません）。
ボード側のアプリはこのスクリプトが自動で起動するので、ボードを操作する必要はありません。

```
cd myapps\music_doa\pc

# 2台で測位（アレイ1 = COM6、アレイ2 = COM7）
python realtime_locate_record.py --port COM6 --port COM7 --csv result.csv

# 測位しながら各 SD カードに WAV も録音する
python realtime_locate_record.py --port COM6 --port COM7 --csv rec01.csv --rec rec01

# ボードなしで動作確認（模擬データ）
python realtime_locate_record.py --sim
```

- 1つ目の `--port` がアレイ1、2つ目がアレイ2 です。
- グラフの窓を閉じると終了します。`--duration 30` のように秒数を指定すると、その時間で自動的に終わります。

### 主なオプション

| オプション | 既定値 | 意味 |
|---|---|---|
| `--array-dist` | 6.0 | 2つのアレイの間の距離 [m] |
| `--spacing` | 0.17 | アレイ内のマイク間隔 [m] |
| `--freq` | 400 | 音源の周波数 [Hz] |
| `--bandwidth` | 10 | 周波数の幅（±Hz）。390〜410 Hz を使う |
| `--sound-speed` | 340 | 音速 [m/s] |
| `--min-level` | -70 | これより小さい音（dBFS）では推定しない |
| `--csv` | なし | 結果を保存する CSV ファイル名 |
| `--rec` | なし | SD カードに録音する WAV ファイル名の頭 |
| `--gui` | なし | 測定時間の入力欄とスタート／ストップボタンを出す |
| `--no-plot` | なし | グラフを出さない |

## 5. 出力されるもの

**CSV**（`--csv`）：1行が1回の推定です。

| 列 | 意味 |
|---|---|
| `pc_time` | PC で受け取った時刻（UNIX 時間） |
| `board` | 1 = アレイ1、2 = アレイ2 |
| `board_t_ms` | ボードで測定を始めてからの時刻 [ms]（録音のサンプル数から計算） |
| `angle_deg` | 到来角 [°] |
| `level_dBFS` | 入力の大きさ [dBFS] |
| `peak` | MUSIC スペクトルのピークの鋭さ（大きいほど確か） |
| `pos_angle_deg`, `pos_dist_m`, `pos_x_m`, `pos_y_m` | 三角測量で求めた音源の方向・距離・座標（2台の角度がそろった行だけ） |

座標は、2つのアレイの中点が原点、正面方向が x です。

**WAV**（`--rec`）：アレイ1 の SD カードに `rec01_a1.wav`、アレイ2 に `rec01_a2.wav`（48 kHz、16 bit、4ch）。WAV の先頭が CSV の `board_t_ms = 0` に対応します。

## 6. 処理の中身（ボード側）

- サンプリング周波数 48 kHz、16 bit、4ch で取り込み
- 0.1 秒分（4800 サンプル）のデータから 390・400・410 Hz の成分を取り出し、MUSIC 法で到来角を推定（-90°〜+90°、1° 刻み）
- 推定は 0.05 秒ごと（区間を半分ずつ重ねる）
- ソースは `music_core.cxx`（MUSIC 法）、`music_doa_main.cxx` / `../music_doarec/music_doarec_main.cxx`（入力と出力）

## うまく動かないとき

- **ポートが開けない**：ほかのソフト（Tera Term、Arduino IDE のシリアルモニタ、`screen` など）がポートを使っていないか確認する。
- **録音できない**：SD カードが挿さっているか確認する。
- **角度が出ない（nan になる）**：音が小さすぎる。音源を大きくするか、`--min-level` を下げる。
- **ボードが反応しない**：USB を挿し直してから、もう一度実行する。
