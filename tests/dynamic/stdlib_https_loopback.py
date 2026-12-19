"""Self-contained loopback 127.0.0.1 differential test for unmodified ssl.SSLSocket, http.client.HTTPSConnection, and urllib.request."""
import http.client
import os
import socket
import ssl
import tempfile
import urllib.request

CERT_PEM = """-----BEGIN CERTIFICATE-----
MIIB8DCCAZWgAwIBAgIUarLZbSm2HXkEVeR3NU+E8stHWl4wCgYIKoZIzj0EAwIw
NzELMAkGA1UEBhMCVVMxFDASBgNVBAoMC0Nhbm9weSBUZXN0MRIwEAYDVQQDDAls
b2NhbGhvc3QwIBcNMjYxMjE5MTkxNTM1WhgPMjA3NjEyMDYxOTE1MzVaMDcxCzAJ
BgNVBAYTAlVTMRQwEgYDVQQKDAtDYW5vcHkgVGVzdDESMBAGA1UEAwwJbG9jYWxo
b3N0MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAEfszoZCCN7pQ+9ekSZICwFTMM
5Xa/at0MqGzYahzInMqybGZvJK5OnOanSehmvFqtTYcPrtRIjli5aUzavMq1yqN9
MHswHQYDVR0OBBYEFFLPgUVgN+1DYOAS6PWVfZLOGWuwMA8GA1UdEwEB/wQFMAMB
Af8wDgYDVR0PAQH/BAQDAgKEMB0GA1UdJQQWMBQGCCsGAQUFBwMBBggrBgEFBQcD
AjAaBgNVHREEEzARgglsb2NhbGhvc3SHBH8AAAEwCgYIKoZIzj0EAwIDSQAwRgIh
APk2yJBHBrx+KrMBo0lusfvAtw0AnaFJrm1KdmUSGHkvAiEA/Q2yqT0rjYN61fMQ
m7pASTOHG/upqberDCRxkzclvrI=
-----END CERTIFICATE-----
"""

KEY_PEM = """-----BEGIN PRIVATE KEY-----
MIGHAgEAMBMGByqGSM49AgEGCCqGSM49AwEHBG0wawIBAQQg2VcuORo70RonPM1H
4zajlVcMxiq6S+00Cjiav2mZEdShRANCAAR+zOhkII3ulD716RJkgLAVMwzldr9q
3QyobNhqHMicyrJsZm8krk6c5qdJ6Ga8Wq1Nhw+u1EiOWLlpTNq8yrXK
-----END PRIVATE KEY-----
"""

def serve(srv, sctx):
    # Request 1: raw TLS socket echo
    conn, _ = srv.accept()
    with sctx.wrap_socket(conn, server_side=True) as tls:
        data = tls.recv(1024)
        tls.sendall(b"ECHO:" + data)

    # Request 2 & 3: HTTP/1.1 GET (HTTPSConnection) + GET (urllib.request)
    for _ in range(2):
        conn, _ = srv.accept()
        with sctx.wrap_socket(conn, server_side=True) as tls:
            raw = b""
            while b"\r\n\r\n" not in raw:
                chunk = tls.recv(4096)
                if not chunk:
                    break
                raw += chunk
            first_line = raw.split(b"\r\n", 1)[0].decode("ascii")
            path = first_line.split(" ")[1]
            body = ("hello from canopy tls " + path).encode("utf-8")
            resp = (
                "HTTP/1.1 200 OK\r\n"
                "Content-Type: text/plain\r\n"
                "X-Canopy-TLS: active\r\n"
                f"Content-Length: {len(body)}\r\n"
                "Connection: close\r\n"
                "\r\n"
            ).encode("ascii") + body
            tls.sendall(resp)
    srv.close()

def main():
    td = tempfile.mkdtemp(prefix="canopy_https_loop_")
    cert_path = os.path.join(td, "cert.pem")
    key_path = os.path.join(td, "key.pem")
    try:
        with open(cert_path, "w") as f:
            f.write(CERT_PEM)
        with open(key_path, "w") as f:
            f.write(KEY_PEM)

        sctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        sctx.load_cert_chain(cert_path, key_path)
        sctx.set_alpn_protocols(["http/1.1"])

        cctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        cctx.load_verify_locations(cadata=CERT_PEM)
        cctx.set_alpn_protocols(["http/1.1"])

        srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", 0))
        srv.listen(8)
        port = srv.getsockname()[1]

        pid = os.fork()
        if pid == 0:
            try:
                serve(srv, sctx)
            finally:
                os._exit(0)
        srv.close()

        # 1. Direct ssl.SSLSocket loopback
        raw_cli = socket.create_connection(("127.0.0.1", port), timeout=5.0)
        with cctx.wrap_socket(raw_cli, server_hostname="localhost") as ss:
            ss.sendall(b"canopy-tls")
            reply = ss.recv(1024)
            print("sslsocket:", reply, ss.version(), ss.selected_alpn_protocol(), ss.getpeercert()["version"])

        # 2. Unmodified http.client.HTTPSConnection loopback
        hc = http.client.HTTPSConnection("127.0.0.1", port, context=cctx, timeout=5.0)
        hc.request("GET", "/hc-test")
        hresp = hc.getresponse()
        hbody = hresp.read()
        print("https_conn:", hresp.status, hresp.reason, hresp.getheader("X-Canopy-TLS"), hbody)
        hc.close()

        # 3. Unmodified urllib.request.urlopen loopback
        with urllib.request.urlopen(f"https://127.0.0.1:{port}/urllib-test", context=cctx, timeout=5.0) as uresp:
            ubody = uresp.read()
            print("urllib:", uresp.status, uresp.headers["X-Canopy-TLS"], ubody)

        _, status = os.waitpid(pid, 0)
        assert status == 0
        print("OK")
    finally:
        for p in (cert_path, key_path):
            if os.path.exists(p):
                os.unlink(p)
        os.rmdir(td)

main()
