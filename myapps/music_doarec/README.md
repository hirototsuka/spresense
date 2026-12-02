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

## 2. PC にボードを認識させる（初回のみ）

Spresense は USB シリアル変換チップ CP210x（Silicon Labs）を通して PC とつながります。
ボードを USB でつなぎ、デバイスマネージャーの「ポート（COM と LPT）」に **Silicon Labs CP210x USB to UART Bridge (COMx)** が出ればそのまま使えます。
出ない場合は、Silicon Labs の公式サイトから **CP210x USB to UART Bridge VCP Drivers** をダウンロードしてインストールし、ボードをつなぎ直してください。

- https://www.silabs.com/developers/usb-to-uart-bridge-vcp-drivers

ここで表示された COM 番号（例：COM6、COM7）を、以下の書き込みと測位で使います。

## 3. ブートローダの書き込み（初回のみ）

ファームウェアを動かすには、ボードに **SDK v3.3.0 用のブートローダ** が入っている必要があります。
新品のボードや、ほかのバージョンの SDK で使っていたボードでは、最初に1回だけ書き込みます（すでに v3.3.0 のものが入っているボードでは不要です）。

1. ソニーの公式サイトから v3.3.0 のブートローダ（`spresense-binaries-v3.3.0.zip`）をダウンロードします（利用許諾への同意が必要）。
   - https://developer.sony.com/file/download/download-spresense-firmware-v3-3-0
2. ボードに書き込みます。

**Linux / WSL の場合**（リポジトリの `sdk` フォルダで実行）

```
./tools/flash.sh -e ~/Downloads/spresense-binaries-v3.3.0.zip   # 展開（../firmware/spresense にできる）
./tools/flash.sh -l ../firmware/spresense -c /dev/ttyUSB0       # 書き込み
```

WSL では `-c COM6` のように Windows の COM 番号を直接指定することもできます。

**Windows の場合**：zip を展開し、中の `.espk` と `.spk` をすべて指定して書き込みます（`C:\loader` に展開した例）。

```
sdk\tools\windows\flash_writer.exe -s -c COM6 -d -b 115200 -n C:\loader\loader.espk C:\loader\gnssfw.espk C:\loader\dnnrt-mp.espk C:\loader\AESM.espk C:\loader\sysutil.spk C:\loader\mp3dec.spk
```

2台とも書き込みます。

## 4. ファームウェアの書き込み（初回のみ）

ファームウェアは `release/nuttx_analog4_doarec_20261126.spk` です。到来角の推定（`music_doa`）、推定＋録音（`music_doarec`）、録音だけ（`wavrec_analog`）が入っています。2台とも同じファイルを書き込みます。

**Windows の場合**（コマンドプロンプトで、リポジトリのフォルダから実行。`COM6` は自分の環境の番号に変える）

```
sdk\tools\windows\flash_writer.exe -s -c COM6 -d -b 115200 -n release\nuttx_analog4_doarec_20261126.spk
```

**Linux / WSL の場合**（リポジトリの `sdk` フォルダで実行）

```
./tools/flash.sh -c /dev/ttyUSB0 ../release/nuttx_analog4_doarec_20261126.spk
```

### 自分でビルドする場合

プログラムを変更したときは、同じ設定でビルドし直します。ビルドの設定は `myapps/music_doarec/configs/analog4/defconfig` です（マイクは MICID 1〜4 のアナログ4本、SD カードの自動マウントあり）。
開発環境（ツールチェーン）の準備は、公式の Spresense SDK スタートガイドに従ってください。

```
source ~/spresenseenv/setup
cd sdk
make distclean
./tools/config.py -d ../myapps/music_doarec/configs analog4
make                                   # sdk/nuttx.spk ができる
./tools/flash.sh -c /dev/ttyUSB0 nuttx.spk
```

## 5. PC の準備（初回のみ）

```
pip install pyserial matplotlib
```

## 6. 測位する

PC のプログラムは `myapps/music_doa/pc/realtime_locate_record.py` を使います（同じフォルダのほかの .py は使いません）。
`--rec` を付けるとボードの `music_doarec`（推定＋録音）、付けないと `music_doa`（推定だけ）を起動します。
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
- 画面の左は到来角の時間変化、右は音源位置の図です。位置の図は正面を 0° とした半円で、赤 = 推定結果、青 = 平均値、緑 = 実際の音源位置（`--src-dist` を指定したとき）、× = マイクロホンアレイ1・2 を表示します（`--gui` ではスタートを押すたびに描き直します）。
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
| `--rmax` | 50 | 位置の図の距離の最大値 [m] |
| `--src-dist` | なし | 実際の音源の距離 [m]（2アレイの中点から）。指定すると図に緑の点で表示 |
| `--src-angle` | 0 | 実際の音源の方向 [°]（正面 = 0、右 = 正） |
| `--no-plot` | なし | グラフを出さない |

## 7. 実験のしかた（2026年11月26日の測定）

**構成**

- 音源：発振器で 400 Hz の正弦波を出し、スピーカから鳴らす
- アレイ：ECM-PC60 を4本、0.17 m 間隔で一直線に並べたものを2組。2組の中心を 6 m 離して横に並べ、同じ方向に向ける
- 各アレイの近くに Spresense を1台ずつ置き、USB で PC につなぐ（アレイ1 = 左、アレイ2 = 右）
- 音源の位置は、2つのアレイの中点から測った距離（30 m、50 m）と方向（正面 0°、30°）で決める

**手順**

1. 2台とも SD カードを挿してから USB でつなぐ。
2. 次のコマンドで、1回10秒の測位と録音を行う（名前は「日付_距離_方向_回数」）。

```
python realtime_locate_record.py --port COM6 --port COM7 --array-dist 6 --spacing 0.17 ^
    --nch 4 --freq 400 --bandwidth 0 --sound-speed 340.5 --duration 10 ^
    --csv 20261126_30m_0_1.csv --rec 20261126_30m_0_1
```

行末の `^` はコマンドプロンプトでの改行です（PowerShell では `` ` ``、1行で書いてもよい）。

3. 終わったら端末の最後の表示を確認する。「届いた到来角の数」が2台ともほぼ同じ（10秒で約200）で、各ボードの `# rec end` の行が `drop=0`、`err=0` なら成功。片方の数が 0 のときはその回は使わず、回数を1つ進めた名前でやり直す。
4. 同じ名前で実行すると上書きされるので、回ごとに名前を変える。

## 8. 出力されるもの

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

## 9. 処理の中身（ボード側）

- サンプリング周波数 48 kHz、16 bit、4ch で取り込み
- 0.1 秒分（4800 サンプル）のデータから音源の周波数の成分を取り出し、MUSIC 法で到来角を推定（-90°〜+90°、1° 刻み）。既定では 390・400・410 Hz の3つ、`--bandwidth 0` では 400 Hz だけを使う
- 推定は 0.05 秒ごと（区間を半分ずつ重ねる）
- ソースはこのフォルダの `music_core.cxx`（MUSIC 法）と `music_doarec_main.cxx`（マイク入力・推定・SD カードへの録音・出力）。推定だけの `../music_doa/music_doa_main.cxx` も同じ `music_core.cxx` を使う

## うまく動かないとき

- **ポートが開けない**：ほかのソフト（Tera Term、Arduino IDE のシリアルモニタ、`screen` など）がポートを使っていないか確認する。
- **録音できない**：SD カードが挿さっているか確認する。
- **角度が出ない（nan になる）**：音が小さすぎる。音源を大きくするか、`--min-level` を下げる。
- **ボードが反応しない**：USB を挿し直してから、もう一度実行する。
- **書き込みが途中で止まる**：Ctrl+C で止め、USB を挿し直してから書き込み直す（ブートローダの書き込みは不要）。
- **WAV が1秒ほどしか録音されていない**：録音が途中で止まった。`# rec end` の行を確認して測り直す。
