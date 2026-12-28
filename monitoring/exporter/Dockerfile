FROM python:3.12-slim

ENV PYTHONDONTWRITEBYTECODE=1 \
    PYTHONUNBUFFERED=1 \
    IBKRD_SOCKET=/run/ibkrd/ibkrd.sock \
    EXPORTER_HOST=0.0.0.0 \
    EXPORTER_PORT=9108

RUN groupadd --gid 10001 exporter \
    && useradd --uid 10001 --gid 10001 --create-home --shell /usr/sbin/nologin exporter \
    && mkdir -p /app /run/ibkrd \
    && chown exporter:exporter /app /run/ibkrd

COPY exporter.py /app/exporter.py
USER exporter
WORKDIR /app

EXPOSE 9108

HEALTHCHECK --interval=30s --timeout=5s --start-period=5s --retries=3 \
    CMD python3 -c "import os, urllib.request; port = os.getenv('EXPORTER_PORT', '9108'); urllib.request.urlopen(f'http://127.0.0.1:{port}/healthz', timeout=3).read()"

ENTRYPOINT ["python3", "/app/exporter.py"]
