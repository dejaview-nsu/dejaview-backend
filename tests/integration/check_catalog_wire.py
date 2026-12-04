import http.server
import os
import signal
import socket
import subprocess
import threading
import time
import urllib.error
import urllib.request


class Storage(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def do_GET(self):
        sizes = {"/catalog-images/w500/poster.jpg", "/catalog-images/w185/actor.jpg"}
        if self.path not in sizes or not self.headers.get("Authorization", "").startswith("AWS4"):
            self.send_response(404)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        image = b"wire-test-image-bytes"
        self.send_response(200)
        self.send_header("Content-Type", "image/jpeg")
        self.send_header("Content-Length", str(len(image)))
        self.end_headers()
        self.wfile.write(image)


with http.server.ThreadingHTTPServer(("127.0.0.1", 0), Storage) as storage:
    threading.Thread(target=storage.serve_forever, daemon=True).start()
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        test_port = listener.getsockname()[1]
    environment = dict(
        os.environ,
        POSTGRES_URL=os.environ["TEST_DATABASE_URL"],
        APP_URL=f"http://127.0.0.1:{test_port}",
        API_URL=f"http://127.0.0.1:{test_port}",
        SMTP_URL="smtp://127.0.0.1:1025",
        SMTP_FROM="local@example.test",
        MINIO_ENDPOINT=f"127.0.0.1:{storage.server_port}",
        MINIO_ROOT_USER="test-only",
        MINIO_ROOT_PASSWORD="test-only",
        MINIO_CATALOG_BUCKET="catalog-images",
        PORT=str(test_port),
    )
    process = subprocess.Popen([os.environ.get("TEST_BACKEND_EXE", "./build/dejaview-backend")],
                               env=environment)
    url = f"http://127.0.0.1:{test_port}"
    try:
        for _ in range(80):
            try:
                urllib.request.urlopen(url + "/health", timeout=1).close()
                break
            except urllib.error.URLError:
                if process.poll() is not None:
                    raise
                time.sleep(0.1)
        else:
            raise RuntimeError("Backend health timeout")
        for prefix, path in (("/api/v1/media", "/w500/poster.jpg"),
                             ("/API/V1/MEDIA", "/w185/actor.jpg")):
            request = urllib.request.Request(url + prefix + path,
                                             headers={"Cookie": "dv_session=stale-test-value"})
            with urllib.request.urlopen(request, timeout=5) as response:
                assert response.status == 200 and response.geturl() == request.full_url
                assert response.headers["Content-Type"] == "image/jpeg", response.headers
                assert response.headers["X-Content-Type-Options"] == "nosniff", response.headers
                assert "Set-Cookie" not in response.headers, response.headers
                data = response.read()
                assert response.headers["Content-Length"] == str(len(data))
                assert data == b"wire-test-image-bytes"
                print("PASS", path, response.status, response.headers["Content-Type"], len(data))
    finally:
        process.send_signal(signal.SIGTERM)
        process.wait(timeout=10)
