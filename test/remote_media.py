"""Run from the repo root with a matching DuckDB CLI and httpfs installed."""

import shutil
import subprocess
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from tempfile import TemporaryDirectory
from threading import Thread

JOB = Path("testdata/harbor/job")
AGENT = Path("task__abc/agent")
EXTENSION = Path("build/release/extension/agent_runs/agent_runs.duckdb_extension").resolve()
IMAGE = (JOB / AGENT / "atif-image.png").read_bytes()
AUDIO = (JOB / AGENT / "atif-audio.wav").read_bytes()


class MediaServer(BaseHTTPRequestHandler):
    def do_HEAD(self):
        self.do_GET()

    def do_GET(self):
        auth = self.headers.get("Authorization", "")
        if self.path == "/media/image.png" and "Credential=fixture/" in auth:
            data = IMAGE
        elif self.path == "/audio.wav?token=fixture":
            data = AUDIO
        else:
            self.send_error(404)
            return
        if self.headers.get("Range") == f"bytes=0-{len(data) - 1}":
            self.send_response(206)
            self.send_header("Content-Range", f"bytes 0-{len(data) - 1}/{len(data)}")
        else:
            self.send_response(200)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        if self.command == "GET":
            self.wfile.write(data)


def query(sql, success=True):
    result = subprocess.run(
        ["duckdb", "-unsigned", "-batch", "-bail", "-list", "-noheader", "-c", sql],
        capture_output=True, text=True, timeout=30,
    )
    assert (result.returncode == 0) == success, result.stderr
    return result.stdout.strip().splitlines()[-1] if success else result.stderr


def check(endpoint, root):
    job = shutil.copytree(JOB, root / "job")
    path = job / AGENT / "trajectory.json"
    image = "s3://media/image.png"
    audio = f"http://{endpoint}/audio.wav?token=fixture"
    document = path.read_text().replace("atif-image.png", image).replace("atif-audio.wav", audio)
    path.write_text(document)
    setup = f"""
        LOAD '{EXTENSION}';
        LOAD httpfs;
        CREATE TEMP SECRET scoped_media (
            TYPE s3, KEY_ID 'fixture', SECRET 'dummy', REGION 'us-east-1',
            ENDPOINT '{endpoint}', USE_SSL false, URL_STYLE 'path', SCOPE 's3://media/'
        );
    """
    assert query(setup + f"""
        SELECT hex(steps[1].message[2].source.path),
               hex(steps[2].observation.results[1].content[3].source.path),
               contains(raw_json, '{audio}')
        FROM read_atif('{path}');
    """) == f"{IMAGE.hex().upper()}|{AUDIO.hex().upper()}|true"
    query(setup + f"CALL ingest_agent_run('{job}', trajectory_destination := '{root}/datasets');")
    assert list((root / "datasets").glob("*.lance"))
    path.write_text(document.replace("token=fixture", "token=private"))
    assert query(setup + f"SELECT trajectory_id FROM read_atif('{path}');") == "media"
    error = query(setup + f"SELECT steps FROM read_atif('{path}');", success=False)
    assert "ATIF media" in error and "token=private" not in error, error


if __name__ == "__main__":
    with ThreadingHTTPServer(("127.0.0.1", 0), MediaServer) as server, TemporaryDirectory() as tmp:
        Thread(target=server.serve_forever, daemon=True).start()
        try:
            check(f"127.0.0.1:{server.server_port}", Path(tmp))
        finally:
            server.shutdown()
