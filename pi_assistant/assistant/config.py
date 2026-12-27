"""Settings (optional TOML file) and the identity this Pi uses on the Xiaozhi server."""
import tomllib
import uuid
from dataclasses import dataclass, fields
from pathlib import Path

CONFIG_PATH = Path.home() / ".config" / "xiaozhi-assistant" / "config.toml"


@dataclass
class Config:
    ota_url: str = "https://aclab-3.tail700392.ts.net/xiaozhi/ota/"
    audio_device: str = "auto"      # ALSA name, e.g. "plughw:CARD=USB,DEV=0"
    display_port: str = "auto"      # e.g. "/dev/ttyACM0"
    device_id: str = ""             # MAC shown on the Xiaozhi console; empty = this Pi's own MAC
    idle_timeout_s: float = 20.0    # end the conversation after this much silence
    auto_listen: bool = True        # start by itself when someone speaks louder than the room normally is
    auto_needs_name: bool = True    # then only answer to "Trung ơi" or a clear command, not to people chatting
    names: str = "trung, chung, jarvis"  # what it is called, also as the speech recognition may write it
    auto_above_normal: int = 20     # how much louder (0-100 scale); raise it if it starts too easily
    auto_min_level: int = 45        # never start below this level
    auto_idle_timeout_s: float = 8  # like idle_timeout_s, for conversations that started by themselves
    end_silence_ms: int = 800       # a pause this long ends the sentence; raise it if you get cut off
    max_sentence_s: float = 12.0    # a sentence is sent after this long even without a pause
    autoplay_songs: int = 5         # related songs played after the one asked for; 0 = stop after it
    ring_s: float = 60.0            # an alarm rings this long unless it is tapped away
    timezone: str = "Asia/Ho_Chi_Minh"
    latitude: float = 10.7721       # for the weather
    longitude: float = 106.6579
    news_url: str = "https://vnexpress.net/rss/tin-moi-nhat.rss"  # any RSS feed; empty = no news
    hub_url: str = ""               # door hub, e.g. "http://192.168.1.50:8080"; empty = no door status


def load_config(path: Path = CONFIG_PATH) -> Config:
    if not path.exists():
        return Config()
    data = tomllib.loads(path.read_text(encoding="utf-8"))
    unknown = set(data) - {f.name for f in fields(Config)}
    if unknown:
        raise SystemExit(f"{path}: unknown settings: {', '.join(sorted(unknown))}")
    return Config(**data)


def own_mac() -> str:
    for iface in ("wlan0", "eth0"):
        path = Path("/sys/class/net") / iface / "address"
        if path.exists():
            return path.read_text().strip().lower()
    raise SystemExit("No wlan0/eth0 found: set device_id in the config file")


def client_id(device_id: str) -> str:
    return str(uuid.uuid5(uuid.NAMESPACE_OID, f"xiaozhi-assistant:{device_id}"))
