"""End-to-end TLS/HTTP test for RPCN protocol 34, GetTss (cmd 66) and OEL HTTP TSS fallback.
Run from a Windows developer shell: python tests/test-rpcn-tss.py CLANG
"""
import hashlib
import http.server
import shutil
import socket
import ssl
import struct
import subprocess
import sys
import tempfile
import threading
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CLANG = sys.argv[1] if len(sys.argv) > 1 else "clang"

PROBE_C = r"""
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include "config.h"
#include "rpcn.h"

void p2p_start(uintptr_t tcp, uint64_t user, const char* npid) { (void)tcp; (void)user; (void)npid; }
void p2p_tick(void) {}
void p2p_stop(void) {}
void signaling_helper(const uint8_t* data, size_t size) { (void)data; (void)size; }

static enum RpcnStatus wait_status(void) {
    for (int i = 0; i < 400; i++) {
        enum RpcnStatus s = rpcn_status();
        if (s == RPCN_ONLINE || s == RPCN_FAILED) return s;
        Sleep(10);
    }
    return rpcn_status();
}

int main(int argc, char** argv) {
    assert(argc >= 2);
    const char* mode = argv[1];
    assert(config_load());
    rpcn_start();
    enum RpcnStatus st = wait_status();
    if (!strcmp(mode, "reject32")) {
        assert(st == RPCN_FAILED);
        printf("reject32 OK\n");
        return 0;
    }
    assert(st == RPCN_ONLINE);
    uint8_t* data = NULL;
    uint32_t size = 0;
    uint64_t mtime = 0;

    assert(rpcn_get_tss("NPWR04428_00", 20, 0, &data, &size, &mtime) == RPCN_TSS_OK);
    assert(size == 9 && memcmp(data, "TSS34-S20", 9) == 0);
    assert(mtime == 63912345678900000ull);
    free(data);

    assert(rpcn_get_tss("NPWR04428_00", 20, mtime, &data, &size, &mtime) == RPCN_TSS_NOT_MODIFIED);
    assert(!data && !size);

    assert(rpcn_get_tss("NPWR04428_00", 15, 0, &data, &size, &mtime) == RPCN_TSS_NOT_FOUND);
    assert(!data && !size);

    assert(rpcn_http_tss("NPWR04428_00", 15, &data, &size, &mtime) == RPCN_TSS_OK);
    assert(size == 10 && memcmp(data, "HTTP-TSS15", 10) == 0);
    assert(mtime != 0);
    free(data);

    assert(rpcn_http_tss("NPWR04428_00", 99, &data, &size, &mtime) == RPCN_TSS_NOT_FOUND);
    printf("proto34 + GetTss + HTTP TSS OK\n");
    return 0;
}
"""


def find_openssl():
    for cand in (shutil.which("openssl"), r"C:\Program Files\Git\usr\bin\openssl.exe"):
        if cand and Path(cand).is_file():
            return cand
    raise RuntimeError("openssl not found")


def recv_exact(sock, n):
    out = bytearray()
    while len(out) < n:
        chunk = sock.recv(n - len(out))
        if not chunk:
            return None
        out.extend(chunk)
    return bytes(out)


def serve_rpcn(listener, ssl_ctx, protocol, stop_event):
    listener.settimeout(0.2)
    while not stop_event.is_set():
        try:
            raw, _ = listener.accept()
        except socket.timeout:
            continue
        except OSError:
            break
        try:
            with ssl_ctx.wrap_socket(raw, server_side=True) as conn:
                conn.settimeout(5.0)
                conn.sendall(struct.pack("<BHIQI", 3, 0, 19, 0, protocol))
                while not stop_event.is_set():
                    hdr = recv_exact(conn, 15)
                    if not hdr:
                        break
                    ptype, cmd, length, req_id = struct.unpack("<BHIQ", hdr)
                    body = recv_exact(conn, length - 15) if length > 15 else b""
                    if body is None:
                        break
                    if cmd == 0:  # Login
                        reply = b"\x00TestUser\x00https://example.invalid/a\x00" + struct.pack("<Q", 42)
                    elif cmd == 37:  # GetNetworkTime
                        reply = b"\x00" + struct.pack("<Q", 63912345678900000)
                    elif cmd == 66:  # GetTss (protocol 34)
                        assert len(body) == 24
                        com_id = body[:12]
                        slot, ts = struct.unpack("<iQ", body[12:24])
                        assert com_id == b"NPWR04428_00"
                        mtime = 63912345678900000
                        if slot == 20:
                            if ts and mtime <= ts:
                                reply = bytes([32])  # CondFail
                            else:
                                payload = b"TSS34-S20"
                                reply = b"\x00" + struct.pack("<QI", mtime, len(payload)) + payload
                        else:
                            reply = bytes([26])  # NotFound
                    else:
                        reply = bytes([2])
                    conn.sendall(struct.pack("<BHIQ", 1, cmd, 15 + len(reply), req_id) + reply)
        except Exception:
            pass


class TssHttpHandler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        if self.path == "/tss/NPWR04428_00/NPWR04428_00-15.tss":
            data = b"HTTP-TSS15"
            self.send_response(200)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)
        else:
            self.send_response(404)
            self.end_headers()

    def log_message(self, fmt, *args):
        pass


def main():
    openssl = find_openssl()
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        probe_c = work / "probe.c"
        probe_exe = work / "probe.exe"
        probe_c.write_text(PROBE_C, encoding="utf-8")
        subprocess.run([
            CLANG, "-O2", "-I", str(ROOT / "gen"),
            str(probe_c),
            str(ROOT / "gen/rpcn.c"),
            str(ROOT / "gen/rpcn_password.c"),
            str(ROOT / "gen/config.c"),
            "-lws2_32", "-lsecur32", "-lcrypt32", "-lbcrypt",
            "-o", str(probe_exe),
        ], check=True)

        cert = work / "cert.pem"
        key = work / "key.pem"
        subprocess.run([
            openssl, "req", "-x509", "-newkey", "rsa:2048",
            "-keyout", str(key), "-out", str(cert),
            "-days", "1", "-nodes", "-subj", "/CN=127.0.0.1",
        ], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        cert_sha = hashlib.sha256(ssl.PEM_cert_to_DER_cert(cert.read_text())).hexdigest()

        ssl_ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ssl_ctx.maximum_version = ssl.TLSVersion.TLSv1_2
        ssl_ctx.load_cert_chain(certfile=str(cert), keyfile=str(key))

        for mode, proto in (("proto34", 34), ("reject32", 32)):
            listener = None
            httpd = None
            for base_port in range(44100, 44200, 4):
                s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
                try:
                    s.bind(("127.0.0.1", base_port))
                    s.listen(4)
                    if mode == "proto34":
                        httpd = http.server.ThreadingHTTPServer(("127.0.0.1", base_port + 2), TssHttpHandler)
                    listener = s
                    port = base_port
                    break
                except OSError:
                    s.close()
                    if httpd:
                        httpd.server_close()
                        httpd = None
            assert listener is not None

            stop_event = threading.Event()
            rpcn_thread = threading.Thread(target=serve_rpcn, args=(listener, ssl_ctx, proto, stop_event), daemon=True)
            rpcn_thread.start()
            http_thread = None
            if httpd:
                http_thread = threading.Thread(target=httpd.serve_forever, daemon=True)
                http_thread.start()

            try:
                run_dir = work / mode
                run_dir.mkdir()
                exe_copy = run_dir / "probe.exe"
                shutil.copy2(probe_exe, exe_copy)
                (run_dir / "config.ini").write_text(
                    f"[RPCN]\nHost = 127.0.0.1\nPort = {port}\nNpId = TestUser\nPassword = secret\nCertSha256 = {cert_sha}\n",
                    encoding="utf-8",
                )
                subprocess.run([str(exe_copy), mode], cwd=run_dir, check=True, timeout=15)
            finally:
                stop_event.set()
                listener.close()
                rpcn_thread.join(timeout=2)
                if httpd:
                    httpd.shutdown()
                    httpd.server_close()
                    http_thread.join(timeout=2)

    print("All RPCN protocol 34 and TSS tests passed.")


if __name__ == "__main__":
    main()
