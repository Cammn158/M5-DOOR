"""Decides when the person in front of the speakerphone starts and finishes a sentence.

Works on the 0-100 loudness of 60 ms frames. Speech must stand out from the room, and once someone is
talking, anything much quieter than them counts as background, so people chatting further away neither
start a sentence nor keep one open.
"""
import collections

START_LEVEL = 40       # never treat anything quieter as the start of speech
START_ABOVE_NOISE = 18
KEEP_ABOVE_NOISE = 12
BELOW_SPEAKER = 32     # frames this much quieter than the speaker are background
LOUD_DECAY = 0.25      # per frame; follows a speaker who gets quieter


class Endpointer:
    def __init__(self, end_silence_ms: int, max_sentence_s: float, frame_ms: int):
        self._end_frames = max(1, round(end_silence_ms / frame_ms))
        self._max_frames = round(max_sentence_s * 1000 / frame_ms)
        self._noise = 20.0
        self.reset()

    def reset(self) -> None:
        """New sentence; what we know about the room is kept."""
        self.speaking = False
        self._recent = collections.deque(maxlen=4)
        self._loud = 0.0
        self._quiet = self._length = 0

    def feed(self, level: int) -> bool:
        """Returns True when the sentence has just ended."""
        if not self.speaking:
            loud = level >= max(START_LEVEL, self._noise + START_ABOVE_NOISE)
            self._recent.append(loud)
            if sum(self._recent) >= 3:  # about 0.2 s, so a click or a knock is not speech
                self.speaking, self._loud, self._quiet, self._length = True, level, 0, 0
            elif not loud:
                self._noise += (level - self._noise) * (0.2 if level < self._noise else 0.03)
            return False
        self._length += 1
        self._loud = max(level, self._loud - LOUD_DECAY)
        voiced = level >= max(self._noise + KEEP_ABOVE_NOISE, self._loud - BELOW_SPEAKER)
        self._quiet = 0 if voiced else self._quiet + 1
        return self._quiet >= self._end_frames or self._length >= self._max_frames


class Ambient:
    """Learns how loud the room normally is and notices someone clearly louder than that."""

    WINDOW = 1000      # frames (60 s) that define "normal"
    LEARN = 83         # frames (5 s) to hear before anything can be called unusual
    NORMAL = 0.7       # percentile of that window: chatter raises it, one person's command does not
    HIGHEST = 88       # always reachable by someone speaking close to the microphone
    LOUD, OF = 5, 8    # loud frames needed among the latest ones: about 0.3 s of voice within 0.5 s

    def __init__(self, min_level: int, above_normal: int):
        self._min_level, self._above = min_level, above_normal
        self._levels = collections.deque(maxlen=self.WINDOW)
        self._recent = collections.deque(maxlen=self.OF)

    @property
    def normal(self) -> int:
        return sorted(self._levels or [0])[int(len(self._levels) * self.NORMAL)]

    @property
    def threshold(self) -> int:
        return min(self.HIGHEST, max(self._min_level, self.normal + self._above))

    def learn(self, level: int) -> None:
        self._levels.append(level)

    def feed(self, level: int) -> bool:
        ready = len(self._levels) >= self.LEARN
        self._recent.append(ready and level >= self.threshold)
        self.learn(level)
        if sum(self._recent) < self.LOUD:
            return False
        self._recent.clear()
        return True
