#!/usr/bin/env python3
"""Tests for nuc_hub/music.py (songs and news for the desk panel) and its endpoints. No network needed.

`python tests/test_nuc_music.py --youtube` also plays the start of a real song (needs yt-dlp and ffmpeg)."""

from __future__ import annotations

import asyncio
import os
import sys
import tempfile
import time
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT / "nuc_hub"))

import music  # noqa: E402
from music_worker import choose, related  # noqa: E402

# Stands in for music_worker.py: the wanted behaviour is in the query.
FAKE = r'''
import json, sys, time
request = json.loads(sys.stdin.readline())
query = request.get("query") or "related to " + request["played"][-1]
if query == "nothing":
    sys.exit()
if query == "slow search":
    time.sleep(30)
sys.stderr.buffer.write(f"TITLE abcdefghijk 200 Bài {query}\n".encode()); sys.stderr.flush()
if query == "silent":
    sys.exit()
sound = bytes(range(256)) * 400
sys.stdout.buffer.write(sound[:50000]); sys.stdout.flush()
if query == "slow sound":
    time.sleep(1.0)
sys.stdout.buffer.write(sound[50000:]); sys.stdout.flush()
'''
SOUND = bytes(range(256)) * 400
COMMAND = [sys.executable, "-c", FAKE]


async def until_known(track, seconds: float = 10) -> None:
    end = time.monotonic() + seconds
    while track.state == "finding" and time.monotonic() < end:
        await track.wait(1)


async def read(track, start: int = 0) -> bytes:
    parts = []
    while (part := await track.sound(start, 30000, 1)) is not None:
        assert len(part) <= 30000 and len(part) % 2 == 0
        parts.append(part)
        start += len(part)
    return b"".join(parts)


def test_choice_of_songs() -> None:
    short, live = {"id": "s", "duration": 20}, {"id": "l", "duration": 300, "live_status": "is_live"}
    mix, song = {"id": "m", "duration": 3600}, {"id": "a", "duration": 215}
    assert choose([None, short, live, mix, song]) is song
    assert choose([short, mix]) is mix
    assert choose([short, live]) is None
    assert related([song, {"id": "b", "duration": 200}], ["a"])["id"] == "b"


def test_song_from_search_to_the_last_byte() -> None:
    async def body() -> None:
        m = music.Music(COMMAND)
        track = m.find("  Lạc   Trôi ")
        assert track.info()["state"] == "finding" and m.get(track.key) is track
        await until_known(track)
        assert track.info() == {"track": track.key, "state": "ready", "id": "abcdefghijk", "title": "Bài Lạc Trôi",
                                "duration": 200, "message": ""}
        assert await read(track) == SOUND
        assert await read(track, 70000) == SOUND[70000:], "going on after a pause"
        assert await read(track, len(SOUND)) == b""
        follow = m.find(played=["abcdefghijk", "../etc/passwd"])
        await until_known(follow)
        assert follow.title == "Bài related to abcdefghijk"
        await m.stop()

    asyncio.run(body())


def test_sound_is_passed_on_while_it_still_arrives() -> None:
    async def body() -> None:
        m = music.Music(COMMAND)
        track = m.find("slow sound")
        await until_known(track)
        started = time.monotonic()
        first = await track.sound(0, 10 ** 6, 1)
        assert first and time.monotonic() - started < 0.5
        assert await track.sound(50000, 1000, 0.05) in (b"", SOUND[50000:51000]), "nothing yet is not the end"
        assert first + await read(track, len(first)) == SOUND
        await m.stop()

    asyncio.run(body())


def test_failures_have_a_message_for_the_screen() -> None:
    async def body() -> None:
        m = music.Music(COMMAND)
        for query, message in (("nothing", music.NOT_FOUND), ("silent", music.NOT_PLAYABLE)):
            track = m.find(query)
            await until_known(track)
            assert (track.state, track.message) == ("failed", message), track.info()
        broken = music.Music(["this-program-does-not-exist"]).find("x")
        await until_known(broken)
        assert broken.message == music.NOT_PLAYABLE
        try:
            m.find("   ")
            raise AssertionError("a song related to nothing")
        except ValueError:
            pass
        await m.stop()

    asyncio.run(body())


def test_stopping_frees_everything_at_once() -> None:
    async def body() -> None:
        m = music.Music(COMMAND)
        started = time.monotonic()
        tracks = [m.find("slow search") for _ in range(music.MAX_TRACKS + 2)]
        assert m.get(tracks[0].key) is None and m.get(tracks[-1].key) is tracks[-1]

        reader = asyncio.create_task(tracks[-1].sound(0, 1000, 60))
        await asyncio.sleep(0.2)
        await m.stop()
        assert await asyncio.wait_for(reader, 2) is None, "a reader must not wait for ever"
        assert time.monotonic() - started < 10

    asyncio.run(body())


def test_memory_stays_small_on_a_long_mix() -> None:
    async def body() -> None:
        track = music.Music(COMMAND).find("mix")
        await until_known(track)
        await track.close()
        track._data, track._base = bytearray(3 * music.BEHIND), 0
        total = len(await read(track))
        assert total == 3 * music.BEHIND and len(track._data) < music.BEHIND + 64 * music.CHUNK
        assert not track.has(0) and track.has(total - music.BEHIND)

    asyncio.run(body())


def test_news() -> None:
    xml = "<rss><channel><item><title> Tin\n một </title></item><item><title/></item><item><title>Tin hai</title></item></channel></rss>"
    asked = []

    async def body() -> None:
        news = music.News(lambda url: asked.append(url) or xml.encode())
        assert await news.text() == "1: Tin một. 2: Tin hai." == await news.text()
        assert len(asked) == 1, "cached"

    asyncio.run(body())


def test_endpoints() -> None:
    try:
        from fastapi.testclient import TestClient
    except (ImportError, RuntimeError):
        print("[SKIP] fastapi/httpx not installed: endpoints not tested")
        return
    with tempfile.TemporaryDirectory() as tmp:
        os.environ["DOOR_HUB_DATA_DIR"] = tmp
        os.environ["ATOM_PORT"] = "none"
        import app
        app.music = music.Music(COMMAND)
        app.news = music.News(lambda url: b"not xml")
        key = {"X-Device-Token": app.store.get_config()["device_token"]}
        with TestClient(app.app) as client:
            for call in (client.get("/api/device/news"), client.get("/api/device/music/x"), client.get("/api/device/music/x/pcm"),
                         client.post("/api/device/music/find", json={"query": "x"}), client.post("/api/device/music/x/stop")):
                assert call.status_code == 401, "the token is required"
            found = client.post("/api/device/music/find", json={"query": "Lạc Trôi"}, headers=key).json()
            url = f"/api/device/music/{found['track']}"
            for _ in range(20):
                info = client.get(url, params={"wait": 1}, headers=key).json()
                if info["state"] != "finding":
                    break
            assert info["state"] == "ready" and info["title"] == "Bài Lạc Trôi"
            assert client.get(url + "/pcm", headers=key).content == SOUND[:64000]
            assert client.get(url + "/pcm", params={"start": 1000, "count": 500}, headers=key).content == SOUND[2000:3000]
            assert client.get(url + "/pcm", params={"start": len(SOUND) // 2}, headers=key).status_code == 204
            assert client.get(url + "/pcm", params={"start": -1}, headers=key).status_code == 404
            assert client.post(url + "/stop", headers=key).status_code == 200
            assert client.get(url, headers=key).status_code == 404
            assert client.post("/api/device/music/find", json={}, headers=key).status_code == 400
            assert client.get("/api/device/news", headers=key).status_code == 502


def play_from_youtube() -> None:
    async def body() -> None:
        m = music.Music()
        played: list[str] = []
        for query in ("Lạc Trôi Sơn Tùng", ""):
            started = time.monotonic()
            track = m.find(query, played)
            while track.state == "finding":
                await track.wait(5)
            took, size = time.monotonic() - started, 0
            while size < 10 * music.BYTES_PER_S and (part := await track.sound(size, 64000, 5)) is not None:
                size += len(part)
            print(track.info(), f"ready after {took:.1f} s, 10 s of sound after {time.monotonic() - started:.1f} s")
            assert track.state == "ready"
            played.append(track.song_id)
        await m.stop()

    asyncio.run(body())


if __name__ == "__main__":
    if "--youtube" in sys.argv:
        sys.stdout.reconfigure(encoding="utf-8")
        play_from_youtube()
    else:
        for name, test in list(globals().items()):
            if name.startswith("test_"):
                test()
        print("[PASS] test_nuc_music.py")
