#!/usr/bin/env python3
"""
android_deploy_server.py — 安卓手机端调试部署服务
- 同时监听 0.0.0.0:8765 (HTTP，供本机、局域网及 HTTPS 公网隧道转发)
- 自动使用 cryptography 生成本地 Root CA + 局域网 IP SAN 证书，同时监听 0.0.0.0:8443 (局域网 HTTPS)
- 访问 /ca.crt 可在安卓手机上一键下载安装本地根证书（离线无外网环境下亦可使用 Web Bluetooth）
"""

from __future__ import annotations

import datetime
import http.server
import ipaddress
import socket
import ssl
import threading
from pathlib import Path

from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import rsa
from cryptography.x509.oid import ExtendedKeyUsageOID, NameOID

ROOT_DIR = Path(__file__).resolve().parent.parent
WEB_DIR = ROOT_DIR / "web"
CERT_DIR = ROOT_DIR / "output" / "certs"


def detect_lan_ips() -> list[str]:
    ips: set[str] = {"127.0.0.1"}
    try:
        hostname = socket.gethostname()
        for info in socket.getaddrinfo(hostname, None, socket.AF_INET):
            ip = info[4][0]
            if not ip.startswith("169.254."):
                ips.add(ip)
    except OSError:
        pass
    try:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            s.connect(("8.8.8.8", 80))
            ips.add(s.getsockname()[0])
    except OSError:
        pass
    return sorted(ips)


def ensure_local_ca_and_cert(ips: list[str]) -> tuple[Path, Path, Path]:
    CERT_DIR.mkdir(parents=True, exist_ok=True)
    ca_crt_path = CERT_DIR / "miaopaper_local_ca.crt"
    ca_key_path = CERT_DIR / "miaopaper_local_ca.key"
    srv_crt_path = CERT_DIR / "server.crt"
    srv_key_path = CERT_DIR / "server.key"

    now = datetime.datetime.now(datetime.timezone.utc)

    if ca_crt_path.exists() and ca_key_path.exists():
        ca_key = serialization.load_pem_private_key(ca_key_path.read_bytes(), password=None)
        ca_cert = x509.load_pem_x509_certificate(ca_crt_path.read_bytes())
    else:
        ca_key = rsa.generate_private_key(public_exponent=65537, key_size=2048)
        subject = issuer = x509.Name([
            x509.NameAttribute(NameOID.ORGANIZATION_NAME, "Miaopaper E2 Local Dev CA"),
            x509.NameAttribute(NameOID.COMMON_NAME, "Miaopaper E2 Local Root CA"),
        ])
        ca_cert = (
            x509.CertificateBuilder()
            .subject_name(subject)
            .issuer_name(issuer)
            .public_key(ca_key.public_key())
            .serial_number(x509.random_serial_number())
            .not_valid_before(now - datetime.timedelta(days=1))
            .not_valid_after(now + datetime.timedelta(days=3650))
            .add_extension(x509.BasicConstraints(ca=True, path_length=None), critical=True)
            .sign(ca_key, hashes.SHA256())
        )
        ca_key_path.write_bytes(
            ca_key.private_bytes(
                serialization.Encoding.PEM,
                serialization.PrivateFormat.TraditionalOpenSSL,
                serialization.NoEncryption(),
            )
        )
        ca_crt_path.write_bytes(ca_cert.public_bytes(serialization.Encoding.PEM))

    # 每次启动为当前局域网 IP 签发服务端证书
    srv_key = rsa.generate_private_key(public_exponent=65537, key_size=2048)
    san_entries: list[x509.GeneralName] = [x509.DNSName("localhost")]
    for ip_str in ips:
        try:
            san_entries.append(x509.IPAddress(ipaddress.ip_address(ip_str)))
        except ValueError:
            pass

    srv_subject = x509.Name([
        x509.NameAttribute(NameOID.ORGANIZATION_NAME, "Miaopaper E2 Web Console"),
        x509.NameAttribute(NameOID.COMMON_NAME, ips[-1] if ips else "localhost"),
    ])
    srv_cert = (
        x509.CertificateBuilder()
        .subject_name(srv_subject)
        .issuer_name(ca_cert.subject)
        .public_key(srv_key.public_key())
        .serial_number(x509.random_serial_number())
        .not_valid_before(now - datetime.timedelta(days=1))
        .not_valid_after(now + datetime.timedelta(days=825))
        .add_extension(x509.SubjectAlternativeName(san_entries), critical=False)
        .add_extension(x509.ExtendedKeyUsage([ExtendedKeyUsageOID.SERVER_AUTH]), critical=False)
        .sign(ca_key, hashes.SHA256())
    )
    srv_key_path.write_bytes(
        srv_key.private_bytes(
            serialization.Encoding.PEM,
            serialization.PrivateFormat.TraditionalOpenSSL,
            serialization.NoEncryption(),
        )
    )
    srv_crt_path.write_bytes(srv_cert.public_bytes(serialization.Encoding.PEM))

    # 同步拷贝一份根证书到 web/ca.crt 方便手机直接下载
    (WEB_DIR / "ca.crt").write_bytes(ca_crt_path.read_bytes())
    return ca_crt_path, srv_crt_path, srv_key_path


class ConsoleRequestHandler(http.server.SimpleHTTPRequestHandler):
    def __init__(self, *args, **kwargs):
        super().__init__(*args, directory=str(WEB_DIR), **kwargs)

    def end_headers(self):
        self.send_header("Cache-Control", "no-cache")
        if self.path.endswith(".crt"):
            self.send_header("Content-Type", "application/x-x509-ca-cert")
        super().end_headers()


class ThreadedHTTPServer(http.server.ThreadingHTTPServer):
    daemon_threads = True


def main() -> None:
    ips = detect_lan_ips()
    _, srv_crt, srv_key = ensure_local_ca_and_cert(ips)

    http_srv = ThreadedHTTPServer(("0.0.0.0", 8765), ConsoleRequestHandler)
    https_srv = ThreadedHTTPServer(("0.0.0.0", 8443), ConsoleRequestHandler)

    ssl_ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ssl_ctx.load_cert_chain(certfile=str(srv_crt), keyfile=str(srv_key))
    https_srv.socket = ssl_ctx.wrap_socket(https_srv.socket, server_side=True)

    print("============================================================", flush=True)
    print("  Miaopaper E2 安卓/电脑双模控制台服务已启动！", flush=True)
    for ip in ips:
        print(f"  - HTTP  地址: http://{ip}:8765", flush=True)
        print(f"  - HTTPS 地址: https://{ip}:8443", flush=True)
    print("============================================================", flush=True)

    t = threading.Thread(target=https_srv.serve_forever, daemon=True)
    t.start()
    http_srv.serve_forever()


if __name__ == "__main__":
    main()
