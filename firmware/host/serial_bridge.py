#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
把上位机 TCP 歌词流桥接到 ESP32-P4 的 USB 串口（COMx）。

带自动重连：设备重启/USB 重新枚举后，串口和 TCP 都会自动重新建立。

用法：
  node server.js --demo
  python serial_bridge.py --port COM19 --host 127.0.0.1 --tcp-port 8617
"""
import argparse
import socket
import sys
import time

import serial


def log(msg):
    print(f"[bridge] {msg}", flush=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default="COM19", help="ESP32-P4 USB 串口")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--tcp-port", type=int, default=8617)
    args = ap.parse_args()

    while True:
        # 1) 打开串口
        try:
            ser = serial.Serial(args.port, args.baud, timeout=0.05, write_timeout=1)
            log(f"serial {args.port} open")
        except Exception as e:
            log(f"serial open failed: {e}, retry in 1s")
            time.sleep(1)
            continue

        # 2) 连接上位机 TCP
        sock = None
        while sock is None:
            try:
                sock = socket.create_connection((args.host, args.tcp_port), timeout=3)
                sock.settimeout(0.05)
                log("tcp connected")
            except OSError as e:
                log(f"tcp connect failed: {e}, retry in 1s")
                time.sleep(1)

        # 3) 双向转发，任何一边断开就整体重连
        try:
            while True:
                try:
                    data = ser.read(4096)
                    if data:
                        sys.stdout.write(data.decode("utf-8", errors="replace"))
                        sys.stdout.flush()
                except (serial.SerialException, OSError) as e:
                    log(f"serial lost: {e}")
                    raise

                try:
                    chunk = sock.recv(4096)
                    if not chunk:
                        log("tcp closed by server")
                        raise ConnectionError("tcp closed")
                    sys.stdout.write(chunk.decode("utf-8", errors="replace"))
                    sys.stdout.flush()
                    ser.write(chunk)
                except socket.timeout:
                    pass
        except (serial.SerialException, OSError, ConnectionError) as e:
            log(f"reconnecting: {e}")
        finally:
            try:
                ser.close()
            except Exception:
                pass
            try:
                sock.close()
            except Exception:
                pass
        time.sleep(1)


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        pass
