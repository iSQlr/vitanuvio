#!/usr/bin/env python3
"""PC-side HTTP(S) transcoder for VitaNuvio's /ping and /play API."""

import argparse
import os
import shutil
import subprocess
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, unquote, urlsplit


MAX_STREAM_URL = 16_384


def positive_int(value):
    number = int(value)
    if number < 1:
        raise argparse.ArgumentTypeError("must be greater than zero")
    return number


def split_stream_target(value):
    if not value or len(value) > MAX_STREAM_URL:
        raise ValueError("Missing or oversized stream URL")

    stream_url, has_headers, raw_headers = value.partition("|")
    parsed = urlsplit(stream_url)
    if parsed.scheme not in ("http", "https") or not parsed.netloc:
        raise ValueError("Only HTTP and HTTPS stream URLs are supported")

    headers = {}
    if has_headers:
        for field in raw_headers.split("&"):
            name, separator, raw_value = field.partition("=")
            normalized = name.lower()
            if not separator or normalized not in ("user-agent", "referer"):
                raise ValueError("Only User-Agent and Referer headers are supported")
            value = unquote(raw_value)
            value = "".join(ch for ch in value if ch >= " " and ch != "\x7f")
            if len(value) > 4096:
                raise ValueError("Stream header is too long")
            if value:
                headers["User-Agent" if normalized == "user-agent" else "Referer"] = value
    return stream_url, headers


def ffmpeg_command(config, stream_url, headers, start_ms=0):
    command = [
        config.ffmpeg,
        "-hide_banner", "-loglevel", "error", "-nostdin",
        "-rw_timeout", "15000000",
        "-reconnect", "1", "-reconnect_streamed", "1", "-reconnect_delay_max", "3",
    ]
    if headers:
        header_lines = "".join(f"{name}: {value}\r\n" for name, value in headers.items())
        command.extend(["-headers", header_lines])
    if start_ms:
        command.extend(["-ss", f"{start_ms / 1000:.3f}"])
    command.extend([
        "-i", stream_url,
        "-map", "0:v:0?", "-map", "0:a:0?",
        "-sn", "-dn",
        "-vf", (
            f"scale=w='min({config.max_width},iw)':h='min({config.max_height},ih)':"
            "force_original_aspect_ratio=decrease:force_divisible_by=2"
        ),
        "-c:v", "libx264", "-preset", config.preset, "-tune", "zerolatency",
        "-profile:v", "main", "-pix_fmt", "yuv420p",
        "-b:v", config.video_bitrate, "-maxrate", config.video_bitrate,
        "-bufsize", config.video_buffer,
        "-c:a", "aac", "-b:a", config.audio_bitrate, "-ac", "2", "-ar", "48000",
        "-mpegts_flags", "+resend_headers", "-muxdelay", "0", "-flush_packets", "1",
        "-f", "mpegts", "pipe:1",
    ])
    return command


class TranscodeServer(ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True

    def __init__(self, address, config):
        self.config = config
        self.stream_slots = threading.BoundedSemaphore(config.max_streams)
        super().__init__(address, TranscodeHandler)


class TranscodeHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.0"

    def log_message(self, _format, *_args):
        return

    def reply(self, status, message):
        body = message.encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "text/plain; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        try:
            request = urlsplit(self.path)
        except ValueError:
            self.reply(400, "Invalid request")
            return

        if request.path == "/ping":
            self.reply(200, "ok")
            return
        if request.path not in ("/play", "/play/resume"):
            self.reply(404, "Not found")
            return
        if len(request.query) > MAX_STREAM_URL * 3:
            self.reply(400, "Request is too large")
            return

        try:
            params = parse_qs(request.query, keep_blank_values=True)
            values = params.get("url", [])
            starts = params.get("start_ms", ["0"])
            if len(starts) != 1 or not starts[0].isascii() or not starts[0].isdecimal():
                raise ValueError("Invalid start time")
            start_ms = int(starts[0])
            if start_ms > 604800000 or (request.path == "/play/resume" and not start_ms):
                raise ValueError("Start time is out of range")
            if len(values) != 1:
                raise ValueError("A single stream URL is required")
            stream_url, headers = split_stream_target(values[0])
        except (UnicodeError, ValueError):
            self.reply(400, "Invalid stream URL or headers")
            return

        if not self.server.stream_slots.acquire(blocking=False):
            self.reply(503, "All transcoder slots are busy")
            return

        process = None
        try:
            command = ffmpeg_command(self.server.config, stream_url, headers, start_ms)
            try:
                process = subprocess.Popen(
                    command,
                    stdin=subprocess.DEVNULL,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.DEVNULL,
                    bufsize=0,
                )
            except OSError:
                self.reply(503, "FFmpeg could not be started")
                return

            try:
                self.send_response(200)
                self.send_header("Content-Type", "video/mp2t")
                self.send_header("Cache-Control", "no-store")
                self.send_header("Connection", "close")
                self.end_headers()
                self.close_connection = True

                while True:
                    chunk = os.read(process.stdout.fileno(), 32 * 1024)
                    if not chunk:
                        break
                    self.wfile.write(chunk)
                    self.wfile.flush()
            except (BrokenPipeError, ConnectionResetError, OSError):
                pass
        finally:
            if process is not None:
                if process.poll() is None:
                    process.terminate()
                    try:
                        process.wait(timeout=2)
                    except subprocess.TimeoutExpired:
                        process.kill()
                        process.wait()
                if process.stdout:
                    process.stdout.close()
            self.server.stream_slots.release()


def main():
    parser = argparse.ArgumentParser(
        description="Transcode HTTP(S) streams to Vita-compatible H.264/AAC MPEG-TS."
    )
    parser.add_argument("--host", default="127.0.0.1",
                        help="interface to listen on (use 0.0.0.0 for LAN access)")
    parser.add_argument("--port", type=int, default=8088)
    parser.add_argument("--ffmpeg", default="ffmpeg", help="FFmpeg executable or path")
    parser.add_argument("--max-streams", type=positive_int, default=2)
    parser.add_argument("--max-width", type=positive_int, default=1280)
    parser.add_argument("--max-height", type=positive_int, default=720)
    parser.add_argument("--video-bitrate", default="2500k")
    parser.add_argument("--video-buffer", default="5000k")
    parser.add_argument("--audio-bitrate", default="128k")
    parser.add_argument("--preset", default="veryfast",
                        choices=("ultrafast", "superfast", "veryfast", "faster", "fast", "medium"))
    args = parser.parse_args()

    args.ffmpeg = shutil.which(args.ffmpeg)
    if not args.ffmpeg:
        parser.error("FFmpeg was not found; install it or pass --ffmpeg with its path")
    if not 1 <= args.port <= 65535:
        parser.error("--port must be between 1 and 65535")

    server = TranscodeServer((args.host, args.port), args)
    print(f"VitaNuvio transcoder listening on http://{args.host}:{args.port}")
    print("Unauthenticated server: use only on a trusted network; do not port-forward it.")
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\nStopping transcoder...")
    finally:
        server.server_close()


if __name__ == "__main__":
    main()
