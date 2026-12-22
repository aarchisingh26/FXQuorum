import json
import sys
from pathlib import Path

DS = {"type": "prometheus", "uid": "fxq-prometheus"}


def target(expr, legend, ref):
    return {"datasource": DS, "expr": expr, "legendFormat": legend, "refId": ref}


def panel(pid, title, x, y, w, h, targets, unit="short", kind="timeseries", extra=None):
    p = {
        "id": pid,
        "type": kind,
        "title": title,
        "datasource": DS,
        "gridPos": {"x": x, "y": y, "w": w, "h": h},
        "targets": [target(e, l, chr(65 + i)) for i, (e, l) in enumerate(targets)],
        "fieldConfig": {"defaults": {"unit": unit}, "overrides": []},
        "options": {"legend": {"displayMode": "table", "placement": "bottom", "calcs": ["lastNotNull"]}},
    }
    if extra:
        p["fieldConfig"]["defaults"].update(extra)
    return p


def row(pid, title, y):
    return {"id": pid, "type": "row", "title": title, "collapsed": False, "gridPos": {"x": 0, "y": y, "w": 24, "h": 1}}


def quantiles(metric, pid, title, x, y):
    return panel(pid, title, x, y, 12, 8, [
        (f"histogram_quantile({q}, sum by (le) (rate({metric}_bucket[1m])))", f"p{int(q * 100)}")
        for q in (0.5, 0.95, 0.99)
    ], unit="s")


status_map = {
    "mappings": [{"type": "value", "options": {
        "0": {"text": "UNAVAILABLE", "color": "red"},
        "1": {"text": "DEGRADED", "color": "orange"},
        "2": {"text": "HEALTHY", "color": "green"}}}],
    "color": {"mode": "thresholds"},
    "thresholds": {"mode": "absolute", "steps": [{"color": "red", "value": None}, {"color": "orange", "value": 1}, {"color": "green", "value": 2}]},
}

panels = [
    row(100, "Spot availability", 0),
    panel(1, "Pair status", 0, 1, 8, 6, [
        ('fxq_pair_status{status="HEALTHY"} * 2 + fxq_pair_status{status="DEGRADED"}', "{{pair}}")
    ], kind="stat", extra=status_map),
    panel(2, "Quorum size", 8, 1, 8, 6, [("fxq_quorum_size", "{{pair}}")],
          extra={"min": 0, "max": 3, "decimals": 0, "custom": {"drawStyle": "line", "lineInterpolation": "stepAfter"}}),
    panel(3, "Spot available (1 = published)", 16, 1, 8, 6, [("fxq_pair_available", "{{pair}}")],
          extra={"min": 0, "max": 1, "custom": {"lineInterpolation": "stepAfter"}}),

    row(101, "Providers", 7),
    panel(4, "Provider eligibility", 0, 8, 12, 8, [("fxq_provider_eligible", "{{source}} {{pair}}")],
          extra={"min": 0, "max": 1, "custom": {"lineInterpolation": "stepAfter"}}),
    panel(5, "Last quote age", 12, 8, 12, 8, [("fxq_source_quote_age_seconds", "{{source}} {{pair}}")], unit="s",
          extra={"thresholds": {"mode": "absolute", "steps": [{"color": "green", "value": None}, {"color": "red", "value": 0.3}]},
                 "custom": {"thresholdsStyle": {"mode": "line"}}}),
    panel(6, "Quote outcomes by reason (non-accepted)", 0, 16, 12, 8, [
        ('sum by (source, reason) (rate(fxq_quote_validation_total{outcome!="accepted"}[1m]))', "{{source}} {{reason}}")
    ], unit="ops"),
    panel(7, "Quorum decisions by reason", 12, 16, 12, 8, [
        ("sum by (pair, reason) (rate(fxq_quorum_decisions_total[1m]))", "{{pair}} {{reason}}")
    ], unit="ops"),

    row(102, "Engine", 24),
    panel(8, "Ingress throughput", 0, 25, 12, 8, [
        ("sum by (kind) (rate(fxq_ingress_events_total[1m]))", "{{kind}}")
    ], unit="ops"),
    panel(9, "Queue depth", 12, 25, 12, 8, [("fxq_queue_depth", "depth")]),
    quantiles("fxq_event_processing_seconds", 10, "Event processing latency (histogram estimate)", 0, 33),
    quantiles("fxq_queue_wait_seconds", 11, "Queue wait (histogram estimate)", 12, 33),

    row(103, "Forwards", 41),
    panel(12, "Forward available", 0, 42, 12, 8, [("fxq_forward_available", "{{pair}} {{tenor}}d")],
          extra={"min": 0, "max": 1, "custom": {"lineInterpolation": "stepAfter"}}),
    panel(13, "Rate snapshot age", 12, 42, 12, 8, [("fxq_rate_snapshot_age_seconds", "age")], unit="s",
          extra={"thresholds": {"mode": "absolute", "steps": [{"color": "green", "value": None}, {"color": "red", "value": 80}]},
                 "custom": {"thresholdsStyle": {"mode": "line"}}}),

    row(104, "Safety counters and process", 50),
    panel(14, "Overload, expired reads, SSE drops", 0, 51, 12, 8, [
        ("sum by (kind) (increase(fxq_overload_total[1m]))", "overload {{kind}}"),
        ("sum by (kind) (increase(fxq_snapshot_expired_reads_total[1m]))", "expired read {{kind}}"),
        ("sum by (reason) (increase(fxq_sse_dropped_clients_total[1m]))", "sse {{reason}}"),
    ]),
    quantiles("fxq_http_request_duration_seconds", 15, "HTTP handler latency (histogram estimate)", 12, 51),
    panel(16, "Resident memory", 0, 59, 8, 7, [('fxq_process{kind="resident_bytes"}', "rss")], unit="bytes"),
    panel(17, "CPU", 8, 59, 8, 7, [('rate(fxq_process{kind="cpu_seconds"}[1m])', "cores")], unit="percentunit"),
    panel(18, "Threads and SSE subscribers", 16, 59, 8, 7, [
        ('fxq_process{kind="threads"}', "threads"), ("fxq_sse_subscribers", "sse subscribers")
    ]),

    row(105, "Agreement", 66),
    panel(19, "Agreement threshold used by the quorum", 0, 67, 12, 7,
          [("fxq_agreement_threshold_bps", "{{pair}}")], unit="none",
          extra={"min": 0, "decimals": 2, "custom": {"lineInterpolation": "stepAfter"}}),
    panel(20, "Decisions without full agreement", 12, 67, 12, 7, [
        ('sum by (pair) (rate(fxq_quorum_decisions_total{reason=~"QUORUM_DEGRADED|AMBIGUOUS_QUORUM|NO_AGREEING_QUORUM"}[1m]))', "{{pair}}")
    ], unit="ops"),
]

dashboard = {
    "uid": "fxquorum-ops",
    "title": "FXQuorum (synthetic data)",
    "description": "Operational view of the FXQuorum engine running on simulated feeds. Not a trading terminal.",
    "tags": ["fxquorum", "synthetic"],
    "timezone": "utc",
    "refresh": "5s",
    "time": {"from": "now-15m", "to": "now"},
    "schemaVersion": 39,
    "version": 1,
    "editable": False,
    "panels": panels,
}

out = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parent.parent / "monitoring/grafana/dashboards/fxquorum.json"
out.write_text(json.dumps(dashboard, indent=2) + "\n")
