"""Helper process for music.py: waits for one request on stdin, then writes that song (m4a) to stdout.

A request is what to search for, or "RADIO id id ...": a song related to the last of these that is none of them.
It is started ahead of time because loading yt-dlp takes a while on a Pi. On stderr: "TITLE id title" when a
song has been chosen, then only errors.
"""
import sys
import time
from pathlib import Path


def choose(entries):
    """The best search result: a song of 1-10 minutes, else a longer mix; never a live stream."""
    usable = [e for e in entries if e and (e.get("duration") or 0) >= 60 and e.get("live_status") != "is_live"]
    return next((e for e in usable if e["duration"] <= 600), usable[0] if usable else None)


def related(entries, played):
    """From YouTube's mix for a song: the first one not played yet."""
    return choose([e for e in entries if e and e.get("id") not in played])


def main() -> None:
    from yt_dlp import DownloadError, YoutubeDL
    common = {"quiet": True, "no_warnings": True, "noprogress": True, "logtostderr": True, "socket_timeout": 8,
              "js_runtimes": {}}
    query = sys.stdin.readline().strip()
    if not query:
        return  # the assistant has stopped
    with YoutubeDL({**common, "extract_flat": True, "playlistend": 25}) as ydl:
        if query.startswith("RADIO "):
            played = query.split()[1:]
            mix = f"https://www.youtube.com/watch?v={played[-1]}&list=RD{played[-1]}"
            song = related(ydl.extract_info(mix, download=False).get("entries") or [], played)
        else:
            song = choose(ydl.extract_info(f"ytsearch10:{query}", download=False).get("entries") or [])
    if song is None:
        return
    print("TITLE", song["id"], " ".join(song["title"].split()), file=sys.stderr, flush=True)
    # YouTube refuses about one download in ten (HTTP 403). With deno, yt-dlp can run YouTube's own player
    # script, which gets through but takes several seconds longer, so that is only the second try.
    started = time.monotonic()
    for runtimes in ({}, {"deno": {"path": str(Path(sys.executable).with_name("deno"))}}):
        options = {**common, "js_runtimes": runtimes, "format": "bestaudio[ext=m4a]/bestaudio", "outtmpl": {"default": "-"}}
        try:
            with YoutubeDL(options) as ydl:
                ydl.download([f"https://www.youtube.com/watch?v={song['id']}"])
            return
        except DownloadError as exc:
            if "403" not in str(exc) or time.monotonic() - started > 15:  # or the song has already begun
                return


if __name__ == "__main__":
    main()
