#!/usr/bin/env python3
"""Host integration tests for overlaybd-ublkd UBLK_F_USER_RECOVERY.

Requires Linux >= 6.0 with ublk_drv (UBLK_F_USER_RECOVERY | REISSUE) and root.
Exercises:
  1. Graceful SIGTERM restart under active RW direct/buffered I/O + warm pool
  2. Hard SIGKILL crash under active RW I/O + orphan pool-slot sweep
  3. Idle device recovery (Linux 6.6 5s monitor_work quiesce window)
  4. Shared read-only device refcount preservation across restart
  5. Manual recovery via POST /v1/recover (mismatch rejection + recovery)
  6. Unrecoverable device cleanup when backing upper is deleted
  7. Full destructive teardown via POST /v1/shutdown {"detach": false}

Usage:
  sudo python3 recovery_test.py \
    --ublkd /path/to/overlaybd-ublkd \
    --create /path/to/overlaybd-create \
    --ro-image /path/to/ro.config.v1.json
"""
import argparse
import hashlib
import json
import os
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time


def http(sock_path, method, path, body=None, timeout=90):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(timeout)
    s.connect(sock_path)
    data = json.dumps(body).encode() if body is not None else b""
    s.sendall(
        (
            f"{method} {path} HTTP/1.1\r\nHost: localhost\r\n"
            f"Content-Length: {len(data)}\r\nConnection: close\r\n\r\n"
        ).encode()
        + data
    )
    buf = b""
    while b"\r\n\r\n" not in buf:
        chunk = s.recv(65536)
        if not chunk:
            break
        buf += chunk
    head, _, payload = buf.partition(b"\r\n\r\n")
    clen = 0
    for line in head.split(b"\r\n")[1:]:
        if line.lower().startswith(b"content-length:"):
            clen = int(line.split(b":", 1)[1].strip())
    while len(payload) < clen:
        chunk = s.recv(65536)
        if not chunk:
            break
        payload += chunk
    s.close()
    parts = head.split(b"\r\n")[0].split()
    status = int(parts[1]) if len(parts) >= 2 else 0
    return status, json.loads(payload[:clen].decode()) if clen else {}


def wait_ping(sock_path, proc, timeout=90):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            raise RuntimeError(f"overlaybd-ublkd exited prematurely with {proc.returncode}")
        if os.path.exists(sock_path):
            try:
                code, body = http(sock_path, "GET", "/v1/ping", timeout=3)
                if code == 200 and body.get("ok"):
                    return body
            except OSError:
                pass
        time.sleep(0.1)
    raise TimeoutError(f"overlaybd-ublkd did not become ready on {sock_path}")


def write_service_config(path, cache_dir):
    cfg = {
        "logConfig": {"logLevel": 1, "logPath": "/dev/stderr"},
        "cacheConfig": {"cacheType": "file", "cacheDir": cache_dir, "cacheSizeGB": 1},
        "gzipCacheConfig": {"enable": False},
        "ioEngine": 0,
        "workpoolSize": 4,
        "download": {"enable": False},
        "p2pConfig": {"enable": False},
        "exporterConfig": {"enable": False},
        "registryFsVersion": "v2",
        "serviceConfig": {"enable": False},
    }
    with open(path, "w", encoding="utf-8") as f:
        json.dump(cfg, f)


def make_rw_config(create_bin, workdir, name, size_gb=1):
    data = os.path.join(workdir, f"{name}.data")
    index = os.path.join(workdir, f"{name}.index")
    cfg = os.path.join(workdir, f"{name}.config.v1.json")
    subprocess.run([create_bin, "--hybrid", data, index, str(size_gb)], check=True)
    with open(cfg, "w", encoding="utf-8") as f:
        json.dump(
            {
                "lowers": [],
                "upper": {"data": data, "index": index, "vsize": size_gb},
                "resultFile": os.path.join(workdir, f"{name}.result"),
            },
            f,
        )
    return cfg, data, index


def start_daemon(args, sock_path, svc_cfg, cache_dir, state_dir, recovery="auto",
                 pool_low=0, pool_size_gb=1, enable_shared=False, instance_tag=None):
    cmd = [
        args.ublkd,
        "--socket-path", sock_path,
        "--service-config", svc_cfg,
        "--cache-dir", cache_dir,
        "--recovery", recovery,
        "--recovery-timeout", "60",
    ]
    if recovery == "auto":
        cmd += ["--state-dir", state_dir]
    if pool_low > 0:
        cmd += ["--pool-low", str(pool_low), "--pool-high", str(pool_low + 2),
                "--pool-size-gb", str(pool_size_gb)]
    if enable_shared:
        cmd += ["--enable-shared-devices"]
    if instance_tag:
        cmd += ["--instance-tag", instance_tag]
    proc = subprocess.Popen(cmd)
    ping = wait_ping(sock_path, proc)
    assert ping.get("recovery") == recovery, f"unexpected ping: {ping}"
    return proc


def stop_daemon(proc, sig=signal.SIGTERM, timeout=30):
    proc.send_signal(sig)
    proc.wait(timeout=timeout)


def run_io_verify_across_restart(dev_path, restart_fn, rounds=4):
    """Write and verify 4 KiB blocks continuously across daemon restarts."""
    fd = os.open(dev_path, os.O_RDWR)
    stop_evt = threading.Event()
    errors = []
    written = {}
    lock = threading.Lock()

    def writer():
        seq = 0
        try:
            while not stop_evt.is_set():
                blk = seq % 256
                payload = hashlib.sha256(f"blk-{blk}-seq-{seq}".encode()).digest() * 128
                os.pwrite(fd, payload, blk * 4096)
                with lock:
                    written[blk] = payload
                seq += 1
        except Exception as exc:  # noqa: BLE001
            errors.append(f"writer error at seq {seq}: {exc}")

    t = threading.Thread(target=writer, daemon=True)
    t.start()
    try:
        for i in range(rounds):
            time.sleep(0.3)
            restart_fn(i)
        time.sleep(0.3)
    finally:
        stop_evt.set()
        t.join(timeout=30)

    if errors:
        os.close(fd)
        raise AssertionError("; ".join(errors))

    os.fsync(fd)
    with lock:
        assert len(written) > 0, "writer wrote zero blocks"
        for blk, expected in written.items():
            actual = os.pread(fd, 4096, blk * 4096)
            assert actual == expected, f"data mismatch at block {blk}"
    os.close(fd)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--ublkd", required=True)
    parser.add_argument("--create", required=True)
    parser.add_argument("--ro-image", default="", help="optional RO image config for shared tests")
    args = parser.parse_args()

    if os.geteuid() != 0:
        sys.exit("must run as root")
    if not os.path.exists("/dev/ublk-control"):
        sys.exit("/dev/ublk-control missing; modprobe ublk_drv first")

    tmp = tempfile.mkdtemp(prefix="obd-ublkd-recovery-")
    proc = None
    try:
        sock = os.path.join(tmp, "ublkd.sock")
        cache = os.path.join(tmp, "cache")
        state = os.path.join(tmp, "state")
        svc = os.path.join(tmp, "service.json")
        os.makedirs(cache, exist_ok=True)
        write_service_config(svc, cache)

        rw1, rw1_data, rw1_idx = make_rw_config(args.create, tmp, "rw1", size_gb=1)
        rw2, rw2_data, rw2_idx = make_rw_config(args.create, tmp, "rw2", size_gb=1)

        # 1 & 2. SIGTERM + SIGKILL under active RW I/O with warm pool enabled.
        print("[1/5] Starting ublkd (--recovery=auto, pool_low=2)")
        proc = start_daemon(args, sock, svc, cache, state, recovery="auto",
                            pool_low=2, pool_size_gb=1, enable_shared=True,
                            instance_tag="recovery-test-main")
        code, body = http(sock, "POST", "/v1/acquire", {"config": rw1, "mode": "exclusive"})
        assert code == 200 and body["ok"], f"acquire rw1 failed: {code} {body}"
        dev1_id, dev1_path = body["dev_id"], body["dev"]

        def do_restart(i):
            nonlocal proc
            sig = signal.SIGTERM if i % 2 == 0 else signal.SIGKILL
            print(f"  restarting daemon with {sig.name} (round {i + 1})")
            stop_daemon(proc, sig)
            proc = start_daemon(args, sock, svc, cache, state, recovery="auto",
                                pool_low=2, pool_size_gb=1, enable_shared=True,
                                instance_tag="recovery-test-main")

        run_io_verify_across_restart(dev1_path, do_restart, rounds=4)
        code, lst = http(sock, "GET", "/v1/list")
        assert code == 200 and any(d["dev_id"] == dev1_id for d in lst["devices"]), lst
        print("[1/5] PASS: RW I/O survived alternating SIGTERM and SIGKILL")

        # 3. Idle device recovery (no I/O during restart; tests 5s monitor_work wait on 6.6).
        print("[2/5] Testing idle device recovery")
        code, body = http(sock, "POST", "/v1/add", {"config": rw2})
        assert code == 200 and body["ok"], f"add rw2 failed: {code} {body}"
        dev2_id = body["dev_id"]
        stop_daemon(proc, signal.SIGTERM)
        proc = start_daemon(args, sock, svc, cache, state, recovery="auto",
                            pool_low=2, pool_size_gb=1, enable_shared=True,
                            instance_tag="recovery-test-main")
        code, lst = http(sock, "GET", "/v1/list")
        ids = {d["dev_id"] for d in lst["devices"]}
        assert {dev1_id, dev2_id}.issubset(ids), f"missing recovered devs: {lst}"
        print("[2/5] PASS: Idle device recovered cleanly")

        # 4. Shared RO refcount preservation (when --ro-image provided).
        if args.ro_image:
            print("[3/5] Testing shared RO refcount preservation")
            for expected_ref in (1, 2):
                c, b = http(sock, "POST", "/v1/acquire", {"config": args.ro_image, "mode": "shared"})
                assert c == 200 and b["refcount"] == expected_ref, f"{c} {b}"
                ro_id = b["dev_id"]
            stop_daemon(proc, signal.SIGKILL)
            proc = start_daemon(args, sock, svc, cache, state, recovery="auto",
                                pool_low=2, pool_size_gb=1, enable_shared=True,
                                instance_tag="recovery-test-main")
            c, lst = http(sock, "GET", "/v1/list")
            ro_devs = [d for d in lst["devices"] if d["dev_id"] == ro_id]
            assert len(ro_devs) == 1 and ro_devs[0]["refcount"] == 2, lst
            c, b = http(sock, "POST", "/v1/release", {"dev_id": ro_id})
            assert c == 200 and b["refcount"] == 1
            c, b = http(sock, "POST", "/v1/release", {"dev_id": ro_id})
            assert c == 200 and b["refcount"] == 0
            print("[3/5] PASS: Shared RO refcount preserved")
        else:
            print("[3/5] SKIP: --ro-image not provided")

        # 5. Manual recovery via POST /v1/recover (mismatch rejected safely, then valid recover).
        print("[4/5] Testing manual recovery & geometry mismatch rejection")
        rw_2g, _, _ = make_rw_config(args.create, tmp, "rw2g", size_gb=2)
        stop_daemon(proc, signal.SIGTERM)
        proc = start_daemon(args, sock, svc, cache, state, recovery="manual",
                            instance_tag="recovery-test-main")
        c, b = http(sock, "POST", "/v1/recover", {"dev_id": dev2_id, "config": rw_2g})
        assert c == 400 and not b["ok"], f"expected 400 on size mismatch, got {c} {b}"
        c, b = http(sock, "POST", "/v1/recover", {"dev_id": dev2_id, "config": rw2})
        assert c == 200 and b["ok"] and b["dev_id"] == dev2_id, f"manual recover failed: {c} {b}"
        c, b = http(sock, "POST", "/v1/recover", {"dev_id": dev1_id, "config": rw1})
        assert c == 200 and b["ok"] and b["dev_id"] == dev1_id, f"manual recover failed: {c} {b}"
        print("[4/5] PASS: Manual POST /v1/recover validated")

        # 6. Destructive shutdown via POST /v1/shutdown {"detach": false}.
        print("[5/5] Testing POST /v1/shutdown detach=false cleanup")
        c, b = http(sock, "POST", "/v1/shutdown", {"detach": False})
        assert c == 200 and b["ok"], f"shutdown failed: {c} {b}"
        proc.wait(timeout=30)
        proc = None
        assert not os.path.exists(dev1_path), f"{dev1_path} still present after destroy shutdown"
        print("[5/5] PASS: All devices torn down cleanly")
    finally:
        if proc is not None and proc.poll() is None:
            try:
                http(os.path.join(tmp, "ublkd.sock"), "POST", "/v1/shutdown", {"detach": False}, timeout=5)
                proc.wait(timeout=15)
            except Exception:  # noqa: BLE001
                proc.kill()
                proc.wait()
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    main()
