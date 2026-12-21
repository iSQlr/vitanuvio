"""Run with python3 tests/test_live_download.py (requires ffmpeg, cc and libcurl)."""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import subprocess
import tempfile
import threading

root = Path(__file__).resolve().parents[1]
requests = []
overlap = threading.Event()


class Origin(BaseHTTPRequestHandler):
    def do_GET(self):
        name = self.path[1:]
        if name not in {"live.m3u8", "live0.ts", "live1.ts", "live2.ts", "live3.ts"}:
            self.send_error(404)
            return
        data = (work / name).read_bytes()
        offset = int(self.headers.get("Range", "bytes=0-")[6:].split("-")[0])
        requests.append((name, offset))
        if name == "live1.ts":
            overlap.set()
        if name == "live2.ts" and requests.count((name, 0)) <= 2:
            self.send_error(502)
            return
        self.send_response(206 if offset else 200)
        if offset:
            self.send_header("Content-Range", f"bytes {offset}-{len(data)-1}/{len(data)}")
        self.send_header("Content-Length", str(len(data) - offset))
        self.end_headers()
        if name == "live0.ts" and not offset:
            self.wfile.write(data[:50000])
            overlap.wait(2)
            requests.append(("disconnect", 0))
            return
        self.wfile.write(data[offset:])


with tempfile.TemporaryDirectory() as directory:
    work = Path(directory)
    core = "common media es ts hls reader aes128 dash xml fmp4".split()
    subprocess.run(["cc", "-Isrc/core", "tests/media_probe.c",
                    *(f"src/core/{unit}.c" for unit in core),
                    "src/platform/net_desktop.c", "-lcurl", "-lpthread",
                    "-o", work / "probe"], cwd=root, check=True)
    subprocess.run(["ffmpeg", "-loglevel", "error", "-f", "lavfi", "-i",
                    "testsrc2=size=320x180:rate=25", "-f", "lavfi", "-i", "sine",
                    "-t", "8", "-c:v", "libx264", "-preset", "ultrafast", "-g", "50",
                    "-c:a", "aac", "-hls_time", "2", "-hls_flags", "omit_endlist",
                    "live.m3u8"], cwd=work, check=True)
    with ThreadingHTTPServer(("127.0.0.1", 0), Origin) as server:
        threading.Thread(target=server.serve_forever, daemon=True).start()
        try:
            url = f"http://127.0.0.1:{server.server_port}/live.m3u8"
            output = subprocess.check_output(["./probe", url, "5"], cwd=work,
                                             timeout=15, text=True)
        finally:
            server.shutdown()
    print(output)
    assert requests.index(("live1.ts", 0)) < requests.index(("disconnect", 0))
    assert ("live0.ts", 50000) in requests
    assert requests.count(("live2.ts", 0)) >= 3
    assert "bad 0" in output and "video 200 packets" in output

    # Longer segments must finish their initial burst before speculation.
    requests.clear()
    overlap.clear()
    subprocess.run(["ffmpeg", "-loglevel", "error", "-y", "-f", "lavfi", "-i",
                    "testsrc2=size=320x180:rate=25", "-f", "lavfi", "-i", "sine",
                    "-t", "12", "-c:v", "libx264", "-preset", "ultrafast", "-g", "150",
                    "-c:a", "aac", "-hls_time", "6", "-hls_flags", "omit_endlist",
                    "live.m3u8"], cwd=work, check=True)
    with ThreadingHTTPServer(("127.0.0.1", 0), Origin) as server:
        threading.Thread(target=server.serve_forever, daemon=True).start()
        try:
            url = f"http://127.0.0.1:{server.server_port}/live.m3u8"
            output = subprocess.check_output(["./probe", url, "5"], cwd=work,
                                             timeout=15, text=True)
        finally:
            server.shutdown()
    print(output)
    assert requests.index(("live0.ts", 50000)) < requests.index(("live1.ts", 0))
    assert "bad 0" in output and "video 300 packets" in output
