"""US-GAAP/DEI XBRL parsing, YTD-to-quarterly differencing, and PIT TTM extraction."""

from __future__ import annotations

from dataclasses import dataclass
from datetime import date
import math
from typing import Any

from .db import RawFactRow

ALLOWED_FORMS = frozenset({"10-K", "10-Q", "10-K/A", "10-Q/A"})

# (metric_name, kind, unit, [(namespace, tag), ...] in priority order)
METRIC_SPECS: tuple[tuple[str, str, str, tuple[tuple[str, str], ...]], ...] = (
    (
        "revenue",
        "duration",
        "USD",
        (
            ("us-gaap", "RevenueFromContractWithCustomerExcludingAssessedTax"),
            ("us-gaap", "Revenues"),
            ("us-gaap", "SalesRevenueNet"),
            ("us-gaap", "RevenueFromContractWithCustomerIncludingAssessedTax"),
            ("us-gaap", "SalesRevenueGoodsNet"),
            ("us-gaap", "TotalRevenuesAndOtherIncome"),
        ),
    ),
    (
        "cost_of_revenue",
        "duration",
        "USD",
        (
            ("us-gaap", "CostOfGoodsAndServicesSold"),
            ("us-gaap", "CostOfRevenue"),
            ("us-gaap", "CostOfGoodsSold"),
        ),
    ),
    ("gross_profit", "duration", "USD", (("us-gaap", "GrossProfit"),)),
    ("operating_income", "duration", "USD", (("us-gaap", "OperatingIncomeLoss"),)),
    (
        "net_income",
        "duration",
        "USD",
        (
            ("us-gaap", "NetIncomeLoss"),
            ("us-gaap", "ProfitLoss"),
            ("us-gaap", "NetIncomeLossAvailableToCommonStockholdersBasic"),
        ),
    ),
    (
        "operating_cash_flow",
        "duration",
        "USD",
        (
            ("us-gaap", "NetCashProvidedByUsedInOperatingActivities"),
            ("us-gaap", "NetCashProvidedByUsedInOperatingActivitiesContinuingOperations"),
        ),
    ),
    (
        "capex",
        "duration",
        "USD",
        (
            ("us-gaap", "PaymentsToAcquirePropertyPlantAndEquipment"),
            ("us-gaap", "PaymentsToAcquireProductiveAssets"),
        ),
    ),
    ("rd_expense", "duration", "USD", (("us-gaap", "ResearchAndDevelopmentExpense"),)),
    ("eps_diluted", "duration", "USD/shares", (("us-gaap", "EarningsPerShareDiluted"),)),
    (
        "diluted_shares",
        "duration",
        "shares",
        (("us-gaap", "WeightedAverageNumberOfDilutedSharesOutstanding"),),
    ),
    ("assets", "instant", "USD", (("us-gaap", "Assets"),)),
    ("liabilities", "instant", "USD", (("us-gaap", "Liabilities"),)),
    (
        "equity",
        "instant",
        "USD",
        (
            ("us-gaap", "StockholdersEquity"),
            ("us-gaap", "StockholdersEquityIncludingPortionAttributableToNoncontrollingInterest"),
        ),
    ),
    (
        "long_term_debt",
        "instant",
        "USD",
        (
            ("us-gaap", "LongTermDebtNoncurrent"),
            ("us-gaap", "LongTermDebt"),
            ("us-gaap", "LongTermDebtAndCapitalLeaseObligations"),
        ),
    ),
    (
        "short_term_debt",
        "instant",
        "USD",
        (
            ("us-gaap", "DebtCurrent"),
            ("us-gaap", "LongTermDebtCurrent"),
            ("us-gaap", "ShortTermBorrowings"),
        ),
    ),
    (
        "cash",
        "instant",
        "USD",
        (
            ("us-gaap", "CashAndCashEquivalentsAtCarryingValue"),
            ("us-gaap", "CashCashEquivalentsRestrictedCashAndRestrictedCashEquivalents"),
        ),
    ),
    (
        "shares_outstanding",
        "instant",
        "shares",
        (
            ("dei", "EntityCommonStockSharesOutstanding"),
            ("us-gaap", "CommonStockSharesOutstanding"),
        ),
    ),
)

METRIC_KIND: dict[str, str] = {name: kind for name, kind, _unit, _tags in METRIC_SPECS}
TAG_PRIORITY: dict[str, dict[str, int]] = {
    name: {tag: idx for idx, (_ns, tag) in enumerate(tags)}
    for name, _kind, _unit, tags in METRIC_SPECS
}


def normalize_cik(cik: str | int) -> str:
    digits = "".join(ch for ch in str(cik) if ch.isdigit())
    return digits.zfill(10)


def _days_between(start_str: str, end_str: str) -> int:
    try:
        return (date.fromisoformat(end_str) - date.fromisoformat(start_str)).days
    except ValueError:
        return -1


def parse_companyfacts_json(
    payload: dict[str, Any],
    *,
    allowed_forms: frozenset[str] = ALLOWED_FORMS,
) -> tuple[str, str | None, list[RawFactRow], list[tuple[str, str, str, str, str | None, int | None, str | None, str | None]]]:
    """Extract normalized RawFactRow entries and filing metadata from a CompanyFacts JSON dict."""
    cik = normalize_cik(payload.get("cik", ""))
    entity_name = payload.get("entityName")
    facts_root = payload.get("facts")
    if not isinstance(facts_root, dict):
        return cik, entity_name, [], []

    rows: list[RawFactRow] = []
    filings_map: dict[str, tuple[str, str, str, str, str | None, int | None, str | None, str | None]] = {}

    for metric, kind, unit, tag_specs in METRIC_SPECS:
        for namespace, tag in tag_specs:
            ns_block = facts_root.get(namespace)
            if not isinstance(ns_block, dict):
                continue
            tag_block = ns_block.get(tag)
            if not isinstance(tag_block, dict):
                continue
            units_block = tag_block.get("units")
            if not isinstance(units_block, dict):
                continue
            entries = units_block.get(unit)
            if not isinstance(entries, list):
                continue

            for entry in entries:
                if not isinstance(entry, dict):
                    continue
                form = str(entry.get("form") or "").upper()
                if form not in allowed_forms:
                    continue
                filed_date = str(entry.get("filed") or "")
                end_date = str(entry.get("end") or "")
                accn = str(entry.get("accn") or "")
                val = entry.get("val")
                if not filed_date or not end_date or not accn:
                    continue
                if isinstance(val, bool) or not isinstance(val, (int, float)) or not math.isfinite(float(val)):
                    continue

                start_date = str(entry.get("start") or "") if kind == "duration" else ""
                if kind == "duration":
                    if not start_date:
                        continue
                    days = _days_between(start_date, end_date)
                    # Keep standalone quarters, 6M, 9M, and FY spans only.
                    if not (
                        (70 <= days <= 110)
                        or (160 <= days <= 205)
                        or (250 <= days <= 295)
                        or (340 <= days <= 385)
                    ):
                        continue

                fy = entry.get("fy")
                fy_int = int(fy) if isinstance(fy, int) and not isinstance(fy, bool) else None
                fp = str(entry.get("fp")) if entry.get("fp") else None

                rows.append(
                    RawFactRow(
                        cik=cik,
                        metric=metric,
                        tag=tag,
                        namespace=namespace,
                        unit=unit,
                        start_date=start_date,
                        end_date=end_date,
                        filed_date=filed_date,
                        form=form,
                        accession=accn,
                        fy=fy_int,
                        fp=fp,
                        value=float(val),
                    )
                )
                prev = filings_map.get(accn)
                if prev is None or end_date > (prev[4] or ""):
                    filings_map[accn] = (accn, cik, form, filed_date, end_date, fy_int, fp, None)

    return cik, entity_name, rows, list(filings_map.values())


@dataclass(frozen=True)
class PeriodFact:
    start_date: str
    end_date: str
    filed_date: str
    value: float
    days: int


def _select_best_per_span(facts: list[RawFactRow], metric: str) -> dict[tuple[str, str], PeriodFact]:
    """Deduplicate facts for (start, end) preferring latest filed_date, then tag priority."""
    prio = TAG_PRIORITY.get(metric, {})
    best: dict[tuple[str, str], tuple[str, int, PeriodFact]] = {}
    for f in facts:
        if f.metric != metric:
            continue
        key = (f.start_date, f.end_date)
        days = _days_between(f.start_date, f.end_date) if f.start_date else 0
        pf = PeriodFact(
            start_date=f.start_date,
            end_date=f.end_date,
            filed_date=f.filed_date,
            value=f.value,
            days=days,
        )
        tag_rank = prio.get(f.tag, 999)
        cur = best.get(key)
        # Prefer higher tag priority within the same end/start ONLY when both are known by filed_date;
        # among revisions of the same tag (or newer 10-K/A), prefer latest filed_date.
        if cur is None or (f.filed_date, -tag_rank) > (cur[0], -cur[1]):
            best[key] = (f.filed_date, tag_rank, pf)
    return {k: v[2] for k, v in best.items()}


def derive_standalone_quarters(facts: list[RawFactRow], metric: str) -> list[PeriodFact]:
    """Build standalone quarterly facts, differencing 6M/9M/FY YTD spans when needed."""
    spans = list(_select_best_per_span(facts, metric).values())
    return _derive_standalone_quarters_from_spans(spans)


def _derive_standalone_quarters_from_spans(spans: list[PeriodFact]) -> list[PeriodFact]:
    if not spans:
        return []

    by_start: dict[str, list[PeriodFact]] = {}
    for sp in spans:
        by_start.setdefault(sp.start_date, []).append(sp)

    quarters: dict[tuple[str, str], PeriodFact] = {}
    for sp in spans:
        if 70 <= sp.days <= 110:
            quarters[(sp.start_date, sp.end_date)] = sp

    # Difference cumulative YTD spans matching the exact fiscal-year start_date.
    for start, group in by_start.items():
        q1 = next((s for s in group if 70 <= s.days <= 110), None)
        m6 = next((s for s in group if 160 <= s.days <= 205), None)
        m9 = next((s for s in group if 250 <= s.days <= 295), None)
        fy = next((s for s in group if 340 <= s.days <= 385), None)

        if m6 is not None and q1 is not None and q1.end_date < m6.end_date:
            key = (q1.end_date, m6.end_date)
            # Only fill if standalone quarter wasn't directly reported (or match same end_date).
            if not any(abs(_days_between(q.end_date, m6.end_date)) <= 5 for q in quarters.values()):
                quarters[key] = PeriodFact(
                    start_date=q1.end_date,
                    end_date=m6.end_date,
                    filed_date=max(m6.filed_date, q1.filed_date),
                    value=m6.value - q1.value,
                    days=_days_between(q1.end_date, m6.end_date),
                )
        if m9 is not None and m6 is not None and m6.end_date < m9.end_date:
            key = (m6.end_date, m9.end_date)
            if not any(abs(_days_between(q.end_date, m9.end_date)) <= 5 for q in quarters.values()):
                quarters[key] = PeriodFact(
                    start_date=m6.end_date,
                    end_date=m9.end_date,
                    filed_date=max(m9.filed_date, m6.filed_date),
                    value=m9.value - m6.value,
                    days=_days_between(m6.end_date, m9.end_date),
                )
        if fy is not None and m9 is not None and m9.end_date < fy.end_date:
            key = (m9.end_date, fy.end_date)
            if not any(abs(_days_between(q.end_date, fy.end_date)) <= 5 for q in quarters.values()):
                quarters[key] = PeriodFact(
                    start_date=m9.end_date,
                    end_date=fy.end_date,
                    filed_date=max(fy.filed_date, m9.filed_date),
                    value=fy.value - m9.value,
                    days=_days_between(m9.end_date, fy.end_date),
                )

    return sorted(quarters.values(), key=lambda q: q.end_date)


def _compute_ttm_and_yoy(metric_facts: list[RawFactRow], metric: str) -> tuple[float | None, float | None, str | None]:
    """Return (ttm_value, prior_year_ttm_value, latest_end_date) from strictly PIT facts."""
    spans = list(_select_best_per_span(metric_facts, metric).values())
    if not spans:
        return None, None, None

    fys = sorted((s for s in spans if 340 <= s.days <= 385), key=lambda s: s.end_date)
    quarters = _derive_standalone_quarters_from_spans(spans)

    latest_fy = fys[-1] if fys else None
    latest_q = quarters[-1] if quarters else None

    def sum_last_four_ending_at(end_idx: int) -> float | None:
        if end_idx < 3:
            return None
        window = quarters[end_idx - 3 : end_idx + 1]
        total_days = _days_between(window[0].start_date, window[-1].end_date)
        if 335 <= total_days <= 395:
            return sum(q.value for q in window)
        return None

    # Use standalone 4-quarter sum when fresher than latest audited FY, otherwise FY directly.
    ttm: float | None = None
    latest_end: str | None = None
    if latest_q is not None and (latest_fy is None or latest_q.end_date > latest_fy.end_date):
        q_ttm = sum_last_four_ending_at(len(quarters) - 1)
        if q_ttm is not None:
            ttm = q_ttm
            latest_end = latest_q.end_date
    if ttm is None and latest_fy is not None:
        ttm = latest_fy.value
        latest_end = latest_fy.end_date

    if ttm is None or latest_end is None:
        return None, None, None

    # Find prior-year TTM (~365 days earlier) for YoY growth.
    prior_ttm: float | None = None
    target_prior_end = date.fromisoformat(latest_end)
    for idx in range(len(quarters) - 1, -1, -1):
        delta = (target_prior_end - date.fromisoformat(quarters[idx].end_date)).days
        if 335 <= delta <= 395:
            prior_ttm = sum_last_four_ending_at(idx)
            if prior_ttm is not None:
                break
    if prior_ttm is None and len(fys) >= 2:
        for fy in reversed(fys):
            delta = (target_prior_end - date.fromisoformat(fy.end_date)).days
            if 335 <= delta <= 395:
                prior_ttm = fy.value
                break

    return ttm, prior_ttm, latest_end


def compute_pit_snapshot(facts: list[RawFactRow], as_of_date: str) -> dict[str, float | str | None]:
    """Compute a strictly point-in-time fundamental snapshot using only facts with filed_date <= as_of_date."""
    by_metric: dict[str, list[RawFactRow]] = {}
    for f in facts:
        if f.filed_date <= as_of_date:
            by_metric.setdefault(f.metric, []).append(f)
    if not by_metric:
        return {}

    out: dict[str, float | str | None] = {"as_of_date": as_of_date}
    latest_period_end = ""

    # Instant balance-sheet metrics.
    for metric, kind, _unit, _tags in METRIC_SPECS:
        if kind != "instant":
            continue
        mf = by_metric.get(metric)
        if not mf:
            out[metric] = None
            continue
        spans = _select_best_per_span(mf, metric)
        if not spans:
            out[metric] = None
            continue
        latest = max(spans.values(), key=lambda s: (s.end_date, s.filed_date))
        out[metric] = latest.value
        if metric == "shares_outstanding":
            out["shares_outstanding_end_date"] = latest.end_date
        if metric in {"assets", "equity"} and latest.end_date > latest_period_end:
            latest_period_end = latest.end_date

    # Duration flow metrics (TTM + YoY prior TTM).
    for metric, kind, _unit, _tags in METRIC_SPECS:
        if kind != "duration":
            continue
        mf = by_metric.get(metric)
        if not mf:
            out[f"{metric}_ttm"] = None
            out[f"{metric}_prev_ttm"] = None
            continue
        ttm, prior_ttm, end_dt = _compute_ttm_and_yoy(mf, metric)
        out[f"{metric}_ttm"] = ttm
        out[f"{metric}_prev_ttm"] = prior_ttm
        if metric == "diluted_shares" and end_dt:
            out["diluted_shares_end_date"] = end_dt
        if end_dt and end_dt > latest_period_end:
            latest_period_end = end_dt

    # Derived gross profit fallback if missing directly.
    rev = out.get("revenue_ttm")
    cogs = out.get("cost_of_revenue_ttm")
    if out.get("gross_profit_ttm") is None and isinstance(rev, float) and isinstance(cogs, float):
        out["gross_profit_ttm"] = rev - cogs
    rev_p = out.get("revenue_prev_ttm")
    cogs_p = out.get("cost_of_revenue_prev_ttm")
    if out.get("gross_profit_prev_ttm") is None and isinstance(rev_p, float) and isinstance(cogs_p, float):
        out["gross_profit_prev_ttm"] = rev_p - cogs_p

    # Free cash flow = operating_cash_flow - abs(capex).
    ocf = out.get("operating_cash_flow_ttm")
    capex = out.get("capex_ttm")
    if isinstance(ocf, float):
        out["fcf_ttm"] = ocf - abs(capex) if isinstance(capex, float) else ocf
    else:
        out["fcf_ttm"] = None

    lt_debt = out.get("long_term_debt")
    st_debt = out.get("short_term_debt")
    total_debt = (lt_debt if isinstance(lt_debt, float) else 0.0) + (
        st_debt if isinstance(st_debt, float) else 0.0
    )
    out["total_debt"] = total_debt if (lt_debt is not None or st_debt is not None) else None
    out["latest_period_end"] = latest_period_end or None
    return out
