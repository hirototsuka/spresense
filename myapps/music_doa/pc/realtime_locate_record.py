"""
Spresense の music_doa から到来角を受け取り、リアルタイムに表示・測位する（案B）

  # Spresense 2 台（アレイ1・アレイ2）→ 三角測量して音源位置を表示
  python realtime_locate.py --port COM5 --port COM6

  # Spresense 1 台 → 到来角だけを表示
  python realtime_locate.py --port COM5

  # 測位しながら、各ボードの SD カードに WAV も録音する（music_doarec が必要）
  python realtime_locate_record.py --port COM6 --port COM7 --rec rec01
    → アレイ1 の SD に /mnt/sd0/rec01_a1.wav、アレイ2 の SD に /mnt/sd0/rec01_a2.wav
      （WAV の先頭 = 到来角の t_ms = 0。終了時に q を送ってファイルを閉じる）

  # ボードなしで動作確認（模擬データ）
  python realtime_locate.py --sim

  # 画面のボタンで測定する（測定時間を入力してスタート。1 回ごとに日時付きの CSV に保存）
  python realtime_locate.py --port COM5 --port COM6 --gui --csv result.csv

  主なオプション:
    --array-dist 6.0     アレイ間の距離 [m]（ノートブックの d）
    --spacing 0.17       アレイ内のマイク間隔 [m]（music_doa の -d に渡す）
    --nch 4              アレイのマイク数（music_doa の -n に渡す）
    --freq 400           音源の周波数 [Hz]（music_doa の -f に渡す）
    --pair-window 0.1    2 台の角度を組み合わせる時刻差の上限 [s]
    --csv out.csv        結果を CSV に保存（--gui では out_YYYYMMDD_HHMMSS.csv に保存）
    --no-plot            グラフを出さない（端末表示と CSV のみ）
    --gui                測定時間の入力欄とスタート／ストップボタンを出す

配置（ノートブック CNN_MUSIC_0525 と同じ座標系）:
  アレイ1 とアレイ2 は横に array-dist 離して並べ、どちらも同じ方向（前方 = x）を向ける。
  到来角は各アレイの正面を 0° とし、正負はノートブックの結果と同じ向き。
"""

import argparse
import csv
import math
import queue
import random
import threading
import time

PROMPT_WAIT = 1.0


# ----------------------------------------------------------------------------
# 三角測量（ノートブックの angles_to_position と同じ式）
# ----------------------------------------------------------------------------

def angles_to_position(deg1, deg2, d):
    """2 アレイの到来角 [deg] → (中心から見た角度 [rad], 距離 [m], x, y)"""
    t1 = math.tan(math.radians(deg1))
    t2 = math.tan(math.radians(deg2))
    denom = t1 - t2
    if abs(denom) < 1e-9:
        return None
    x = d / denom
    y = -(d / 2) * (t1 + t2) / denom
    return -math.atan2(y, x), math.hypot(x, y), x, y


def position_to_angles(x, y, d):
    """音源位置 (x, y) → 各アレイの到来角 [deg]（模擬データ用、上の逆変換）"""
    # angles_to_position の式から、アレイ1 は y = +d/2、アレイ2 は y = -d/2 にある
    # （真値 Td_1 = +5.71°, Td_2 = -5.71° で y = 0, x = 30 m になる配置）
    deg1 = math.degrees(math.atan2(-(y - d / 2), x))
    deg2 = math.degrees(math.atan2(-(y + d / 2), x))
    return deg1, deg2


# ----------------------------------------------------------------------------
# 入力：Spresense（シリアル）／模擬データ
# ----------------------------------------------------------------------------

class SpresenseSource(threading.Thread):
    """1 台の Spresense で music_doa を起動し、DOA 行をキューに入れる"""

    def __init__(self, idx, port, args, out_q):
        super().__init__(daemon=True)
        import serial  # pyserial
        self.idx = idx
        self.port = port
        self.args = args
        self.out_q = out_q
        self.stop_flag = threading.Event()
        self.ended = threading.Event()       # ボードのアプリが終わった（# music_doa end）
        ser = serial.Serial()
        ser.port = port
        ser.baudrate = 115200
        ser.timeout = 0.1
        ser.dtr = False          # 開いたときにボードが再起動しないように
        ser.rts = False
        ser.open()
        self.ser = ser

    def run(self):
        a = self.args
        ser = self.ser
        ser.write(b'\r\n')
        time.sleep(PROMPT_WAIT)
        ser.reset_input_buffer()
        app = 'music_doarec' if a.rec else 'music_doa'
        cmd = (f'{app} -n {a.nch} -C {a.rec_ch or a.nch} -d {a.spacing} '
               f'-f {a.freq} -w {a.bandwidth} -c {a.sound_speed} -l{a.min_level}')  # -l-70: NuttX の getopt は "-l -70" を通さない
        if a.rec:
            cmd += f' -r /mnt/sd0/{a.rec}_a{self.idx + 1}.wav'
        ser.write((cmd + '\r\n').encode())
        buf = ''
        while not self.stop_flag.is_set():
            buf += ser.read(4096).decode(errors='ignore')
            while '\n' in buf:
                line, buf = buf.split('\n', 1)
                line = line.strip()
                if line.startswith('DOA,'):
                    p = line.split(',')
                    try:
                        ang = float(p[3])
                    except ValueError:
                        ang = float('nan')
                    self.out_q.put((self.idx, time.time(), int(p[2]), ang,
                                    float(p[4]), float(p[5])))
                elif line.startswith('#'):
                    print(f'[ボード{self.idx + 1} {self.port}] {line}')
                    if line.startswith('# music_doa end'):
                        self.ended.set()
                    if 'cannot open' in line or 'command not found' in line:
                        print(f'！ ボード{self.idx + 1}：SD カードが入っているか、music_doarec が書き込まれているか確認してください')
                elif 'command not found' in line:
                    print(f'[ボード{self.idx + 1} {self.port}] {line}')
                    print(f'！ ボード{self.idx + 1}：{app} が入っていません。ファームウェアを書き込んでください')

    def close(self):
        """録音中は q を送って WAV を閉じてから止める。だめなら DTR でボードを再起動して止める"""
        if self.args.rec and not self.ended.is_set():
            try:
                self.ser.write(b'q')
                if self.ended.wait(5.0):
                    self.stop_flag.set()
                    self.join(1.0)
                    self.ser.close()
                    return
                print(f'！ ボード{self.idx + 1}：q で止まらなかったのでリセットします（WAV は約 1 秒前まで残ります）')
            except Exception:
                pass
        self.stop_flag.set()
        try:
            self.ser.dtr = True
            time.sleep(0.1)
            self.ser.dtr = False
            self.ser.close()
        except Exception:
            pass


class SimSource(threading.Thread):
    """ボードなしの動作確認用：円を描いて動く音源の到来角を 0.05 秒ごとに出す"""

    def __init__(self, n_boards, args, out_q):
        super().__init__(daemon=True)
        self.n = n_boards
        self.args = args
        self.out_q = out_q
        self.stop_flag = threading.Event()

    def run(self):
        d = self.args.array_dist
        t0 = time.time()
        k = 0
        while not self.stop_flag.is_set():
            t = time.time() - t0
            x = 30.0 + 5.0 * math.cos(t * 0.5)       # 前方 25〜35 m
            y = 8.0 * math.sin(t * 0.5)              # 左右 ±8 m
            angs = position_to_angles(x, y, d)
            for i in range(self.n):
                ang = angs[i] + random.gauss(0.0, 0.3)
                self.out_q.put((i, time.time(), k * 50, ang, -35.0, 20.0))
            k += 1
            time.sleep(0.05)

    def close(self):
        self.stop_flag.set()


# ----------------------------------------------------------------------------
# CSV への記録（--gui ではスタートからストップまでを 1 ファイルにする）
# ----------------------------------------------------------------------------

CSV_HEADER = ['pc_time', 'board', 'board_t_ms', 'angle_deg', 'level_dBFS',
              'peak', 'pos_angle_deg', 'pos_dist_m', 'pos_x_m', 'pos_y_m']


class Recorder:
    def __init__(self, base):
        self.stem = base[:-4] if base.lower().endswith('.csv') else (base or 'result')
        self.f = None
        self.writer = None
        self.path = ''
        self.t_start = 0.0
        self.t_end = 0.0        # 0 = ストップを押すまで

    @property
    def active(self):
        return self.f is not None

    def start(self, duration, path=None):
        self.stop()
        self.path = path or time.strftime(f'{self.stem}_%Y%m%d_%H%M%S.csv')
        self.f = open(self.path, 'w', newline='', encoding='utf-8')
        self.writer = csv.writer(self.f)
        self.writer.writerow(CSV_HEADER)
        self.t_start = time.time()
        self.t_end = self.t_start + duration if duration > 0 else 0.0
        print(f'● 測定開始：{self.path}' + (f'（{duration:g} 秒）' if duration > 0 else ''))

    def stop(self):
        if self.f is None:
            return
        self.f.close()
        self.f = None
        print(f'■ 測定終了：{self.path} に保存しました')

    def remaining(self):
        return max(0.0, self.t_end - time.time()) if self.t_end else None

    def write(self, row):
        self.writer.writerow(row)


# ----------------------------------------------------------------------------
# 表示
# ----------------------------------------------------------------------------

class Display:
    MAX_POINTS = 6000          # 推定結果として表示する点の上限（20 回/秒で 5 分）

    def __init__(self, n_boards, d, history=200, rec=None, default_sec=60.0,
                 rmax=50.0, source=None):
        import matplotlib.pyplot as plt
        plt.rcParams['font.family'] = ['Meiryo', 'Yu Gothic', 'MS Gothic', 'sans-serif']
        plt.ion()
        self.plt = plt
        self.n = n_boards
        self.history = history
        self.t, self.ang = [], [[] for _ in range(n_boards)]
        self.px, self.py = [], []          # 推定位置（測定開始から全部）
        if n_boards >= 2:
            self.fig = plt.figure(figsize=(15, 6))
            gs = self.fig.add_gridspec(1, 2, width_ratios=[1, 1.9], wspace=0.08)
            self.ax_a = self.fig.add_subplot(gs[0, 0])
            self.ax_p = self.fig.add_subplot(gs[0, 1], projection='polar')
        else:
            self.fig, self.ax_a = plt.subplots(figsize=(8, 4))
            self.ax_p = None
        self.lines = [self.ax_a.plot([], [], label=f'アレイ{i + 1}')[0] for i in range(n_boards)]
        self.ax_a.set_xlabel('時間 [s]')
        self.ax_a.set_ylabel('到来角 [deg]')
        self.ax_a.set_ylim(-90, 90)
        self.ax_a.grid(True)
        self.ax_a.legend(loc='upper right')
        if self.ax_p is not None:
            self._setup_polar(d, rmax, source)
        self.t0 = time.time()
        self.rec = rec
        if rec is not None:
            self._add_controls(default_sec)

    def _setup_polar(self, d, rmax, source):
        """ゼミ資料 図2.6 と同じ半円の極座標（正面 = 0°、右 = 正、中心 = 2 アレイの中点）"""
        ax = self.ax_p
        ax.set_theta_zero_location('N')
        ax.set_theta_direction(-1)
        ax.set_thetamin(-90)
        ax.set_thetamax(90)
        ax.set_rlim(0, rmax)
        step = 10 if rmax <= 60 else 20
        ax.set_rticks(list(range(0, int(rmax) + 1, step)))
        ax.set_thetagrids(range(-90, 91, 30), [f'{a}°' for a in range(-90, 91, 30)])
        ax.tick_params(axis='y', labelleft=False, labelright=True)   # 距離の目盛りは右側（0→50）
        ax.grid(True, color='#bbbbbb', linewidth=1.5, alpha=0.6)
        self.trail, = ax.plot([], [], '.', color='red', markersize=4, label='推定結果')
        self.mean, = ax.plot([], [], 'o', color='blue', markersize=12, label='平均値', zorder=5)
        if source is not None:
            ax.plot([math.radians(source[1])], [source[0]], 'o', color='lime', markersize=12,
                    label='音源位置')
        # アレイ1 は左（y = +d/2）、アレイ2 は右（y = -d/2）
        ax.plot([-math.pi / 2], [d / 2], 'x', color='black', markersize=10, mew=2,
                label='マイクロホンアレイ1', clip_on=False)
        ax.plot([math.pi / 2], [d / 2], 'x', color='cyan', markersize=10, mew=2,
                label='マイクロホンアレイ2', clip_on=False)
        ax.legend(loc='upper left', bbox_to_anchor=(0.88, 1.0), fontsize=10,
                  edgecolor='black', fancybox=False)

    def clear_positions(self):
        self.px, self.py = [], []

    def _add_controls(self, default_sec):
        """測定時間の入力欄とスタート／ストップボタン（--gui）"""
        from matplotlib.widgets import Button, TextBox
        self.fig.subplots_adjust(bottom=0.24)
        ax_txt = self.fig.add_axes([0.16, 0.05, 0.08, 0.06])
        ax_go = self.fig.add_axes([0.27, 0.05, 0.10, 0.06])
        ax_st = self.fig.add_axes([0.39, 0.05, 0.10, 0.06])
        self.box = TextBox(ax_txt, '測定時間 [s] ', initial=f'{default_sec:g}')
        self.btn_go = Button(ax_go, 'スタート', color='#cfe8cf', hovercolor='#a8d8a8')
        self.btn_st = Button(ax_st, 'ストップ', color='#f3d0cc', hovercolor='#e8aaa3')
        self.status = self.fig.text(0.52, 0.08, '待機中（スタートを押すと記録を始めます）', va='center', fontsize=11)
        self.btn_go.on_clicked(self._on_start)
        self.btn_st.on_clicked(lambda _e: self.rec.stop())

    def _on_start(self, _event):
        try:
            sec = float(self.box.text)
        except ValueError:
            self.status.set_text('測定時間は数字で入力してください（0 = ストップまで）')
            return
        self.rec.start(sec)
        self.clear_positions()         # 図は測定ごとに描き直す

    def update_status(self):
        if self.rec is None:
            return
        if self.rec.active:
            rem = self.rec.remaining()
            left = f'残り {rem:4.1f} 秒' if rem is not None else 'ストップで終了'
            self.status.set_text(f'● 測定中（{left}）  {self.rec.path}')
            self.status.set_color('#c0392b')
        elif self.rec.path:
            self.status.set_text(f'■ 保存しました：{self.rec.path}')
            self.status.set_color('#222222')

    def add_angle(self, idx, t_pc, ang):
        self.t.append(t_pc - self.t0)
        for i in range(self.n):
            last = self.ang[i][-1] if self.ang[i] else float('nan')
            self.ang[i].append(ang if i == idx else last)
        self.t = self.t[-self.history:]
        self.ang = [a[-self.history:] for a in self.ang]

    def add_position(self, x, y):
        self.px.append(x)
        self.py.append(y)
        if len(self.px) > self.MAX_POINTS:
            self.px, self.py = self.px[-self.MAX_POINTS:], self.py[-self.MAX_POINTS:]

    def refresh(self):
        for i, ln in enumerate(self.lines):
            ln.set_data(self.t[:len(self.ang[i])], self.ang[i])
        if self.t:
            self.ax_a.set_xlim(max(0, self.t[-1] - 10), self.t[-1] + 0.5)
        if self.ax_p is not None:
            # (x, y) → 極座標（角度 = -atan2(y, x)、CSV の pos_angle_deg と同じ向き）
            th = [-math.atan2(y, x) for x, y in zip(self.px, self.py)]
            r = [math.hypot(x, y) for x, y in zip(self.px, self.py)]
            self.trail.set_data(th, r)
            if self.px:
                mx = sum(self.px) / len(self.px)
                my = sum(self.py) / len(self.py)
                self.mean.set_data([-math.atan2(my, mx)], [math.hypot(mx, my)])
            else:
                self.mean.set_data([], [])
        self.update_status()
        self.fig.canvas.draw_idle()
        self.plt.pause(0.001)

    def alive(self):
        return self.plt.fignum_exists(self.fig.number)


# ----------------------------------------------------------------------------
# メイン
# ----------------------------------------------------------------------------

def main():
    ap = argparse.ArgumentParser(description='Spresense music_doa のリアルタイム表示・測位')
    ap.add_argument('--port', action='append', default=[], help='COM ポート（2 回指定で 2 台）')
    ap.add_argument('--sim', action='store_true', help='ボードなしで模擬データを使う')
    ap.add_argument('--sim-boards', type=int, default=2)
    ap.add_argument('--array-dist', type=float, default=6.0)
    ap.add_argument('--nch', type=int, default=4)
    ap.add_argument('--rec-ch', type=int, default=0, help='録音チャンネル数（既定 = nch）')
    ap.add_argument('--spacing', type=float, default=0.17)
    ap.add_argument('--freq', type=float, default=400.0)
    ap.add_argument('--bandwidth', type=float, default=10.0)
    ap.add_argument('--sound-speed', type=float, default=340.0)
    ap.add_argument('--min-level', type=float, default=-70.0)
    ap.add_argument('--pair-window', type=float, default=0.1)
    ap.add_argument('--csv', default='')
    ap.add_argument('--rec', default='', help='SD カードに WAV も録音する（ファイル名の頭。例 rec01）')
    ap.add_argument('--no-plot', action='store_true')
    ap.add_argument('--duration', type=float, default=0.0,
                    help='実行秒数（0 = 窓を閉じるまで）。--gui では測定時間の初期値')
    ap.add_argument('--gui', action='store_true', help='測定時間の入力欄とスタート／ストップボタンを出す')
    ap.add_argument('--rmax', type=float, default=50.0, help='図の距離の最大値 [m]')
    ap.add_argument('--src-dist', type=float, default=None,
                    help='実際の音源の距離 [m]（2 アレイの中点から。指定すると図に緑の点で表示）')
    ap.add_argument('--src-angle', type=float, default=0.0,
                    help='実際の音源の方向 [deg]（正面 = 0、右 = 正。--src-dist と一緒に使う）')
    args = ap.parse_args()

    if not args.sim and not args.port:
        ap.error('--port か --sim を指定してください')
    if args.gui and args.no_plot:
        ap.error('--gui と --no-plot は同時に使えません')

    q = queue.Queue()
    if args.sim:
        n = args.sim_boards
        sources = [SimSource(n, args, q)]
    else:
        n = len(args.port)
        sources = [SpresenseSource(i, p, args, q) for i, p in enumerate(args.port)]
    for s in sources:
        s.start()

    rec = Recorder(args.csv)
    src = (args.src_dist, args.src_angle) if args.src_dist is not None else None
    if args.gui:
        disp = Display(n, args.array_dist, rec=rec, default_sec=args.duration or 60.0,
                       rmax=args.rmax, source=src)
    else:
        disp = None if args.no_plot else Display(n, args.array_dist, rmax=args.rmax, source=src)

    latest = [None] * n          # (pc_time, angle)
    t_start = None               # 最初の到来角が届いた時刻（起動にかかる時間は測定時間に含めない）
    last_print = 0.0
    got = [0] * n                # ボードごとに届いた到来角の数
    t_boot = time.time()
    warned = False
    try:
        while True:
            if not args.gui and t_start and args.duration and time.time() - t_start > args.duration:
                print(f'測定時間 {args.duration:g} 秒が過ぎたので終了します')
                break
            if rec.active and rec.remaining() == 0.0:      # 測定時間が過ぎた（--gui）
                rec.stop()
            if disp is not None and not disp.alive():
                break
            try:
                idx, t_pc, t_ms, ang, lvl, peak = q.get(timeout=0.05)
            except queue.Empty:
                if disp is not None:
                    disp.refresh()
                continue

            if t_start is None:
                t_start = time.time()
                if not args.gui and args.csv:
                    rec.start(0.0, path=args.csv)
                if not args.gui and args.duration:
                    print(f'到来角が届き始めたので、ここから {args.duration:g} 秒測ります')
            latest[idx] = (t_pc, ang)
            got[idx] += 1
            pos = None
            if n >= 2 and all(latest[:2]) and not any(math.isnan(v[1]) for v in latest[:2]):
                if abs(latest[0][0] - latest[1][0]) <= args.pair_window:
                    pos = angles_to_position(latest[0][1], latest[1][1], args.array_dist)

            if rec.active and t_pc >= rec.t_start and (not rec.t_end or t_pc <= rec.t_end):   # 測定時間内だけ書く
                row = [f'{t_pc:.3f}', idx + 1, t_ms, f'{ang:.1f}', f'{lvl:.1f}', f'{peak:.1f}']
                row += ([f'{math.degrees(pos[0]):.2f}', f'{pos[1]:.2f}', f'{pos[2]:.2f}', f'{pos[3]:.2f}']
                        if pos else ['', '', '', ''])
                rec.write(row)

            if disp is not None:
                disp.add_angle(idx, t_pc, ang)
                if pos:
                    disp.add_position(pos[2], pos[3])
                if q.empty():
                    disp.refresh()

            if time.time() - last_print > 0.5:
                last_print = time.time()
                if not warned and time.time() - t_boot > 5.0 and 0 in got:
                    warned = True
                    for i, c in enumerate(got):
                        if c == 0:
                            print(f'！ ボード{i + 1}（{args.port[i] if not args.sim else "sim"}）から到来角が届いていません')
                if rec.active:
                    rec.f.flush()          # 途中で止まっても 0.5 秒前までは残るように
                angs = '  '.join(f'アレイ{i + 1}: {v[1]:6.1f}°' if v else f'アレイ{i + 1}:   ---  '
                                 for i, v in enumerate(latest))
                where = (f'  →  角度 {math.degrees(pos[0]):6.2f}°  距離 {pos[1]:6.2f} m'
                         if pos else '')
                print(f'{angs}{where}   (レベル {lvl:.1f} dBFS)')
    except KeyboardInterrupt:
        pass
    finally:
        for s in sources:
            s.close()
        rec.stop()
        print('届いた到来角の数: ' + '  '.join(f'ボード{i + 1}={c}' for i, c in enumerate(got)))
        if disp is not None and disp.alive():
            print('測定終了。グラフのウィンドウを閉じると終わります')
            disp.refresh()
            disp.plt.ioff()
            disp.plt.show()


if __name__ == '__main__':
    main()
