"""Runs the panel's own C++ code (songs, reminders, alarms, AI tools) on this PC. The music player talks to the real
NUC Hub code, with fake songs. Needs g++, the ESP-IDF's cJSON and the hub's Python packages.

    python -m pytest tests/panel_assist/test_native.py"""
import os
import shutil
import subprocess
import sys
import threading
import time
from pathlib import Path

import pytest

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
PANEL = ROOT / "waveshare_4b" / "main"
GXX = shutil.which("g++") or r"C:\msys64\ucrt64\bin\g++.exe"

HUB = """
import asyncio, sys
sys.path.insert(0, {hub!r})
import uvicorn
from fastapi import FastAPI
import app as hub_app
hub_app.music._command = [sys.executable, {songs!r}]
hub_app._require_device = lambda token: None if token == "test-token" else 1 / 0
server = FastAPI()
server.router.routes += [r for r in hub_app.app.routes if "/api/device/music" in getattr(r, "path", "")]
uvicorn.run(server, host="127.0.0.1", port={port}, log_level="warning")
"""


def start_hub(tmp_path, port):
    env = {**os.environ, "PYTHONIOENCODING": "utf-8", "PYTHONDONTWRITEBYTECODE": "1", "DOOR_HUB_DATA_DIR": str(tmp_path)}
    code = HUB.format(hub=str(ROOT / "nuc_hub"), songs=str(HERE / "fake_songs.py"), port=port)
    hub = subprocess.Popen([sys.executable, "-c", code], env=env, cwd=tmp_path)
    import urllib.error
    import urllib.request
    for _ in range(100):
        try:
            urllib.request.urlopen(f"http://127.0.0.1:{port}/", timeout=1)
        except urllib.error.HTTPError:
            return hub
        except OSError:
            time.sleep(0.1)
    raise RuntimeError("the hub did not start")


@pytest.fixture(scope="session")
def build(tmp_path_factory):
    if not Path(GXX).exists():
        pytest.skip("no g++")
    json_dir = next(iter(sorted(Path.home().glob(".platformio/packages/framework-espidf*/components/json/cJSON"))), None)
    if not json_dir:
        pytest.skip("cJSON comes with the ESP-IDF, which is not installed")
    env = {**os.environ, "PATH": str(Path(GXX).parent) + os.pathsep + os.environ["PATH"]}
    out = tmp_path_factory.mktemp("native")

    def compile_(name, sources, *flags):
        exe, cjson = out / f"{name}.exe", out / f"{name}_cjson.o"
        subprocess.run([GXX.replace("g++", "gcc"), "-O2", "-c", str(json_dir / "cJSON.c"), "-o", str(cjson)], check=True, env=env)
        subprocess.run([GXX, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O2", "-static", *flags,
                        *(f"-I{d}" for d in (HERE / "stubs", json_dir, PANEL, PANEL / "include", PANEL / "include" / "contracts")),
                        str(HERE / f"{name}.cc"), *(str(PANEL / "assist" / f) for f in sources), str(cjson),
                        *([str(HERE / "stubs" / "hub_request.cc"), "-lws2_32"] if name == "player_test" else []),
                        "-o", str(exe)], check=True, env=env)
        return exe
    return compile_


COMMANDS = ["vi_regex.cc", "vi_commands.cc", "reminders.cc"]


def run(*command, cwd):
    done = subprocess.run([str(c) for c in command], cwd=cwd, capture_output=True, encoding="utf-8", timeout=60)
    print(done.stdout)
    assert done.returncode == 0, done.stdout


def test_logic(build, tmp_path):
    run(build("logic_test", [*COMMANDS, "playlist.cc"]), cwd=tmp_path)


def test_phone(build, tmp_path):
    run(build("phone_test", []), cwd=tmp_path)


def test_speaker(build, tmp_path):
    run(build("speaker_test", [], f"-I{PANEL / 'boards' / 'waveshare_4b'}"), cwd=tmp_path)


def test_assist(build, tmp_path):
    exe = build("assist_test", ["assist.cc", *COMMANDS], '-DASSIST_DIR="."')
    run(exe, cwd=tmp_path)
    run(exe, "again", cwd=tmp_path)


@pytest.fixture(scope="session")
def player(build):
    return build("player_test", ["music_player.cc", "playlist.cc"])


PLAYER_PHASES = ["play", "pause", "stall", "queue", "nohub", "lost"]


@pytest.mark.parametrize("phase", PLAYER_PHASES)
def test_player(player, tmp_path, phase):
    port = 18080 + PLAYER_PHASES.index(phase)
    hubs = [] if phase == "nohub" else [start_hub(tmp_path, port)]
    run = subprocess.Popen([str(player), str(port), phase], stdout=subprocess.PIPE, encoding="utf-8")
    killer = threading.Timer(60, run.kill)
    killer.start()
    output = []
    try:
        for line in run.stdout:
            output.append(line)
            if line.startswith("RESTART"):
                hubs[0].kill()
                hubs[0].wait()
                time.sleep(1)
                hubs.append(start_hub(tmp_path, port))
        code = run.wait()
    finally:
        killer.cancel()
        for hub in hubs:
            hub.kill()
    print("".join(output))
    assert code == 0, "".join(output)
