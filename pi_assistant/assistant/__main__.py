import asyncio
import logging
from zoneinfo import ZoneInfo

from .app import Assistant
from .audio import Audio
from .config import client_id, load_config, own_mac
from .devices import Devices, ToolServer
from .display import Display
from .music import YouTube
from .reminders import Reminders
from .skills import InfoSkill, MusicSkill, ReminderSkill, VolumeSkill


async def main() -> None:
    cfg = load_config()
    device_id = cfg.device_id.lower() or own_mac()
    loop = asyncio.get_running_loop()
    app = None
    youtube = YouTube()
    await youtube.prepare()
    devices = Devices(lambda line: display.send_line(line))

    def on_event(name: str, arg: str) -> None:
        if name in ("wake", "tap"):
            if app:
                app.events.put_nowait(name)
        else:
            devices.on_event(name, arg)

    display = Display(cfg.display_port, lambda name, arg: loop.call_soon_threadsafe(on_event, name, arg))
    audio, reminders, skills = Audio(cfg.audio_device), Reminders(ZoneInfo(cfg.timezone)), []
    app = Assistant(cfg, device_id, client_id(device_id), display, audio, tools=ToolServer(devices, skills),
                    stream=youtube.stream)
    skills += [ReminderSkill(reminders), MusicSkill(app.player), VolumeSkill(audio), InfoSkill(cfg)]
    clock = asyncio.create_task(reminders.run(app.on_due))
    try:
        await app.run()
    finally:
        clock.cancel()


logging.basicConfig(level=logging.INFO, format="%(levelname)s %(name)s: %(message)s")
try:
    asyncio.run(main())
except KeyboardInterrupt:
    pass
