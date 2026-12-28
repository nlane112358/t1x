"""Rate-limited SEC EDGAR HTTP client (fair-access compliant)."""

from __future__ import annotations

from dataclasses import dataclass
from pathlib import Path
import threading
import time
from typing import Any
import xml.etree.ElementTree as ET

import requests

from .config import Settings
from .xbrl import normalize_cik

TICKERS_URL = "https://www.sec.gov/files/company_tickers.json"
COMPANY_FACTS_URL = "https://data.sec.gov/api/xbrl/companyfacts/CIK{cik}.json"
SUBMISSIONS_URL = "https://data.sec.gov/submissions/CIK{cik}.json"
BULK_COMPANY_FACTS_URL = "https://www.sec.gov/Archives/edgar/daily-index/xbrl/companyfacts.zip"
ATOM_CURRENT_URL = (
    "https://www.sec.gov/cgi-bin/browse-edgar"
    "?action=getcurrent&type={form}&count={count}&output=atom"
)


@dataclass(frozen=True)
class FilingEntry:
    accession: str
    cik: str
    form: str
    filed_date: str
    title: str
    link: str


class RateLimiter:
    """Thread-safe token interval limiter enforcing <= max_rps requests/second."""

    def __init__(self, max_rps: float) -> None:
        self._min_interval = 1.0 / max(max_rps, 0.1)
        self._lock = threading.Lock()
        self._last = 0.0

    def wait(self) -> None:
        with self._lock:
            now = time.monotonic()
            delay = self._min_interval - (now - self._last)
            if delay > 0:
                time.sleep(delay)
            self._last = time.monotonic()


def parse_edgar_atom_feed(xml_text: str) -> list[FilingEntry]:
    """Parse SEC EDGAR browse-edgar Atom XML into FilingEntry records."""
    ns = {"atom": "http://www.w3.org/2005/Atom"}
    root = ET.fromstring(xml_text)
    entries: list[FilingEntry] = []
    for node in root.findall("atom:entry", ns):
        category = node.find("atom:category", ns)
        form = (category.attrib.get("term", "") if category is not None else "").upper().strip()
        title = (node.findtext("atom:title", "", ns) or "").strip()
        updated = (node.findtext("atom:updated", "", ns) or "").strip()
        filed_date = updated[:10] if len(updated) >= 10 else ""
        id_text = (node.findtext("atom:id", "", ns) or "").strip()
        link_node = node.find("atom:link", ns)
        link = link_node.attrib.get("href", "") if link_node is not None else ""

        # Extract accession number from id ("urn:tag:sec.gov,2008:accession-number=0000320193-26-000010")
        accession = ""
        if "accession-number=" in id_text:
            accession = id_text.split("accession-number=", 1)[1].strip()
        elif link:
            stem = link.rstrip("/").rsplit("/", 1)[-1]
            accession = stem.replace("-index.htm", "").replace("-index.html", "")

        # Extract CIK from title "(0000320193) (Filer)"
        cik = ""
        if "(" in title and ")" in title:
            for part in title.split("(")[1:]:
                token = part.split(")", 1)[0].strip()
                if token.isdigit():
                    cik = normalize_cik(token)
                    break

        if accession and cik and form:
            entries.append(
                FilingEntry(
                    accession=accession,
                    cik=cik,
                    form=form,
                    filed_date=filed_date,
                    title=title,
                    link=link,
                )
            )
    return entries


class SecEdgarClient:
    """Polite HTTP client for SEC EDGAR JSON APIs, bulk archives, and Atom feeds."""

    def __init__(self, settings: Settings, session: requests.Session | None = None) -> None:
        settings.validate_user_agent()
        self.settings = settings
        self.limiter = RateLimiter(settings.max_requests_per_sec)
        self.session = session or requests.Session()
        self.session.headers.update(
            {
                "User-Agent": settings.user_agent,
                "Accept-Encoding": "gzip, deflate",
            }
        )

    def _get(self, url: str, *, stream: bool = False, extra_headers: dict[str, str] | None = None) -> requests.Response:
        headers = extra_headers or {}
        for attempt in range(4):
            self.limiter.wait()
            resp = self.session.get(
                url,
                headers=headers,
                timeout=self.settings.timeout_seconds,
                stream=stream,
            )
            if resp.status_code in {429, 500, 502, 503, 504} and attempt < 3:
                backoff = min(2.0 ** attempt, 10.0)
                resp.close()
                time.sleep(backoff)
                continue
            return resp
        raise RuntimeError(f"failed to fetch {url}")

    def fetch_company_tickers(self) -> list[dict[str, Any]]:
        resp = self._get(TICKERS_URL)
        resp.raise_for_status()
        data = resp.json()
        return list(data.values()) if isinstance(data, dict) else list(data)

    def fetch_company_facts(self, cik: str | int, *, etag: str | None = None) -> tuple[dict[str, Any] | None, str | None]:
        padded = normalize_cik(cik)
        headers = {"If-None-Match": etag} if etag else None
        resp = self._get(COMPANY_FACTS_URL.format(cik=padded), extra_headers=headers)
        if resp.status_code in {304, 404}:
            return None, etag
        resp.raise_for_status()
        return resp.json(), resp.headers.get("ETag")

    def fetch_latest_filings(self, form: str, count: int = 100) -> list[FilingEntry]:
        resp = self._get(ATOM_CURRENT_URL.format(form=requests.utils.quote(form), count=count))
        resp.raise_for_status()
        return parse_edgar_atom_feed(resp.text)

    def download_bulk_companyfacts(self, dest_path: str | Path) -> Path:
        out = Path(dest_path)
        out.parent.mkdir(parents=True, exist_ok=True)
        tmp = out.with_suffix(out.suffix + ".part")
        with self._get(BULK_COMPANY_FACTS_URL, stream=True) as resp:
            resp.raise_for_status()
            with tmp.open("wb") as handle:
                for chunk in resp.iter_content(chunk_size=1024 * 1024):
                    if chunk:
                        handle.write(chunk)
        tmp.replace(out)
        return out
