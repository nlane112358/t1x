FROM python:3.12-slim

ENV PYTHONDONTWRITEBYTECODE=1 \
    PYTHONUNBUFFERED=1 \
    IBKRD_SOCKET=/run/ibkrd/ibkrd.sock \
    RECORDER_HOST=0.0.0.0 \
    RECORDER_PORT=9109 \
    SCHEMA_SQL_PATH=/app/init.sql

COPY recorder/requirements.txt /tmp/requirements.txt
RUN pip install --no-cache-dir -r /tmp/requirements.txt \
    && rm /tmp/requirements.txt \
    && groupadd --gid 10001 recorder \
    && useradd --uid 10001 --gid 10001 --create-home --shell /usr/sbin/nologin recorder \
    && mkdir -p /app /run/ibkrd \
    && chown recorder:recorder /app /run/ibkrd

COPY db/init.sql /app/init.sql
COPY recorder/recorder.py /app/recorder.py
USER recorder
WORKDIR /app

EXPOSE 9109

HEALTHCHECK --interval=30s --timeout=5s --start-period=10s --retries=3 \
    CMD python3 -c "import os, urllib.request; port = os.getenv('RECORDER_PORT', '9109'); urllib.request.urlopen(f'http://127.0.0.1:{port}/healthz', timeout=3).read()"

ENTRYPOINT ["python3", "/app/recorder.py"]
