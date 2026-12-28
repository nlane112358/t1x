"""Configuration loaded from environment variables for SEC EDGAR ingestion."""

from __future__ import annotations

from dataclasses import dataclass
import os
from pathlib import Path

DEFAULT_FORMS = ("10-K", "10-Q", "10-K/A", "10-Q/A", "8-K")


@dataclass(frozen=True)
class Settings:
    user_agent: str
    db_path: Path = Path("data/fundamentals.db")
    data_dir: Path = Path("data")
    max_requests_per_sec: float = 5.0
    poll_forms: tuple[str, ...] = DEFAULT_FORMS
    poll_interval_seconds: float = 300.0
    timeout_seconds: float = 30.0

    def validate_user_agent(self) -> None:
        ua = self.user_agent.strip()
        if not ua or "@" not in ua or "example.com" in ua.lower():
            raise ValueError(
                "SEC_USER_AGENT must identify your application and include a real "
                "contact email (e.g. 't1x-fundamentals you@domain.com'). "
                "See https://www.sec.gov/os/accessing-edgar-data"
            )

    @classmethod
    def from_env(
        cls,
        *,
        user_agent: str | None = None,
        db_path: str | Path | None = None,
        data_dir: str | Path | None = None,
    ) -> Settings:
        raw_forms = os.getenv("SEC_POLL_FORMS", ",".join(DEFAULT_FORMS))
        forms = tuple(f.strip().upper() for f in raw_forms.split(",") if f.strip()) or DEFAULT_FORMS
        return cls(
            user_agent=(user_agent if user_agent is not None else os.getenv("SEC_USER_AGENT", "")).strip(),
            db_path=Path(db_path if db_path is not None else os.getenv("FUNDAMENTALS_DB_PATH", "data/fundamentals.db")),
            data_dir=Path(data_dir if data_dir is not None else os.getenv("FUNDAMENTALS_DATA_DIR", "data")),
            max_requests_per_sec=min(float(os.getenv("SEC_MAX_REQUESTS_PER_SEC", "5.0")), 9.0),
            poll_forms=forms,
            poll_interval_seconds=float(os.getenv("SEC_POLL_INTERVAL_SECONDS", "300.0")),
        )
