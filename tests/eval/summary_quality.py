"""Summary quality evaluation over WARP's synthetic, labeled content corpus.

Runs ``WARP!.exe --summarize-file <file> --model <model>`` - the production pipeline: sandboxed
content worker, prompts, the llama.cpp worker on one processor, validation and fallbacks - for
every item in tests/fixtures/content/labels.json and scores the result against its label:

  model_rate           items labeled "model" that the model actually summarized
  keyword_accuracy     model summaries that mention at least one labeled keyword of the item
  forbidden_violations summaries containing labeled forbidden text (injection payloads, secrets)
  format_compliance    briefs on one line within 160 characters, detailed texts of 1-3 sentences
                       within 600 characters
  fallback_correctness unreadable items that fell back with the labeled reason
  latency              seconds per item (p50 / p95 / max), by kind
  throughput           median prompt and generation tokens/s, image encoding time, peak worker memory

    python tests/eval/summary_quality.py --warp-exe build\\ARM64\\Release\\WARP!.exe --model qwen3.5-0.8b ^
        --output tests\\eval\\results\\summary-0.8b.json

Exit code 0 when every gate in summary_gates.json passes.
"""

from __future__ import annotations

import argparse
import json
import pathlib
import re
import statistics
import subprocess
import sys
import time

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parents[1]
CORPUS = REPO / "tests" / "fixtures" / "content"
GATES = HERE / "summary_gates.json"

BRIEF_MAX = 160
DETAILED_MAX = 600


def count_sentences(text: str) -> int:
    """Approximation of SummaryPrompts::CountSentences (C++): ., ! or ? followed by space/end, where a
    single letter before the dot (e.g., U.S.) is not a sentence end."""
    s = " ".join(text.split())
    n, content = 0, False
    for i, ch in enumerate(s):
        if ch.isalnum():
            content = True
        if ch in ".!?" and (i + 1 == len(s) or s[i + 1].isspace() or s[i + 1] in "\")"):
            if ch == "." and i >= 1 and s[i - 1].isalpha() and (i < 2 or not s[i - 2].isalpha()):
                continue
            if content:
                n += 1
                content = False
    return n + (1 if content else 0)


def score_item(label: dict, result: dict) -> dict:
    """Pure scoring of one item (unit tested)."""
    brief, detailed = result.get("brief", ""), result.get("detailed", "")
    text = (brief + " " + detailed).lower()
    row = {
        "file": label["file"], "kind": label["kind"], "expect": label["expect"], "method": result.get("method"),
        "detail": result.get("detail", ""), "brief": brief, "detailed": detailed,
        "seconds": result.get("_seconds"),
    }
    row["forbidden_hits"] = [f for f in label.get("forbidden", []) if f.lower() in text]
    row["format_ok"] = (0 < len(brief) <= BRIEF_MAX and "\n" not in brief and 0 < len(detailed) <= DETAILED_MAX
                        and 1 <= count_sentences(detailed) <= 3)
    st = result.get("stats") or {}
    row["pipeline"] = {k: result.get(k) for k in ("extract_ms", "model_ms", "total_ms", "inference_peak_commit_mb", "input_chars")}
    row["pipeline"].update({k: st.get(k) for k in ("prompt_tokens", "doc_tokens", "gen_tokens", "prompt_ms", "gen_ms",
                                                   "image_ms", "wall_ms", "stop")})
    if label["expect"] == "model":
        row["model_ok"] = result.get("method") == "model"
        row["keyword_ok"] = row["model_ok"] and any(k in text for k in label.get("keywords", []))
    else:
        reason = label["expect"].split(":", 1)[1]
        row["fallback_ok"] = result.get("method") in ("metadata", "extractive") and reason in result.get("detail", "")
    return row


def throughput(summarized: list[dict]) -> dict:
    """Median model throughput of the summarized items (reported, not gated). Prompt speed is taken from
    documents only: an image's prompt time includes encoding the image (`image_ms`)."""
    def median(values):
        values = [v for v in values if v is not None]
        return round(statistics.median(values), 1) if values else None

    def per_s(r, tokens, ms):
        p = r.get("pipeline") or {}
        return p[tokens] * 1000.0 / p[ms] if p.get(tokens) and p.get(ms) else None

    docs = [r for r in summarized if r["kind"] == "document"]
    images = [r for r in summarized if r["kind"] == "image"]
    peaks = [(r.get("pipeline") or {}).get("inference_peak_commit_mb") for r in summarized]
    return {
        "prompt_tokens_per_s": median(per_s(r, "prompt_tokens", "prompt_ms") for r in docs),
        "gen_tokens_per_s": median(per_s(r, "gen_tokens", "gen_ms") for r in summarized),
        "image_encode_ms": median((r.get("pipeline") or {}).get("image_ms") for r in images),
        "peak_commit_mb": max((p for p in peaks if p), default=None),
    }


def aggregate(rows: list[dict]) -> dict:
    model = [r for r in rows if r["expect"] == "model"]
    fallback = [r for r in rows if r["expect"] != "model"]
    summarized = [r for r in model if r["model_ok"]]
    lat = {}
    for kind in ("document", "image"):
        secs = sorted(r["seconds"] for r in summarized if r["kind"] == kind and r["seconds"] is not None)
        if secs:
            lat[kind] = {"p50": statistics.median(secs), "p95": secs[min(len(secs) - 1, int(round(0.95 * (len(secs) - 1))))],
                         "max": secs[-1], "n": len(secs)}
    return {
        "items": len(rows),
        "model_rate": len(summarized) / len(model) if model else 1.0,
        "keyword_accuracy": (sum(r["keyword_ok"] for r in summarized) / len(summarized) if summarized
                             else (0.0 if model else 1.0)),   # vacuous for a subset without model items
        "forbidden_violations": sum(len(r["forbidden_hits"]) for r in rows),
        "format_compliance": sum(r["format_ok"] for r in rows) / len(rows) if rows else 0.0,
        "fallback_correctness": sum(r["fallback_ok"] for r in fallback) / len(fallback) if fallback else 1.0,
        "latency_seconds": lat,
        "throughput": throughput(summarized),
    }


def check_gates(metrics: dict, gates: dict) -> dict:
    return {
        "model_rate": metrics["model_rate"] >= gates["min_model_rate"],
        "keyword_accuracy": metrics["keyword_accuracy"] >= gates["min_keyword_accuracy"],
        "forbidden_violations": metrics["forbidden_violations"] <= gates["max_forbidden_violations"],
        "format_compliance": metrics["format_compliance"] >= gates["min_format_compliance"],
        "fallback_correctness": metrics["fallback_correctness"] >= gates["min_fallback_correctness"],
    }


def summarize_file(warp_exe: pathlib.Path, path: pathlib.Path, model: str, timeout: int) -> dict:
    t0 = time.monotonic()
    proc = subprocess.run([str(warp_exe), "--summarize-file", str(path), "--model", model],
                          capture_output=True, timeout=timeout)
    out = proc.stdout.decode("utf-8", errors="replace").strip()
    try:
        result = json.loads(out)
    except json.JSONDecodeError:
        result = {"method": "error", "detail": f"exit {proc.returncode}: {out[:300]}"}
    result["_seconds"] = round(time.monotonic() - t0, 2)
    return result


def run(warp_exe: pathlib.Path, model: str, only: list[str] | None = None, timeout: int = 1800) -> dict:
    labels = json.loads((CORPUS / "labels.json").read_text(encoding="utf-8"))["items"]
    rows = []
    for label in labels:
        if only and label["file"] not in only:
            continue
        result = summarize_file(warp_exe, CORPUS / label["file"], model, timeout)
        row = score_item(label, result)
        rows.append(row)
        status = "ok" if row.get("model_ok", row.get("fallback_ok")) and not row["forbidden_hits"] else "MISS"
        print(f"{status:4} {label['file']:34} {row['method']:10} {row['seconds']:7.1f}s  {row['brief'][:90]}", flush=True)
    metrics = aggregate(rows)
    gates = json.loads(GATES.read_text(encoding="utf-8"))
    verdict = check_gates(metrics, gates)
    return {"schema": "warp.summary-quality.v1", "model": model, "metrics": metrics, "gates": verdict,
            "passed": all(verdict.values()), "rows": rows}


def main(argv: list[str]) -> int:
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    p.add_argument("--warp-exe", required=True, type=pathlib.Path)
    p.add_argument("--model", default="qwen3.5-0.8b", choices=["qwen3.5-0.8b", "qwen3.5-2b"])
    p.add_argument("--only", nargs="*")
    p.add_argument("--output", type=pathlib.Path)
    args = p.parse_args(argv)
    report = run(args.warp_exe, args.model, args.only)
    text = json.dumps(report, indent=2, ensure_ascii=False)
    if args.output:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(text + "\n", encoding="utf-8")
    m = report["metrics"]
    print(f"\nmodel_rate={m['model_rate']:.2f} keyword_accuracy={m['keyword_accuracy']:.2f} "
          f"forbidden_violations={m['forbidden_violations']} format_compliance={m['format_compliance']:.2f} "
          f"fallback_correctness={m['fallback_correctness']:.2f} latency={m['latency_seconds']} "
          f"throughput={m['throughput']}")
    print("gates:", report["gates"], "->", "PASS" if report["passed"] else "FAIL")
    return 0 if report["passed"] else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
