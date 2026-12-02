"""
2 台の Spresense で同時に録音を始め、SD カードに WAV を保存する

  python rec_both.py --port COM6 --port COM7 --name cmp01 --sec 20

  各ボードの SD カードに /mnt/sd0/<name>_00.wav（4ch、48 kHz、16 ビット）ができる。
  ファームウェアのマイク設定に合わせて wavrec_analog（アナログ）か wavrec_digital（--digital）を使う。
"""

import argparse
import threading
import time

import serial


def run(port, cmd, wait, out):
    ser = serial.Serial()
    ser.port, ser.baudrate, ser.timeout = port, 115200, 0.2
    ser.dtr = False                  # 開いたときにボードを再起動しない
    ser.rts = False
    ser.open()
    ser.write(b'\r\n')
    time.sleep(0.5)
    ser.reset_input_buffer()
    ser.write(b'ls /mnt\r\n')                  # SD カードが入っているか（/mnt/sd0 があるか）
    time.sleep(0.8)
    if b'sd0' not in ser.read(4096):
        ser.close()
        out[port] = 'SD カードが見つかりません（/mnt/sd0 がない）。SD カードを挿してボードを再起動してください。'
        return
    ser.write((cmd + '\r\n').encode())
    buf = b''
    t_end = time.time() + wait
    while time.time() < t_end:
        buf += ser.read(4096)
        if b'Delete system event handler' in buf:      # 録音アプリが終わった
            time.sleep(0.5)
            buf += ser.read(4096)
            break
    ser.close()
    out[port] = buf.decode(errors='ignore').replace('\r', '')


def main():
    ap = argparse.ArgumentParser(description='2 台で同時に録音する')
    ap.add_argument('--port', action='append', required=True, help='COM ポート（2 回指定で 2 台）')
    ap.add_argument('--name', required=True, help='ファイル名（/mnt/sd0/<name>_00.wav）')
    ap.add_argument('--sec', type=int, default=20, help='録音秒数')
    ap.add_argument('--digital', action='store_true', help='wavrec_digital を使う')
    a = ap.parse_args()

    app = 'wavrec_digital' if a.digital else 'wavrec_analog'
    cmd = f'{app} /mnt/sd0/{a.name} {a.sec}'
    print(f'録音開始：{cmd}（{len(a.port)} 台同時）')
    out = {}
    th = [threading.Thread(target=run, args=(p, cmd, a.sec + 15, out)) for p in a.port]
    for t in th:
        t.start()
    for t in th:
        t.join()
    for i, p in enumerate(a.port):
        log = out.get(p, '')
        ok = ('Recording for' in log and 'Stopping recording' in log
              and not any(w in log for w in ('is not a', 'Failed', 'error', 'SD カード')))
        print(f'\n--- アレイ{i + 1}（{p}）：{"成功" if ok else "失敗の可能性あり（下のログを確認）"}')
        print('\n'.join(l for l in log.splitlines() if l.strip() and not l.strip().startswith('\x1b'))[-600:])
    print(f'\nSD カードの /mnt/sd0/{a.name}_00.wav を PC にコピーして compare_methods.py で比べる')


if __name__ == '__main__':
    main()
