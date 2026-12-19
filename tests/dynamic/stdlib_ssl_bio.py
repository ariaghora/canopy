"""Self-contained differential test for unmodified CPython 3.15.3 Lib/ssl.py + _ssl (MemoryBIO TLS 1.3 handshake)."""
import gc
import os
import ssl
import _ssl
import tempfile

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

# 1. Version, feature flags, OIDs, RAND, exception hierarchy
print("version:", ssl.OPENSSL_VERSION, ssl.OPENSSL_VERSION_INFO, ssl.OPENSSL_VERSION_NUMBER)
print("api:", _ssl._OPENSSL_API_VERSION)
print("flags:", ssl.HAS_SNI, ssl.HAS_ALPN, ssl.HAS_TLSv1_2, ssl.HAS_TLSv1_3, ssl.HAS_ECDH)
print("oids:", _ssl.txt2obj("1.3.6.1.5.5.7.3.1", False), _ssl.nid2obj(129))
print("purpose:", ssl.Purpose.SERVER_AUTH, ssl.Purpose.CLIENT_AUTH)
dvp = ssl.get_default_verify_paths()
print("dvp:", dvp.openssl_cafile_env, dvp.openssl_capath_env)
rb = ssl.RAND_bytes(32)
print("rand:", len(rb), ssl.RAND_status())

print("mro_cert_err:", issubclass(ssl.SSLCertVerificationError, ssl.SSLError),
      issubclass(ssl.SSLCertVerificationError, ValueError),
      issubclass(ssl.SSLError, OSError))
for exc_cls in (ssl.SSLZeroReturnError, ssl.SSLWantReadError, ssl.SSLWantWriteError,
                ssl.SSLSyscallError, ssl.SSLEOFError):
    assert issubclass(exc_cls, ssl.SSLError)

# 2. SSLContext config & invariants
ctx_chk = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
print("client_defaults:", ctx_chk.verify_mode == ssl.CERT_REQUIRED, ctx_chk.check_hostname,
      ctx_chk.minimum_version == ssl.TLSVersion.TLSv1_2)
try:
    ctx_chk.verify_mode = ssl.CERT_NONE
    print("ERR: should fail")
except ValueError:
    print("cert_none_guard: ok")
ctx_chk.check_hostname = False
ctx_chk.verify_mode = ssl.CERT_NONE
print("verify_none:", ctx_chk.verify_mode == ssl.CERT_NONE, ctx_chk.check_hostname)

# 3. Full TLS 1.3 MemoryBIO handshake + ALPN + cert verification + data + shutdown
def pump(c_in, c_out, s_in, s_out):
    moved = False
    d = c_out.read()
    if d:
        s_in.write(d)
        moved = True
    d = s_out.read()
    if d:
        c_in.write(d)
        moved = True
    return moved

def do_handshake_pair(c, s, c_in, c_out, s_in, s_out):
    for _ in range(30):
        c_done = False
        s_done = False
        try:
            c.do_handshake()
            c_done = True
        except ssl.SSLWantReadError:
            pass
        pump(c_in, c_out, s_in, s_out)
        try:
            s.do_handshake()
            s_done = True
        except ssl.SSLWantReadError:
            pass
        pump(c_in, c_out, s_in, s_out)
        if c_done and s_done:
            return
    raise RuntimeError("handshake did not complete")

td = tempfile.mkdtemp(prefix="canopy_ssl_bio_")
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
    sctx.minimum_version = ssl.TLSVersion.TLSv1_3
    sctx.maximum_version = ssl.TLSVersion.TLSv1_3

    cctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    cctx.load_verify_locations(cadata=CERT_PEM)
    cctx.set_alpn_protocols(["h2", "http/1.1"])
    cctx.minimum_version = ssl.TLSVersion.TLSv1_3
    cctx.maximum_version = ssl.TLSVersion.TLSv1_3

    c_in, c_out = ssl.MemoryBIO(), ssl.MemoryBIO()
    s_in, s_out = ssl.MemoryBIO(), ssl.MemoryBIO()
    c_obj = cctx.wrap_bio(c_in, c_out, server_hostname="localhost")
    s_obj = sctx.wrap_bio(s_in, s_out, server_side=True)
    do_handshake_pair(c_obj, s_obj, c_in, c_out, s_in, s_out)

    print("tls_version:", c_obj.version(), s_obj.version())
    print("alpn:", c_obj.selected_alpn_protocol(), s_obj.selected_alpn_protocol())
    print("cipher_proto:", c_obj.cipher()[1], c_obj.cipher()[2] >= 128)
    print("shared_ciphers_nonempty:", len(s_obj.shared_ciphers()) > 0)

    cert_dict = c_obj.getpeercert(binary_form=False)
    cert_der = c_obj.getpeercert(binary_form=True)
    print("cert_subject:", cert_dict["subject"])
    print("cert_san:", cert_dict["subjectAltName"])
    print("cert_version:", cert_dict["version"], "serial:", cert_dict["serialNumber"])
    print("cert_der_eq:", cert_der == ssl.PEM_cert_to_DER_cert(CERT_PEM))

    # Encrypted roundtrip + read into bytearray buffer
    n_w = c_obj.write(b"ping over TLS 1.3")
    pump(c_in, c_out, s_in, s_out)
    buf = bytearray(32)
    n_r = s_obj.read(len(buf), buf)
    print("server_got:", n_w, n_r, bytes(buf[:n_r]))

    s_obj.write(b"pong over TLS 1.3")
    pump(c_in, c_out, s_in, s_out)
    print("client_got:", c_obj.read(64))

    # Clean shutdown -> EOF returns b""
    try:
        c_obj.unwrap()
    except ssl.SSLWantReadError:
        pass
    pump(c_in, c_out, s_in, s_out)
    print("after_shutdown:", s_obj.read(16))

    # Wrong hostname -> SSLCertVerificationError
    c_in2, c_out2 = ssl.MemoryBIO(), ssl.MemoryBIO()
    s_in2, s_out2 = ssl.MemoryBIO(), ssl.MemoryBIO()
    c_bad = cctx.wrap_bio(c_in2, c_out2, server_hostname="wrong.example.com")
    s_bad = sctx.wrap_bio(s_in2, s_out2, server_side=True)
    try:
        do_handshake_pair(c_bad, s_bad, c_in2, c_out2, s_in2, s_out2)
        print("ERR: wrong hostname accepted")
    except ssl.SSLCertVerificationError:
        print("wrong_hostname_rejected: ok")

    # Ragged EOF -> SSLEOFError
    c_in3, c_out3 = ssl.MemoryBIO(), ssl.MemoryBIO()
    s_in3, s_out3 = ssl.MemoryBIO(), ssl.MemoryBIO()
    c3 = cctx.wrap_bio(c_in3, c_out3, server_hostname="localhost")
    s3 = sctx.wrap_bio(s_in3, s_out3, server_side=True)
    do_handshake_pair(c3, s3, c_in3, c_out3, s_in3, s_out3)
    s_in3.write_eof()
    print("bio_eof:", s_in3.eof)
    try:
        s3.read(16)
        print("ERR: ragged EOF did not raise")
    except ssl.SSLEOFError:
        print("ragged_eof: ok")

    # DER cadata loading + cert_store_stats
    cctx_der = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    cctx_der.load_verify_locations(cadata=cert_der)
    print("der_store:", cctx_der.cert_store_stats()["x509"] >= 1)
finally:
    for p in (cert_path, key_path):
        if os.path.exists(p):
            os.unlink(p)
    os.rmdir(td)

gc.collect()
print("OK")
