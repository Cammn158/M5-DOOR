"""Speakerphone access through the ALSA command line tools (arecord / aplay)."""
import array
import asyncio
import logging
import math
import re
from pathlib import Path

log = logging.getLogger("audio")

MIC_RATE = 16000
# Always play at this rate (Opus decodes to it directly): ALSA converts it to the 48 kHz the Jabra
# SPEAK 410 really runs at. Asked for 16 kHz, that speaker plays three times too fast.
SPEAKER_RATE = 24000
FRAME_MS = 60
MIC_FRAME_BYTES = MIC_RATE * FRAME_MS // 1000 * 2


class AudioError(Exception):
    pass


def level(pcm: bytes) -> int:
    """Loudness of a PCM16 frame as 0-100 (-55 dBFS .. -10 dBFS)."""
    samples = array.array("h", pcm)
    if not samples:
        return 0
    rms = math.sqrt(sum(s * s for s in samples) / len(samples))
    if rms < 1:
        return 0
    db = 20 * math.log10(rms / 32768)
    return max(0, min(100, round((db + 55) / 45 * 100)))


def chime(rate: int = SPEAKER_RATE, tones=(660, 990)) -> bytes:
    """Short two-tone sound; rising means listening or done, falling means it did not work."""
    out = array.array("h")
    for freq in tones:
        n = rate * 80 // 1000
        out.extend(int(6000 * math.sin(math.pi * i / n) * math.sin(2 * math.pi * freq * i / rate)) for i in range(n))
    return out.tobytes()


def find_device(proc: Path = Path("/proc/asound")) -> str:
    """ALSA name of the first USB card that can both record and play."""
    for stream in sorted(proc.glob("card[0-9]*/stream0")):
        text = stream.read_text(errors="replace")
        if re.search(r"^Playback:", text, re.M) and re.search(r"^Capture:", text, re.M):
            card = (stream.parent / "id").read_text().strip()
            return f"plughw:CARD={card},DEV=0"
    raise AudioError("no USB speakerphone found")


def parse_mixer(contents: str) -> tuple:
    """(control name, percent) of the speaker in the output of `amixer scontents`."""
    found = []
    for block in re.split(r"^(?=Simple mixer control )", contents, flags=re.M):
        name = re.match(r"Simple mixer control '(.+)',\d+", block)
        percent = re.search(r"Playback.*?\[(\d+)%\]", block)
        if name and percent and re.search(r"Capabilities:.*\b(pvolume|volume)\b", block):
            found.append((name[1], int(percent[1])))
    # Some headsets also have a playback volume for hearing your own microphone.
    found.sort(key=lambda item: "mic" in item[0].lower())
    if not found:
        raise AudioError("the speaker has no volume control")
    return found[0]


class Audio:
    def __init__(self, device: str = "auto"):
        self._device = device
        self._mic = None
        self._speaker = None

    def _dev(self) -> str:
        return find_device() if self._device == "auto" else self._device

    async def _mixer(self, *args) -> str:
        card = re.search(r":(?:CARD=)?([^,]+)", self._dev())
        if not card:
            raise AudioError("no sound card in the device name")
        proc = await asyncio.create_subprocess_exec("amixer", "-M", "-c", card[1], *args, stdout=asyncio.subprocess.PIPE,
                                                    stderr=asyncio.subprocess.DEVNULL)
        out, _ = await proc.communicate()
        if proc.returncode:
            raise AudioError("amixer failed")
        return out.decode("utf-8", "replace")

    async def volume(self) -> int:
        return parse_mixer(await self._mixer("scontents"))[1]

    async def set_volume(self, percent: int) -> None:
        name, _ = parse_mixer(await self._mixer("scontents"))
        await self._mixer("sset", name, f"{percent}%")

    async def _spawn(self, tool: str, rate: int, **pipes):
        return await asyncio.create_subprocess_exec(
            tool, "-q", "-D", self._dev(), "-t", "raw", "-f", "S16_LE", "-c", "1", "-r", str(rate),
            f"--period-time={FRAME_MS * 1000}", f"--buffer-time={FRAME_MS * 4000}", **pipes)

    async def mic_frames(self):
        """Yield 60 ms PCM16 frames until the generator is closed."""
        proc = await self._spawn("arecord", MIC_RATE, stdout=asyncio.subprocess.PIPE)
        try:
            while True:
                yield await proc.stdout.readexactly(MIC_FRAME_BYTES)
        except asyncio.IncompleteReadError:
            raise AudioError("the microphone stopped") from None
        finally:
            await _stop(proc)

    async def play(self, pcm: bytes) -> None:
        """Queue audio. One aplay process lives for one utterance, so finish() is an exact drain."""
        if self._speaker is None:
            self._speaker = await self._spawn("aplay", SPEAKER_RATE, stdin=asyncio.subprocess.PIPE)
        proc = self._speaker
        try:
            proc.stdin.write(pcm)
            await proc.stdin.drain()
        except (BrokenPipeError, ConnectionResetError):
            if self._speaker is not proc:
                return  # flush() cut this utterance short
            self._speaker = None
            raise AudioError("the speaker stopped") from None

    async def finish(self) -> None:
        """Wait until everything queued has been heard."""
        proc = self._speaker
        if proc is None:
            return
        proc.stdin.close()
        await proc.wait()
        if self._speaker is proc:
            self._speaker = None

    async def flush(self) -> None:
        """Stop playback immediately."""
        proc, self._speaker = self._speaker, None
        if proc is not None:
            await _stop(proc)


async def _stop(proc) -> None:
    if proc.returncode is None:
        # Also closes the pipes: with output left unread in them, wait() would never return.
        proc._transport.close()
    await proc.wait()
