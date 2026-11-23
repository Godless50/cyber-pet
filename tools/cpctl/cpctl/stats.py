"""Small statistics helpers (no numpy dependency)."""

from __future__ import annotations

import math
from typing import Iterable, Sequence


def percentile(sorted_values: Sequence[float], p: float) -> float:
    """Linear-interpolation percentile (same definition as numpy's default). p in 0..100."""
    if not sorted_values:
        raise ValueError("percentile of empty data")
    if len(sorted_values) == 1:
        return float(sorted_values[0])
    k = (len(sorted_values) - 1) * p / 100.0
    lo = math.floor(k)
    hi = math.ceil(k)
    if lo == hi:
        return float(sorted_values[lo])
    return float(sorted_values[lo] + (sorted_values[hi] - sorted_values[lo]) * (k - lo))


def summarize(values: Iterable[float], digits: int = 3) -> dict:
    """n/min/median/mean/p95/p99/max; all None when there is no data."""
    data = sorted(float(v) for v in values)
    if not data:
        return {"n": 0, "min": None, "median": None, "mean": None, "p95": None, "p99": None, "max": None}
    return {
        "n": len(data),
        "min": round(data[0], digits),
        "median": round(percentile(data, 50), digits),
        "mean": round(sum(data) / len(data), digits),
        "p95": round(percentile(data, 95), digits),
        "p99": round(percentile(data, 99), digits),
        "max": round(data[-1], digits),
    }


def median(values: Sequence[float]) -> float:
    return percentile(sorted(values), 50)
