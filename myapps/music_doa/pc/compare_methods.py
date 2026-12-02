"""
SD カードに録音した WAV で、マイクの録音状態と到来角の推定を比べる

  python compare_methods.py --wav1 A.wav [--wav2 B.wav] [--live result.csv] [オプション]

  比べるもの（アレイごと）:
    (1) 位相差      … 隣のマイクとの 400 Hz の位相差から直接求めた角度（いちばん単純な確認）
    (2) 従来の方法  … ノートブック CNN_MUSIC_0525 と同じ MUSIC 法（帯域通過＋FFT、周波数ごとに推定して平均）
    (3) リアルタイム … music_doa と同じ計算（music_core を PC で動かす test_music_core）
    (4) 実測        … realtime_locate.py が保存した CSV（--live、録音とは別の時間に測ったもの）

  角度の向きはどの方法も music_doa と同じ（マイク3 側が正。角度が分かっている合成 WAV で確認済み）。
  結果は表で表示し、グラフを compare.png（--out）に保存する。
"""

import argparse
import csv
import math
import os
import subprocess
import sys

import numpy as np
from scipy.io import wavfile
from scipy.signal import butter, sosfiltfilt

TEST_TOOL = '~/spresense/myapps/music_doa/test/test_music_core'


def to_float(x):
    if x.dtype == np.int16:
        return x.astype(np.float64) / 32768.0
    if x.dtype == np.int32:
        return x.astype(np.float64) / 2147483648.0
    return x.astype(np.float64)


def bandpass(y, lo, hi, fs, order=4):
    sos = butter(order, [lo / (fs / 2), hi / (fs / 2)], btype='band', output='sos')
    return sosfiltfilt(sos, y, axis=0)


def db(x):
    return 20 * math.log10(max(x, 1e-12))


# ----------------------------------------------------------------------------
# (0) マイクの録音状態
# ----------------------------------------------------------------------------

def channel_check(y, fs, a):
    """各チャンネルのレベルと、ch0 との 400 Hz の位相差・まとまり具合"""
    yb = bandpass(y, a.freq - 10, a.freq + 10, fs)
    seg = fs // 10
    n_seg = len(y) // seg
    t = np.arange(seg) / fs
    lo = np.exp(-2j * np.pi * a.freq * t)
    z = np.array([[np.sum(yb[k * seg:(k + 1) * seg, m] * lo) for m in range(y.shape[1])]
                  for k in range(n_seg)])                        # (区間, ch) の 400 Hz 成分
    rows = []
    for m in range(y.shape[1]):
        cross = z[:, m] * np.conj(z[:, 0])
        coh = abs(np.sum(cross)) / (np.sum(np.abs(cross)) + 1e-30)  # 1 に近いほど位相差が安定
        rows.append((m, db(np.sqrt(np.mean(y[:, m] ** 2))), db(np.sqrt(np.mean(yb[:, m] ** 2))),
                     math.degrees(np.angle(np.sum(cross))), coh))
    return rows, z


def phase_angle(z, a):
    """隣り合うマイクの位相差の平均から到来角を求める（区間ごと）"""
    k0 = 2 * np.pi * a.freq * a.spacing / a.sound_speed
    dphi = np.angle(np.sum(z[:, 1:] * np.conj(z[:, :-1]), axis=1))   # 隣どうしの位相差（区間ごとに平均）
    s = np.clip(dphi / k0, -1, 1)           # music_doa の向き：番号の大きいマイク（マイク3）側を正
    return np.degrees(np.arcsin(s))


# ----------------------------------------------------------------------------
# (2) 従来の方法（ノートブックの MUSIC 法を N 本に広げたもの）
# ----------------------------------------------------------------------------

def notebook_music(y, fs, a, fd=10.0):
    nch = y.shape[1]
    yb = bandpass(y, a.freq - fd, a.freq + fd, fs)
    yb = yb / (np.max(np.abs(yb), axis=0, keepdims=True) + 1e-12)
    n = int(40 / a.freq * fs)                    # T = 40 周期（400 Hz で 0.1 秒）
    angles = np.arange(n) * np.pi / (n - 1) - np.pi / 2
    freqs = np.arange(a.freq - fd, a.freq + fd + 1)
    bins = np.clip(np.round(freqs / (fs / n)).astype(int), 0, n // 2)
    m_idx = np.arange(nch)
    steer = np.exp(-1j * (2 * np.pi / a.sound_speed) * a.spacing
                   * freqs[:, None, None] * np.sin(angles)[None, :, None] * m_idx[None, None, :])
    out_t, out_a = [], []
    for k in range(int(2 * len(y) / n) - 1):
        s0 = k * n // 2
        seg = yb[s0:s0 + n]
        if len(seg) < n:
            break
        seg = bandpass(seg, a.freq - fd, a.freq + fd, fs)
        Y = np.fft.rfft(seg, n=n, axis=0)
        est = []
        for fi, fb in enumerate(bins):
            R = np.outer(Y[fb].conj(), Y[fb])
            _, E = np.linalg.eigh(R)
            En = E[:, :nch - 1]                   # 雑音部分空間（最大の固有値以外）
            proj = np.sum(np.abs(steer[fi].conj() @ En) ** 2, axis=1)
            est.append(np.degrees(angles[int(np.argmin(proj))]))
        out_t.append((s0 + n) / fs)
        out_a.append(float(np.mean(est)))        # 合成 WAV で確認済み：music_doa と同じ向き
    return np.array(out_t), np.array(out_a)


# ----------------------------------------------------------------------------
# (3) リアルタイムと同じ計算（WSL の test_music_core）
# ----------------------------------------------------------------------------

def wsl_path(p):
    p = os.path.abspath(p)
    low = p.lower()
    for pre in ('\\\\wsl$\\ubuntu', '\\\\wsl.localhost\\ubuntu'):
        if low.startswith(pre):
            return p[len(pre):].replace('\\', '/')
    return '/mnt/' + p[0].lower() + p[2:].replace('\\', '/')


def realtime_same(path, a):
    cmd = (f'{TEST_TOOL} "{wsl_path(path)}" 0 {a.nch} {a.spacing} {a.freq} {a.bandwidth} {a.sound_speed}')
    r = subprocess.run(['wsl', '-d', 'Ubuntu', '--', 'bash', '-lc', cmd], capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit('test_music_core の実行に失敗しました:\n' + r.stdout + r.stderr)
    t, ang = [], []
    for line in r.stdout.splitlines():
        p = line.split(',')
        if len(p) == 4:
            t.append(float(p[0]))
            ang.append(float(p[1]) if p[1] != 'nan' else np.nan)
    return np.array(t), np.array(ang)


def live_angles(path):
    by = {1: [], 2: []}
    with open(path, encoding='utf-8') as f:
        for row in csv.DictReader(f):
            try:
                v = float(row['angle_deg'])
            except ValueError:
                continue
            if not math.isnan(v):
                by.setdefault(int(row['board']), []).append(v)
    return {k: np.array(v) for k, v in by.items()}


# ----------------------------------------------------------------------------

def stats(x):
    x = x[~np.isnan(x)]
    if len(x) == 0:
        return '      －'
    return f'{np.mean(x):7.2f} {np.median(x):7.2f} {np.std(x):6.2f} {len(x):5d}'


def position(t1, t2, d):
    a, b = math.tan(math.radians(t1)), math.tan(math.radians(t2))
    if abs(a - b) < 1e-9:
        return None
    x = d / (a - b)
    y = -(d / 2) * (a + b) / (a - b)
    return x, y, math.hypot(x, y)


def main():
    ap = argparse.ArgumentParser(description='録音した WAV で、到来角の推定方法を比べる')
    ap.add_argument('--wav1', required=True, help='アレイ1 の WAV')
    ap.add_argument('--wav2', default='', help='アレイ2 の WAV（あれば位置も比べる）')
    ap.add_argument('--live', default='', help='realtime_locate.py の CSV（同じ配置で測ったもの）')
    ap.add_argument('--nch', type=int, default=4)
    ap.add_argument('--spacing', type=float, default=0.17)
    ap.add_argument('--freq', type=float, default=400.0)
    ap.add_argument('--bandwidth', type=float, default=0.0, help='リアルタイムの -w（既定 0）')
    ap.add_argument('--sound-speed', type=float, default=340.0)
    ap.add_argument('--array-dist', type=float, default=6.0)
    ap.add_argument('--skip', type=float, default=1.0, help='先頭を捨てる秒数（録音開始直後の揺れ）')
    ap.add_argument('--out', default='compare.png')
    a = ap.parse_args()

    live = live_angles(a.live) if a.live else {}
    results = []
    for idx, path in enumerate([p for p in (a.wav1, a.wav2) if p]):
        fs, raw = wavfile.read(path)
        y = to_float(raw)
        y = y[int(a.skip * fs):, :a.nch]
        print(f'\n===== アレイ{idx + 1}：{os.path.basename(path)}（{fs} Hz, {raw.shape[1]} ch のうち {a.nch} ch, '
              f'{len(y) / fs:.1f} 秒）')
        rows, z = channel_check(y, fs, a)
        print(' ch | 全体の大きさ | 400 Hz の大きさ | ch0 との位相差 | 位相のそろい方')
        for m, lv, lb, ph, coh in rows:
            mark = '' if lb > -70 and coh > 0.8 else '  ← 要確認'
            print(f' {m:2d} | {lv:8.1f} dBFS | {lb:9.1f} dBFS | {ph:9.1f}° | {coh:6.3f}{mark}')
        ang_ph = phase_angle(z, a)
        t_nb, ang_nb = notebook_music(y, fs, a)
        t_rt, ang_rt = realtime_same(path, a)
        ang_rt = ang_rt[t_rt >= a.skip + 0.1]          # 他の方法と同じく先頭を捨てる
        results.append((ang_ph, ang_nb, ang_rt))
        print('\n 方法                     |  平均   中央値  標準偏差  個数')
        print(f' (1) 位相差               | {stats(ang_ph)}')
        print(f' (2) 従来の方法（MUSIC）  | {stats(ang_nb)}')
        print(f' (3) リアルタイムと同じ計算 | {stats(ang_rt)}')
        if idx + 1 in live:
            print(f' (4) 実測（--live）       | {stats(live[idx + 1])}')

    if len(results) == 2:
        print(f'\n===== 位置（中央値の到来角から三角測量、アレイ間 {a.array_dist} m）')
        names = ['(1) 位相差', '(2) 従来の方法', '(3) リアルタイムと同じ計算']
        for k, name in enumerate(names):
            t1, t2 = np.nanmedian(results[0][k]), np.nanmedian(results[1][k])
            p = position(t1, t2, a.array_dist)
            print(f' {name:16s}: θ1={t1:6.2f}° θ2={t2:6.2f}° → ' +
                  (f'前方 {p[0]:6.2f} m, 横 {p[1]:6.2f} m, 距離 {p[2]:6.2f} m' if p else '計算できない'))
        if 1 in live and 2 in live:
            t1, t2 = np.median(live[1]), np.median(live[2])
            p = position(t1, t2, a.array_dist)
            print(f' {"(4) 実測":16s}: θ1={t1:6.2f}° θ2={t2:6.2f}° → ' +
                  (f'前方 {p[0]:6.2f} m, 横 {p[1]:6.2f} m, 距離 {p[2]:6.2f} m' if p else '計算できない'))

    import matplotlib
    matplotlib.use('Agg')
    import matplotlib.pyplot as plt
    plt.rcParams['font.family'] = ['Meiryo', 'Yu Gothic', 'MS Gothic', 'sans-serif']
    fig, axes = plt.subplots(len(results), 1, figsize=(10, 3.6 * len(results)), squeeze=False)
    for i, (ang_ph, ang_nb, ang_rt) in enumerate(results):
        ax = axes[i][0]
        ax.plot(np.arange(len(ang_ph)) * 0.1, ang_ph, '.', ms=3, label='(1) 位相差', alpha=0.6)
        ax.plot(np.arange(len(ang_nb)) * 0.05, ang_nb, '-', lw=1, label='(2) 従来の方法')
        ax.plot(np.arange(len(ang_rt)) * 0.05, ang_rt, '-', lw=1, label='(3) リアルタイムと同じ計算')
        if i + 1 in live:
            ax.axhline(np.median(live[i + 1]), color='k', ls='--', lw=1, label='(4) 実測の中央値')
        ax.set_title(f'アレイ{i + 1}')
        ax.set_xlabel('録音の時間 [s]')
        ax.set_ylabel('到来角 [deg]')
        ax.grid(True)
        ax.legend(loc='upper right', fontsize=8)
    fig.tight_layout()
    fig.savefig(a.out, dpi=120)
    print(f'\nグラフを {a.out} に保存しました')


if __name__ == '__main__':
    main()
