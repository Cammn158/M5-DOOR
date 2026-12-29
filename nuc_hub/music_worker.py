"""Finds one song on YouTube and writes its sound to stdout: 16 kHz mono PCM16, what the desk panel plays.

Started by music.py for each song. The request is one line of JSON on stdin: {"query": "..."} or
{"played": [ids]}, a song related to the last of these that is none of them. On stderr:
"TITLE id seconds title" when a song has been chosen, then only errors.
"""
import json
import os
import subprocess
import sys
import time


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
              "js_runtimes": {}, "cachedir": False}
    request = json.loads(sys.stdin.readline())
    played = request.get("played") or []
    with YoutubeDL({**common, "extract_flat": True, "playlistend": 25}) as ydl:
        if request.get("query"):
            song = choose(ydl.extract_info(f"ytsearch10:{request['query']}", download=False).get("entries") or [])
        else:
            mix = f"https://www.youtube.com/watch?v={played[-1]}&list=RD{played[-1]}"
            song = related(ydl.extract_info(mix, download=False).get("entries") or [], played)
    if song is None:
        return
    title = " ".join(song["title"].split())
    sys.stderr.buffer.write(f"TITLE {song['id']} {int(song['duration'])} {title}\n".encode())
    sys.stderr.flush()

    # From here on, what yt-dlp writes to stdout goes through ffmpeg. yt-dlp also does the downloading:
    # YouTube refuses ffmpeg when it opens the address itself.
    ffmpeg = subprocess.Popen(
        [os.environ.get("FFMPEG", "ffmpeg"), "-nostdin", "-loglevel", "error", "-probesize", "65536", "-analyzeduration", "0",
         "-i", "pipe:0", "-vn", "-f", "s16le", "-ac", "1", "-ar", "16000", "-"], stdin=subprocess.PIPE)
    os.dup2(ffmpeg.stdin.fileno(), 1)
    ffmpeg.stdin.close()
    # YouTube refuses about one download in ten (HTTP 403). With deno, yt-dlp can run YouTube's own player
    # script, which gets through but takes several seconds longer, so that is only the second try.
    started = time.monotonic()
    for runtimes in ({}, {"deno": {}}):
        options = {**common, "js_runtimes": runtimes, "format": "bestaudio[ext=m4a]/bestaudio", "outtmpl": {"default": "-"}}
        try:
            with YoutubeDL(options) as ydl:
                ydl.download([f"https://www.youtube.com/watch?v={song['id']}"])
            break
        except DownloadError as exc:
            if "403" not in str(exc) or time.monotonic() - started > 15:  # or the song has already begun
                break
    sys.stdout.flush()
    os.close(1)  # the end of the song for ffmpeg
    ffmpeg.wait()


if __name__ == "__main__":
    main()
