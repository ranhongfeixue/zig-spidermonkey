#!/usr/bin/env python3
"""下載 Firefox 原始碼包並核對 SHA256（Linux／macOS／Windows 通用，只用標準函式庫）。

archive.mozilla.org 對單一連線限速時，用 HTTP Range 分段並行下載可以把速度疊起來；
每一段寫成獨立的暫存檔，中斷後重跑只補沒下完的段。

用法：
  python3 build-tools/fetch_source.py --version 162.0 --out .lp-cache [--jobs 32]

完成後輸出 <out>/firefox-<version>.source.tar.xz，SHA256 跟 Mozilla 發布的 SHA256SUMS 一致才保留。
"""

import argparse
import concurrent.futures
import hashlib
import os
import sys
import time
import urllib.request

BASE = "https://archive.mozilla.org/pub/firefox/releases"
CHUNK = 8 * 1024 * 1024
UA = "zig-spidermonkey-fetch/1.0"


def request(url, headers=None, timeout=60):
    """建立帶 UA 的請求並開啟連線。"""
    req = urllib.request.Request(url, headers={"User-Agent": UA, **(headers or {})})
    return urllib.request.urlopen(req, timeout=timeout)


def expected_sha256(version, name):
    """從 Mozilla 的 SHA256SUMS 找出原始碼包的雜湊值。"""
    with request(f"{BASE}/{version}/SHA256SUMS") as r:
        for line in r.read().decode().splitlines():
            parts = line.split()
            if len(parts) == 2 and parts[1].endswith("source/" + name):
                return parts[0]
    raise SystemExit(f"SHA256SUMS 裡找不到 {name}")


def content_length(url):
    """用 HEAD 取得檔案大小。"""
    req = urllib.request.Request(url, method="HEAD", headers={"User-Agent": UA})
    with urllib.request.urlopen(req, timeout=60) as r:
        return int(r.headers["Content-Length"])


def fetch_part(url, part_path, start, end):
    """下載 [start, end] 這一段；已下載的部分從斷點續傳，失敗重試。"""
    want = end - start + 1
    for attempt in range(20):
        have = os.path.getsize(part_path) if os.path.exists(part_path) else 0
        if have == want:
            return want
        if have > want:
            os.remove(part_path)
            have = 0
        try:
            with request(url, {"Range": f"bytes={start + have}-{end}"}) as r, open(part_path, "ab") as f:
                while True:
                    buf = r.read(256 * 1024)
                    if not buf:
                        break
                    f.write(buf)
        except Exception as e:  # 網路錯誤：等一下重試
            print(f"  段 {os.path.basename(part_path)} 第 {attempt + 1} 次失敗：{e}", file=sys.stderr)
            time.sleep(min(2 ** attempt, 30))
    raise SystemExit(f"下載失敗：{part_path}")


def sha256_of(path):
    """計算檔案的 SHA256。"""
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for buf in iter(lambda: f.read(1 << 20), b""):
            h.update(buf)
    return h.hexdigest()


def main():
    """解析參數，並行下載、合併並驗證原始碼包。"""
    # 輸出一律用 UTF-8（Windows 主控台預設 cp1252，印中文會當掉）
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(encoding="utf-8", errors="replace")
    ap = argparse.ArgumentParser()
    ap.add_argument("--version", required=True, help="Firefox 版本，例如 162.0")
    ap.add_argument("--out", required=True, help="輸出資料夾")
    ap.add_argument("--jobs", type=int, default=32, help="並行連線數")
    args = ap.parse_args()

    name = f"firefox-{args.version}.source.tar.xz"
    dest = os.path.join(args.out, name)
    os.makedirs(args.out, exist_ok=True)
    sha = expected_sha256(args.version, name)
    if os.path.exists(dest):
        if sha256_of(dest) == sha:
            print(f"已存在且雜湊正確：{dest}")
            return
        os.remove(dest)

    url = f"{BASE}/{args.version}/source/{name}"
    size = content_length(url)
    parts_dir = dest + ".parts"
    os.makedirs(parts_dir, exist_ok=True)
    ranges = [(i, s, min(s + CHUNK, size) - 1) for i, s in enumerate(range(0, size, CHUNK))]
    print(f"下載 {name}（{size / 1e6:.0f} MB，{len(ranges)} 段，{args.jobs} 條連線）")

    done = 0
    t0 = time.time()
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        futs = [pool.submit(fetch_part, url, os.path.join(parts_dir, f"{i:05d}"), s, e) for i, s, e in ranges]
        for fut in concurrent.futures.as_completed(futs):
            done += fut.result()
            rate = done / max(time.time() - t0, 1e-3) / 1e6
            print(f"\r  {done / 1e6:.0f}/{size / 1e6:.0f} MB  {rate:.1f} MB/s", end="", flush=True)
    print()

    tmp = dest + ".tmp"
    with open(tmp, "wb") as out:
        for i, _, _ in ranges:
            with open(os.path.join(parts_dir, f"{i:05d}"), "rb") as f:
                while buf := f.read(1 << 20):
                    out.write(buf)
    got = sha256_of(tmp)
    if got != sha:
        os.remove(tmp)
        raise SystemExit(f"SHA256 不符：預期 {sha}，實際 {got}（分段暫存已保留，可重跑）")
    os.replace(tmp, dest)
    for i, _, _ in ranges:
        os.remove(os.path.join(parts_dir, f"{i:05d}"))
    os.rmdir(parts_dir)
    print(f"完成：{dest}")


if __name__ == "__main__":
    main()
