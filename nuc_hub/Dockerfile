FROM python:3.11-slim

ENV PYTHONDONTWRITEBYTECODE=1 \
    PYTHONUNBUFFERED=1 \
    DOOR_HUB_HOST=0.0.0.0 \
    DOOR_HUB_PORT=8080 \
    DOOR_HUB_DATA_DIR=/app/data \
    DOOR_TZ_OFFSET_MIN=420 \
    ATOM_PORT=auto

WORKDIR /app

# Install minimal runtime deps for healthcheck, USB serial access, and Edge-TTS PCM conversion
RUN apt-get update \
    && apt-get install -y --no-install-recommends ca-certificates curl ffmpeg tzdata \
    && rm -rf /var/lib/apt/lists/*

COPY requirements.txt ./
RUN pip install --no-cache-dir -r requirements.txt

COPY app.py atom_bridge.py config.py music.py music_worker.py voice_engine.py entrypoint.sh ./
COPY static/ ./static/
COPY firmware/ ./firmware/

RUN sed -i 's/\r$//' /app/entrypoint.sh \
    && chmod +x /app/entrypoint.sh \
    && mkdir -p /app/data

EXPOSE 8080

HEALTHCHECK --interval=30s --timeout=5s --start-period=10s --retries=3 \
    CMD curl -fsS http://127.0.0.1:${DOOR_HUB_PORT}/api/status >/dev/null || exit 1

ENTRYPOINT ["/app/entrypoint.sh"]
CMD ["serve"]
